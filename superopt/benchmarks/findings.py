#!/usr/bin/env python3
"""Looks for optimizations that LLVM misses, in the code of many projects.

    findings.py                     all projects
    findings.py zstd opus           only these
    findings.py --report            show the results of earlier runs again
    findings.py --add name path/CMakeLists.txt
                                    also any other project that uses CMake

superopt splits what it improves into small changes that are true on their own.
This groups the same ones, and compiles each as a program with opt and llc. If
LLVM does not find the better code for that either, it is an optimization that
LLVM misses, and the program is an example for a bug report. If this machine can
run the code, both versions also get random inputs, to check the proofs.

The results are in build/superopt-bench/findings: summary.md, and one .ll file
for each kind of change. The projects are only compiled, and never run.
"""

import argparse
import collections
import concurrent.futures
import ctypes
import glob
import json
import os
import random
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

import run as bench

KINDS = {  # what opt and llc say about a change
    "missed": "LLVM misses it",
    "context": "LLVM finds it if the code is on its own",
    "same": "no difference in the final code",
    "facts": "only true for what is known about the inputs there",
    "failed": "could not be compiled",
}


class CMakeProject:
    """Any project that CMake can configure. Nothing is linked or run."""

    def __init__(self, name, url, tag, commit, about, *, folder="", options=(),
                 only="", without="", flags=()):
        self.name, self.url, self.tag, self.commit = name, url, tag, commit
        self.about = about
        self.folder = folder              # with CMakeLists.txt
        self.cmake_options = options      # without the -D
        self.only, self.without = only, without  # patterns for source files
        self.flags = flags
        self.folders = ()

    def commands(self, options):
        """The source files with their flags."""
        source = os.path.normpath(f"{self.src}/{self.folder}")
        build = f"{options.work}/findings/{self.name}/cmake"
        result = subprocess.run(
            ["cmake", "-S", source, "-B", build, "-G", "Ninja",
             "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
             "-DCMAKE_C_COMPILER=clang", "-DCMAKE_CXX_COMPILER=clang++",
             "-DBUILD_SHARED_LIBS=OFF", "-DBUILD_TESTING=OFF",
             "-DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON",
             *(f"-D{o}" for o in self.cmake_options)],
            capture_output=True, text=True)
        if result.returncode:
            error = re.search(r"CMake Error[^\n]*\n(?:[^\n]*\n){0,4}",
                              result.stderr)
            raise RuntimeError("cmake failed: " + " ".join(
                (error[0] if error else result.stderr[-300:]).split()))
        found = {}
        for entry in json.load(open(f"{build}/compile_commands.json")):
            file = os.path.join(entry["directory"], entry["file"])
            name = os.path.relpath(file, self.src)
            if name in found or not re.search(r"\.(c|cc|cpp|cxx)$", name) or \
                    not re.search(self.only, name) or \
                    (self.without and re.search(self.without, name)):
                continue
            args = entry.get("arguments") or shlex.split(entry["command"])
            found[name] = (file, entry["directory"],
                           [*keep_flags(args[1:], file), *self.flags])
        return found


class SourceProject(CMakeProject):
    """The same for a project without CMake: just files and flags."""

    def __init__(self, *args, sources, **kwargs):
        super().__init__(*args, **kwargs)
        self.sources = sources

    def commands(self, options):
        return {os.path.relpath(f, self.src): (f, self.src, list(self.flags))
                for s in self.sources for f in sorted(
                    glob.glob(f"{self.src}/{s}", recursive=True))}


class BenchProject:
    """One of run.py. These are not compiled again for other purposes."""

    def __init__(self, kind, about):
        self.kind, self.about = kind, about
        for field in ("name", "url", "tag", "commit", "folders"):
            setattr(self, field, getattr(kind, field))

    def commands(self, options):
        project = self.kind(options)
        return {f: (f"{project.src}/{f}", project.src,
                    [*(x.format(src=project.src) for x in project.flags),
                     *project.file_flags(f)]) for f in project.files()}


def keep_flags(args, file):
    """Only what changes the meaning of the code. The CPU is ours."""
    result, skip = [], False
    for arg in args:
        if skip:
            skip = False
        elif arg in ("-o", "-MF", "-MT", "-MQ", "-arch"):
            skip = True
        elif not (arg in ("-c", file, "--") or arg.endswith(
                  (os.path.basename(file),)) or re.match(
                      r"-(M|O|g|W|m(?!64)|flto|fsanitize|fprofile|ffat-lto)",
                      arg)):
            result.append(arg)
    return result


PROJECTS = {p.name: p for p in (
    BenchProject(bench.Simdutf, "Unicode"),
    BenchProject(bench.Blake3, "hashing"),
    BenchProject(bench.Libwebp, "images"),
    BenchProject(bench.Argon2, "password hashing"),
    BenchProject(bench.LlvmTestSuite, "vectorized loops"),
    CMakeProject("zstd", "https://github.com/facebook/zstd", "v1.6.0",
                 "916e8e70b33317d469a41ee837e47317807815c8", "compression",
                 folder="build/cmake", only="^lib/",
                 options=["ZSTD_BUILD_PROGRAMS=OFF", "ZSTD_BUILD_SHARED=OFF"]),
    CMakeProject("zlib-ng", "https://github.com/zlib-ng/zlib-ng", "2.3.3",
                 "12731092979c6d07f42da27da673a9f6c7b13586", "compression",
                 options=["ZLIB_ENABLE_TESTS=OFF", "WITH_GTEST=OFF"]),
    CMakeProject("libdeflate", "https://github.com/ebiggers/libdeflate",
                 "v1.27", "d168ceba9e89e6db03f463dfb0b05e1cf5dd2cf3",
                 "compression", options=["LIBDEFLATE_BUILD_GZIP=OFF",
                                         "LIBDEFLATE_BUILD_SHARED_LIB=OFF"]),
    CMakeProject("simdjson", "https://github.com/simdjson/simdjson", "v5.6.1",
                 "2572d541018e1078b105a7df214e70c52ad841cf", "JSON",
                 only="^src/"),
    CMakeProject("CRoaring", "https://github.com/RoaringBitmap/CRoaring",
                 "v5.8.4", "6609459fa7a97751a72cc302da19085831116ca4",
                 "bitmaps", only="^src/",
                 options=["ENABLE_ROARING_TESTS=OFF"]),
    CMakeProject("FastPFor", "https://github.com/fast-pack/FastPFOR", "v0.5.3",
                 "7c93b004e574ff91c7ecbb0b96e36a02e0ccf8d2",
                 "packed integers", only="^src/", without="benchmark|test",
                 options=["WITH_TEST=OFF"]),
    CMakeProject("libjpeg-turbo",
                 "https://github.com/libjpeg-turbo/libjpeg-turbo", "3.2.2",
                 "1c00544ba99ec151c3f4aa3c93c099f9079950cc", "images",
                 options=["WITH_SIMD=OFF", "ENABLE_SHARED=OFF",
                          "WITH_TURBOJPEG=OFF"]),
    CMakeProject("openjpeg", "https://github.com/uclouvain/openjpeg", "v2.5.4",
                 "6c4a29b00211eb0430fa0e5e890f1ce5c80f409f", "images",
                 only="^src/lib/", options=["BUILD_CODEC=OFF"]),
    CMakeProject("astc-encoder", "https://github.com/ARM-software/astc-encoder",
                 "5.7.1", "0affb51aaf0e0de3a8b038fa32487d59754a1eed",
                 "textures", only="^Source/astcenc_",
                 options=["ASTCENC_ISA_AVX2=ON", "ASTCENC_CLI=OFF"]),
    CMakeProject("meshoptimizer", "https://github.com/zeux/meshoptimizer",
                 "v1.3", "9e1f07b159d3cb777f1c67ed31fc11fd117986f4",
                 "3D models", only="^src/"),
    CMakeProject("opus", "https://github.com/xiph/opus", "v1.6.1",
                 "22244de5a79bd1d6d623c32e72bf1954b56235be", "audio",
                 options=["OPUS_BUILD_PROGRAMS=OFF"]),
    CMakeProject("flac", "https://github.com/xiph/flac", "1.5.0",
                 "1507800de4b70e21be71f38caa0d9079d0bc6e45", "audio",
                 only="^src/libFLAC/",
                 options=["WITH_OGG=OFF", "BUILD_CXXLIBS=OFF",
                          "BUILD_PROGRAMS=OFF", "BUILD_EXAMPLES=OFF",
                          "INSTALL_MANPAGES=OFF"]),
    CMakeProject("SVT-AV1", "https://gitlab.com/AOMediaCodec/SVT-AV1",
                 "v4.3.0", "e3d63405f9ba8219913a7276c2c47d10e5d022fe", "video",
                 only="ASM_(SSSE3|SSE4_1|AVX2)/",
                 # We do not need the assembler, but it has to look like one.
                 options=["BUILD_APPS=OFF", "CMAKE_ASM_NASM_COMPILER=true",
                          "CMAKE_ASM_NASM_COMPILER_FORCED=ON"]),
    CMakeProject("llama.cpp", "https://github.com/ggml-org/llama.cpp",
                 "v1.3.0", "f1abd29bce8675f9c57a8d970e8a520b37f87b2a",
                 "machine learning", only="ggml/src/(ggml-cpu/|ggml-quants)",
                 options=["LLAMA_BUILD_TESTS=OFF", "LLAMA_BUILD_TOOLS=OFF",
                          "LLAMA_BUILD_EXAMPLES=OFF", "LLAMA_CURL=OFF",
                          "LLAMA_BUILD_SERVER=OFF", "GGML_OPENMP=OFF"]),
    CMakeProject("xxHash", "https://github.com/Cyan4973/xxHash", "v0.8.4",
                 "c87183a77d67f7d37e3d2d1b7eaac5e7c695e4f0", "hashing",
                 folder="build/cmake", options=["XXHASH_BUILD_XXHSUM=OFF"]),
    SourceProject("Stockfish",
                  "https://github.com/official-stockfish/Stockfish", "sf_19",
                  "edb0d9db6731067ec50ce619ff372b463bc4dd5d", "chess",
                  sources=["src/*.cpp", "src/nnue/**/*.cpp"],
                  flags=["-std=c++20", "-DNNUE_EMBEDDING_OFF", "-DIS_64BIT",
                         "-DUSE_SSE2", "-DUSE_SSSE3", "-DUSE_SSE41",
                         "-DUSE_AVX2", "-DUSE_POPCNT", "-DUSE_PEXT"]),
)}


def system_includes(compiler):
    """Where the installed compiler looks for headers. Our own does not know all
    of these on some systems."""
    language = "c++" if compiler.endswith("++") else "c"
    result = subprocess.run(
        [compiler, "-E", "-v", "-x", language, os.devnull],
        capture_output=True, text=True)
    found = re.search(r"search starts here:\n(.*?)End of search",
                      result.stderr, re.S)
    lines = found[1].split("\n") if found else []
    return [f"-isystem{path.strip()}" for path in lines
            if path.startswith(" ") and
            # Those belong to the compiler, and ours has its own.
            not os.path.exists(f"{path.strip()}/xmmintrin.h")]


def compile_file(entry, base, options):
    """Writes base.mir. Returns an error, or None."""
    file, directory, flags = entry
    is_cpp = not file.endswith(".c")
    compiler = "clang++" if is_cpp else "clang"
    steps = [
        [f"{options.bin}/{compiler}", *flags, "-O3", "-DNDEBUG", "-w",
         f"-march={options.cpu}", "-fno-lto",
         # llc cannot read MIR with labels for exceptions.
         *(["-fignore-exceptions"] if is_cpp else []),
         *options.includes[compiler], "-c", "-emit-llvm", file, "-o",
         f"{base}.bc"],
        # MIR refers to variables on the stack by name.
        [f"{options.bin}/opt", "-passes=instnamer", f"{base}.bc", "-o",
         f"{base}.bc"],
        [f"{options.bin}/llc", "-O3", f"-mcpu={options.cpu}",
         "-relocation-model=pic", "-stop-after=finalize-isel", f"{base}.bc",
         "-o", f"{base}.mir"]]
    for step in steps:
        try:
            result = subprocess.run(step, capture_output=True, text=True,
                                    cwd=directory, timeout=options.timeout)
        except subprocess.TimeoutExpired:
            return f"{os.path.basename(step[0])} timeout"
        if result.returncode:
            return f"{os.path.basename(step[0])} {bench.describe(result)}"
    os.remove(f"{base}.bc")
    return None


def search_file(project, name, entry, options):
    """Returns the changes in a file, and an error or None."""
    where = f"{options.work}/findings/{project}/{options.cpu}"
    base = f"{where}/{name.replace('/', '_')}"
    found, done = f"{base}.json", f"{base}.done"
    if os.path.exists(done) and not options.again:
        return read_findings(found), open(done).read() or None
    os.makedirs(where, exist_ok=True)
    if os.path.exists(found):
        os.remove(found)
    error = compile_file(entry, base, options)
    if error:
        return [], f"not compiled, {error}"
    try:
        result = subprocess.run(
            [options.tool, f"--mcpu={options.cpu}", "--threads=1",
             f"--findings={found}", f"{base}.mir", "-o", os.devnull],
            capture_output=True, text=True, timeout=options.timeout)
        if result.returncode:
            error = bench.describe(result)
    except subprocess.TimeoutExpired:
        error = "only searched in part, timeout"
    if not error:
        os.remove(f"{base}.mir")
    with open(done, "w") as file:
        file.write(error or "")
    return read_findings(found), error


def read_findings(path):
    """Also works if superopt was killed while it wrote the last line."""
    result = []
    if os.path.exists(path):
        for line in open(path):
            try:
                result.append(json.loads(line))
            except json.JSONDecodeError:
                pass
    return result


def is_better(finding):
    """Parts of an improvement can also only prepare others."""
    old, new = finding["old"], finding["new"]
    return new["operations"] < old["operations"] and \
        new["cycles"] <= old["cycles"]


def shape(finding):
    """The same for changes that only differ in sizes, constants or positions.
    """
    def simplify(formula):
        formula = re.sub(r"splat\d+\(0x[0-9a-f]+\)", "C", formula)
        formula = re.sub(r"shuffle\d+<[^>]*>", "shuffle", formula)
        formula = re.sub(r", \d+\)", ", N)", formula)
        return re.sub(r"(?<=[a-z])\d+(to\d+)?(?=\()", "", formula)
    return f"{simplify(finding['old']['formula'])} => " \
           f"{simplify(finding['new']['formula'])}"


def count_instructions(assembly):
    """For each function, without what every function has."""
    result, current = {}, None
    for line in assembly.splitlines():
        if match := re.match(r"(old|new):", line):
            current = result[match[1]] = []
        elif line.startswith(".Lfunc_end"):
            current = None
        elif current is not None and re.match(r"\t[a-z]", line):
            text = line.split("#")[0].strip()
            if not re.match(r"(ret|vzeroupper)", text):
                current.append(re.sub(r"\s+", " ", text))
    return result


def compile_alone(finding, options):
    """What LLVM does with the change as a program of its own."""
    if finding["needs_facts"]:
        return "facts", {}
    if "ir" not in finding:
        return "failed", {}
    optimized = subprocess.run(
        [f"{options.bin}/opt", "-passes=default<O3>", "-S"],
        input=finding["ir"], capture_output=True, text=True)
    if optimized.returncode:
        return "failed", {}
    final = subprocess.run([f"{options.bin}/llc", "-O3"],
                           input=optimized.stdout, capture_output=True,
                           text=True)
    if final.returncode:
        return "failed", {}
    code = count_instructions(final.stdout)
    saved = len(code["old"]) - len(code["new"])
    if saved > 0:
        return "missed", {"ir": optimized.stdout, **code}
    # The size of the old code that superopt saw tells if LLVM did better here.
    has_found = len(code["old"]) < finding["old"]["operations"]
    return "context" if has_found else "same", {"ir": optimized.stdout, **code}


def host_can_run(options):
    """Every CPU in this list can run the code for those before it."""
    cpus = ["x86-64-v3", "znver3", "znver4", "znver5"]
    version = subprocess.run([f"{options.bin}/llc", "--version"],
                             capture_output=True, text=True).stdout
    host = re.search(r"Host CPU: (\S+)", version)
    return host and host[1] in cpus and options.cpu in cpus and \
        cpus.index(options.cpu) <= cpus.index(host[1])


def test_inputs(size):
    """Random bytes, and values for which operations are special."""
    generator = random.Random(1)
    for number in range(400):
        special = [0, 0xff, 0x80, 0x7f, 1]
        if number % 4 == 0:
            yield generator.randbytes(size)
        elif number % 4 == 1:
            yield bytes(generator.choices(special, k=size))
        elif number % 4 == 2:  # small numbers of every size
            step = generator.choice([1, 2, 4, 8])
            yield bytes(generator.randrange(256) if i % step == 0 else 0
                        for i in range(size))
        else:  # many equal elements
            step = generator.choice([1, 2, 4, 8, 16])
            part = [generator.choice([generator.randbytes(step),
                                      bytes(generator.choices(special, k=step))
                                      ]) for _ in range(2)]
            count = size // step + 1
            yield b"".join(generator.choices(part, k=count))[:size]


def find_difference(ir, samples, options):
    """Runs @old and @new. Returns what is wrong, or None. The samples have
    results from the model that superopt uses for its proofs."""
    kind = r"(?:<\d+ x i\d+>|i\d+)"
    calls = ""
    for name in ("old", "new"):
        header = re.search(rf"^define .*?({kind}) @{name}\((.*?)\) [^()]*\{{$", ir,
                           re.M)
        types = re.findall(rf"({kind})(?: [^%,]*)? %\w+", header[2])
        loads = "".join(
            f"  %p{i} = getelementptr i8, ptr %in, i64 {64 * i}\n"
            f"  %v{i} = load {t}, ptr %p{i}, align 1\n"
            for i, t in enumerate(types))
        arguments = ", ".join(f"{t} %v{i}" for i, t in enumerate(types))
        attribute = re.search(rf"@{name}\(.*#(\d+) \{{$", ir, re.M)[1]
        calls += (f"define void @run_{name}(ptr %in, ptr %out) #{attribute} {{\n"
                  f"{loads}  %r = call {header[1]} @{name}({arguments})\n"
                  f"  store {header[1]} %r, ptr %out, align 1\n"
                  "  ret void\n}\n")
    # The wrappers write to memory, and the functions do not.
    calls = re.sub(r"#\d+ \{", f'"target-cpu"="{options.cpu}" '
                   '"min-legal-vector-width"="512" {', calls)
    with tempfile.TemporaryDirectory() as folder:
        subprocess.run([f"{options.bin}/llc", "-O3", "-relocation-model=pic",
                        "-filetype=obj", "-o", f"{folder}/a.o"],
                       input=ir + calls, text=True, check=True)
        subprocess.run(["clang", "-shared", "-nostdlib", f"{folder}/a.o", "-o",
                        f"{folder}/a.so"], check=True)
        library = ctypes.CDLL(f"{folder}/a.so")

        def call(name, data):
            out = ctypes.create_string_buffer(64)
            getattr(library, f"run_{name}")(data, out)
            return out.raw
        for sample in samples:
            data = bytes.fromhex("".join(sample["inputs"])) or bytes(64)
            expected = bytes.fromhex(sample["result"])
            for name in ("old", "new"):
                if call(name, data)[:len(expected)] != expected:
                    return f"@{name} is different from the model"
        for data in test_inputs(64 * max(1, len(types))):
            if call("old", data) != call("new", data):
                return "@old and @new are different"
    return None


class Group:
    """Changes with the same shape."""

    def __init__(self):
        self.count = 0
        self.projects = collections.Counter()
        self.exact = {}  # by the exact formulas
        self.places = []
        self.kind, self.best, self.code = "failed", None, {}
        self.difference = None  # a mistake of ours

    def add(self, project, file, finding):
        self.count += 1
        self.projects[project] += 1
        key = finding["old"]["formula"], finding["new"]["formula"], \
            finding["width"]
        self.exact.setdefault(key, finding)
        self.places.append(f"{project}: {file}, {finding['function']}")

    def check(self, options):
        # A few of them, because LLVM may only find some. Short ones first.
        for finding in sorted(self.exact.values(),
                              key=lambda f: len(f["old"]["formula"]))[:4]:
            kind, code = compile_alone(finding, options)
            order = list(KINDS)
            if self.best is None or order.index(kind) < order.index(self.kind):
                self.kind, self.best, self.code = kind, finding, code
            if kind == "missed":
                break
        if options.can_run and self.kind == "missed":
            self.difference = find_difference(
                self.code["ir"], self.best["samples"], options)

    @property
    def only_moves(self):
        """Whether all operations only move bytes."""
        names = set(re.findall(r"[a-z]{2,}(?=[\d<(])",
                               self.best["old"]["formula"]))
        return names <= {"shuffle", "insert", "extract", "scalar", "splat",
                         "pshufb", "perm", "permd", "permtwo"} and \
            not re.search(r"[&^~]", self.best["old"]["formula"])

    @property
    def saved(self):
        return len(self.code["old"]) - len(self.code["new"])

    def rank(self):
        """What many projects have comes first, then what is small: that is the
        easiest to understand and to report."""
        return (-len(self.projects), -self.count * self.saved,
                len(self.best["old"]["formula"]))


def write_example(path, group, options):
    f = group.best
    lines = [f"{f['old']['formula']}", f"  => {f['new']['formula']}", "",
             f"{len(group.code['old'])} -> {len(group.code['new'])} "
             f"instructions for {options.cpu}, found {group.count} times in "
             f"{', '.join(group.projects)}"]
    if f["needs_facts"]:
        lines.append("only true for what is known about the inputs there")
    lines += ["", "now:", *(f"  {i}" for i in group.code["old"]), "better:",
              *(f"  {i}" for i in group.code["new"]), "", "for example in:",
              *(f"  {p}" for p in list(dict.fromkeys(group.places))[:5]), "",
              f"opt -O3 and llc -O3 do not turn @old into @new:"]
    with open(path, "w") as file:
        file.write("".join(f"; {l}".rstrip() + "\n" for l in lines))
        file.write(re.sub(r"^; ModuleID.*\n|^source_filename.*\n", "",
                          group.code["ir"], flags=re.M))


def report(results, options, pool):
    groups = collections.defaultdict(Group)
    for (project, file), findings in results.items():
        for finding in findings:
            if is_better(finding):
                groups[shape(finding)].add(project, file, finding)
    list(pool.map(lambda g: g.check(options), groups.values()))
    kinds = collections.Counter(g.kind for g in groups.values())
    missed = sorted((g for g in groups.values() if g.kind == "missed"),
                    key=lambda g: (g.only_moves, g.rank()))

    where = f"{options.work}/findings/examples-{options.cpu}"
    shutil.rmtree(where, ignore_errors=True)
    os.makedirs(where)
    for number, group in enumerate(missed, 1):
        write_example(f"{where}/{number:04}.ll", group, options)

    print("\n== Kinds of changes ==\n")
    bench.table([[text, kinds[kind], sum(
        g.count for g in groups.values() if g.kind == kind)]
        for kind, text in KINDS.items()], ["", "kinds", "places"])
    rows = [[n, len(g.projects), g.count,
             f"{len(g.code['old'])} -> {len(g.code['new'])}",
             bench.shorten(g.best["old"]["formula"], 90),
             bench.shorten(g.best["new"]["formula"], 60)]
            for n, g in enumerate(missed, 1)]
    header = ["#", "projects", "places", "instructions", "now", "better"]
    for title, only_moves in (("LLVM misses, calculations", False),
                              ("LLVM misses, only moves of bytes", True)):
        print(f"== {title} ==\n")
        bench.table([r for r, g in zip(rows, missed)
                     if g.only_moves == only_moves][:options.top],
                    header, left=(4, 5))
    wrong = [(n, g.difference) for n, g in enumerate(missed, 1) if g.difference]
    if wrong:
        print(f"  WRONG: {len(wrong)}")
        for number, difference in wrong[:20]:
            print(f"    {number}: {difference}")
    elif options.can_run:
        print("  for random inputs, both versions did what our model says, for "
              f"all {len(missed)}")
    path = f"{options.work}/findings/summary-{options.cpu}.md"
    with open(path, "w") as file:
        file.write(f"# What LLVM misses, for {options.cpu}\n\n")
        file.write("| " + " | ".join(header) + " |\n" + "|---" * len(header) +
                   "|\n")
        for n, g in enumerate(missed, 1):
            file.write(
                f"| {n} | {', '.join(g.projects)} | {g.count} | "
                f"{len(g.code['old'])} -> {len(g.code['new'])} | "
                f"`{g.best['old']['formula'].replace('|', chr(92) + '|')}` | "
                f"`{g.best['new']['formula'].replace('|', chr(92) + '|')}` |\n")
    print(f"  all {len(missed)}: {path}")
    print(f"  as programs: {where}")


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    add = parser.add_argument
    add("projects", nargs="*", metavar="project",
        help=f"any of {', '.join(PROJECTS)}; all by default")
    add("--add", nargs=2, action="append", default=[],
        metavar=("NAME", "CMAKELISTS"), help="another project on this machine")
    add("--report", action="store_true", help="only use earlier results")
    add("--again", action="store_true", help="also search files again that an "
        "earlier run is done with")
    add("--build", default=f"{bench.LLVM}/build", help="LLVM build directory")
    add("--cpu", default="znver3", help="CPU to compile for")
    add("--timeout", type=int, default=600, help="per file, in s")
    add("--jobs", type=int, default=os.cpu_count(), help="files at a time")
    add("--top", type=int, default=40, help="how many to show")
    options = parser.parse_args()
    unknown = set(options.projects) - set(PROJECTS)
    if unknown:
        parser.error(f"unknown project: {', '.join(unknown)}")
    options.bin = f"{os.path.abspath(options.build)}/bin"
    options.work = f"{os.path.abspath(options.build)}/superopt-bench"
    options.tool = f"{options.bin}/superopt"
    for tool in ("clang", "opt", "llc", "superopt"):
        if not os.path.exists(f"{options.bin}/{tool}"):
            sys.exit(f"build {tool} first: ninja -C {options.build} clang opt "
                     "llc superopt")
    options.includes = {c: system_includes(c) for c in ("clang", "clang++")}
    os.makedirs(f"{options.work}/src", exist_ok=True)
    options.can_run = host_can_run(options)

    projects = [PROJECTS[n] for n in options.projects or
                ([] if options.add else PROJECTS)]
    for name, path in options.add:
        project = CMakeProject(name, "", "", "", "")
        project.src = os.path.abspath(os.path.dirname(path))
        projects.append(project)

    start, results, rows, errors = time.monotonic(), {}, [], []
    with concurrent.futures.ThreadPoolExecutor(options.jobs) as pool:
        work = []
        for project in projects:
            if project.url:
                project.src = f"{options.work}/src/{project.name}"
                bench.fetch(project)
            try:
                commands = project.commands(options)
            except RuntimeError as error:
                print(f"  {project.name}: {error}", flush=True)
                continue
            work += [(project, name, entry)
                     for name, entry in commands.items()]
        print(f"  {len(work)} files in {len(projects)} projects", flush=True)

        def search(item):
            project, name, entry = item
            if not options.report:
                return search_file(project.name, name, entry, options)
            base = f"{options.work}/findings/{project.name}/{options.cpu}/" + \
                name.replace("/", "_")
            return read_findings(f"{base}.json"), None
        for number, ((project, name, _), (findings, error)) in enumerate(
                zip(work, pool.map(search, work)), 1):
            results[project.name, name] = findings
            if error:
                errors.append((project.name, name, error))
            if sys.stdout.isatty():
                print(f"\r  {number} of {len(work)} files ", end="", flush=True)
        for project in projects:
            files = [n for p, n, _ in work if p is project]
            found = [f for n in files for f in results[project.name, n]]
            rows.append([project.name, project.about, len(files),
                         sum(p == project.name for p, _, _ in errors),
                         sum(map(is_better, found))])
        print("\r" + " " * 40)
        bench.table(rows, ["project", "", "files", "with errors",
                           "improvements"], left=(0, 1))
        if errors:
            reasons = collections.defaultdict(list)
            for project, name, error in errors:
                reasons[re.sub(r"[\w/.+-]*/", "", error)[:110]].append(
                    f"{project} {os.path.basename(name)}")
            bench.table(sorted(([len(w), r, w[0]] for r, w in reasons.items()),
                               reverse=True)[:12],
                        ["files", "error", "for example"], left=(1, 2))
        report(results, options, pool)
    print(f"  took {time.monotonic() - start:.0f} s")


if __name__ == "__main__":
    main()
