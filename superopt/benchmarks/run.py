#!/usr/bin/env python3
"""Builds real SIMD libraries with and without superopt and compares them.

    run.py                          everything
    run.py blake3 --rounds 30       one project, measured more precisely
    run.py --no-bench               only the generated code and the tests
    run.py --tool old=/tmp/superopt --tool new=build/bin/superopt
    run.py --missed                 what superopt does not support yet and where
                                    it gave up, by the time spent there
    run.py --missed a.mir b.mir     the same for other files, by instructions

Every version goes through the same steps, so superopt is the only difference:

    clang -> LLVM IR -> llc, stops after instruction selection -> MIR
          -> superopt, not for the baseline -> llc -> object file

Sources, builds and results.json are in build/superopt-bench. The first run
downloads the sources.
"""

import argparse
import collections
import concurrent.futures
import glob
import json
import os
import random
import re
import shlex
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

import missed

HERE = os.path.dirname(os.path.abspath(__file__))
LLVM = os.path.dirname(os.path.dirname(HERE))
BASELINE = "baseline"


class Project:
    """A pinned version of a library, its flags and how to test it."""

    name = url = tag = commit = ""
    folders = ()  # all that is needed of a large repository
    sources = ()  # what superopt sees, relative to the checkout
    flags = ()
    library_flags = ()  # not for the tests and the driver
    driver = ""  # in this directory

    def __init__(self, options):
        self.src = os.path.join(options.work, "src", self.name)
        self.options = options

    def compile_flags(self):
        return ["-O3", "-DNDEBUG", f"-march={self.options.cpu}",
                *(f.format(src=self.src) for f in self.flags)]

    def file_flags(self, file):
        """Flags that only one file needs."""
        return []

    def files(self):
        found = [f for s in self.sources for f in glob.glob(f"{self.src}/{s}")]
        return sorted(os.path.relpath(f, self.src) for f in found)

    def bench_arguments(self):
        return []

    def prepare_tests(self, pool):
        """Builds what does not depend on the version of the library."""

    def test(self, build, pool):
        """Returns a list of failures."""
        raise NotImplementedError

    def compare_checksums(self, build, arguments):
        """The driver prints checksums, which have to stay the same."""
        result = subprocess.run([f"{build.dir}/bench", *arguments],
                                capture_output=True, text=True)
        if result.returncode:
            return [f"{self.name}: {describe(result)}"]
        lines = result.stdout.splitlines()
        if build.version == BASELINE:
            self.expected = lines
        wrong = [a for a, b in zip(self.expected, lines) if a != b]
        if wrong or len(lines) != len(self.expected):
            return [f"{len(wrong)} of {len(lines)} checksums differ from the "
                    f"baseline, first: {wrong[:1]}"]
        return []


class Blake3(Project):
    name = "blake3"
    url = "https://github.com/BLAKE3-team/BLAKE3"
    tag, commit = "1.8.9", "3d2992d47ca48a023da9f20dd458d1dadc3ab895"
    sources = [f"c/blake3{s}.c" for s in
               ("", "_dispatch", "_portable", "_sse2", "_sse41", "_avx2")]
    flags = ["-DBLAKE3_NO_AVX512", "-DBLAKE3_TESTING", "-I{src}/c"]
    driver = "blake3.c"

    def test(self, build, pool):
        # The project's own script. It expects this layout, and goes through all
        # SIMD versions that the CPU supports.
        where = f"{build.dir}/test"
        shutil.rmtree(where, ignore_errors=True)
        os.makedirs(f"{where}/c")
        shutil.copy(f"{self.src}/c/test.py", f"{where}/c")
        shutil.copytree(f"{self.src}/test_vectors", f"{where}/test_vectors")
        run(["clang", *self.compile_flags(), f"{self.src}/c/main.c",
             *build.objects, "-o", f"{where}/c/blake3"])
        return check([sys.executable, f"{where}/c/test.py"])


class Argon2(Project):
    name = "argon2"
    url = "https://github.com/P-H-C/phc-winner-argon2"
    tag, commit = "20190702", "62358ba2123abd17fccf2a108a301d4b52c01a7c"
    # Not ref.c, which is opt.c without SIMD.
    sources = ["src/argon2.c", "src/core.c", "src/encoding.c", "src/opt.c",
               "src/thread.c", "src/blake2/blake2b.c"]
    flags = ["-I{src}/include", "-I{src}/src", "-DARGON2_NO_THREADS"]
    driver = "argon2.c"

    def test(self, build, pool):
        # Known hashes. They are checked with assert.
        out = f"{build.dir}/test"
        run(["clang", *self.compile_flags(), "-UNDEBUG", "-w",
             f"{self.src}/src/test.c", *build.objects, "-o", out])
        return check([out])


class Simdutf(Project):
    name = "simdutf"
    url = "https://github.com/simdutf/simdutf"
    tag, commit = "v9.6.0", "63c6779587cefaf043442fb248c594b71557336c"
    sources = ["src/simdutf.cpp"]
    # superopt generates code for one CPU, so there is only one version to use.
    flags = ["-std=c++17", "-I{src}/include", "-I{src}/src",
             "-DSIMDUTF_IMPLEMENTATION_ICELAKE=0",
             "-DSIMDUTF_IMPLEMENTATION_WESTMERE=0"]
    # llc cannot read MIR with labels for exceptions.
    library_flags = ["-fno-exceptions"]
    driver = "simdutf.cpp"
    # Between the fast and the full settings of the project.
    test_settings = ["-DSIMDUTF_TEST_LOOP_TRIALS=100",
                     "-DSIMDUTF_TEST_FUZZER_TRIALS=1000",
                     "-DSIMDUTF_BASE64_TEST_MAXLEN=512",
                     "-DSIMDUTF_FAST_TESTS=1"]
    # Need C++20 or newer.
    skipped_tests = {"atomic_base64_tests", "embed_tests"}

    def test_objects(self):
        return f"{self.options.work}/simdutf-tests"

    def prepare_tests(self, pool):
        text = open(f"{self.src}/tests/CMakeLists.txt").read()
        self.tests = sorted(
            name for name in re.findall(r"add_cpp_test\((\w+)", text)
            if name not in self.skipped_tests)
        where = self.test_objects()
        # What the compiled tests depend on.
        key = " ".join([self.commit, *self.compile_flags(),
                        *self.test_settings])
        stamp = f"{where}/stamp"
        if os.path.exists(stamp) and open(stamp).read() == key:
            return
        print("  compiling the tests, only the first time", flush=True)
        shutil.rmtree(where, ignore_errors=True)
        libraries = {}
        for library in ("helpers", "reference"):
            os.makedirs(f"{where}/{library}")
            libraries[library] = [
                os.path.relpath(f, f"{self.src}/tests")[:-4]
                for f in glob.glob(f"{self.src}/tests/{library}/*.cpp")]

        def compile_test(name):
            run(["clang++", *self.compile_flags(), "-w", "-O1", f"-I{self.src}",
                 f"-I{self.src}/tests", *self.test_settings,
                 "-c", f"{self.src}/tests/{name}.cpp", "-o",
                 f"{where}/{name}.o"])
        list(pool.map(compile_test,
                      [*self.tests, *sum(libraries.values(), [])]))
        for library, names in libraries.items():
            run(["ar", "rcs", f"{where}/{library}.a",
                 *(f"{where}/{name}.o" for name in names)])
        with open(stamp, "w") as file:
            file.write(key)

    def test(self, build, pool):
        where = self.test_objects()
        os.makedirs(f"{build.dir}/test", exist_ok=True)

        def run_test(name):
            out = f"{build.dir}/test/{name}"
            run(["clang++", f"{where}/{name}.o",
                 f"{where}/helpers.a", f"{where}/reference.a", *build.objects,
                 "-o", out])
            return check([out], cwd=self.src)
        return [f for fs in pool.map(run_test, self.tests) for f in fs]


class Libwebp(Project):
    name = "libwebp"
    url = "https://github.com/webmproject/libwebp"
    tag, commit = "v1.6.0", "4fa21912338357f89e4fd51cf2368325b59e9bd9"
    sources = ["src/dec/*.c", "src/enc/*.c", "src/dsp/*.c", "src/utils/*.c",
               "sharpyuv/*.c"]
    flags = ["-I{src}"]
    driver = "libwebp.c"

    def bench_arguments(self):
        return [f"{self.src}/examples/test_ref.ppm"]

    def test(self, build, pool):
        # The repository has no tests. The driver tries many settings, with and
        # without SIMD.
        return self.compare_checksums(
            build, [*self.bench_arguments(), "test"])


class LlvmTestSuite(Project):
    """Loops that Clang vectorizes. The other projects mostly use intrinsics."""

    name = "llvm-test-suite"
    url = "https://github.com/llvm/llvm-test-suite"
    tag, commit = "llvmorg-23.1.8", "2919e55176a572ee085cb46b291c47b7092c363e"
    loops = "SingleSource/UnitTests/Vectorizer"
    folders = ["MicroBenchmarks/ImageProcessing", loops]
    # These have their own checks. The others mostly use floating point.
    programs = ["gcc-loops", "any-of", "argmin-argmax-int", "recurrences"]
    kernels = ["Blur/boxBlur", "Dilate/dilate", "Dither/floydDither",
               "Dither/orderedDither", "Interpolation/bilinear"]

    def files(self):
        return [*(f"{self.folders[0]}/{k}Kernel.c" for k in self.kernels),
                *(f"{self.loops}/{p}.cpp" for p in self.programs)]

    library_flags = ["-fno-exceptions"]  # see Simdutf
    driver = "llvm-test-suite.cpp"

    def file_flags(self, file):
        # Every program has a main function.
        name = os.path.splitext(os.path.basename(file))[0]
        return [f"-Dmain=main_{name.replace('-', '_')}"]

    def test(self, build, pool):
        failures = self.compare_checksums(build, ["test"])
        for program in self.programs:
            result = subprocess.run([f"{build.dir}/bench", program],
                                    capture_output=True, text=True)
            path = f"{self.src}/{self.loops}/{program}.reference_output"
            if not os.path.exists(path):
                path += ".little-endian"
            # The last line has the exit code.
            expected = open(path).read().splitlines()[:-1]
            if result.returncode:
                failures.append(f"{program}: {describe(result)}")
            elif result.stdout.split() != " ".join(expected).split():
                failures.append(f"{program}: wrong output")
        return failures


PROJECTS = {p.name: p for p in (Simdutf, Blake3, Libwebp, Argon2,
                                LlvmTestSuite)}


def describe(result):
    """The reason why a command failed, in one line."""
    if result.returncode < 0:
        text = f"killed by signal {-result.returncode}"
    else:
        text = f"exit code {result.returncode}"
    lines = (result.stderr or result.stdout or "").strip().splitlines()
    important = [l for l in lines if re.search(r"error|assert|fail", l, re.I)]
    return ": ".join([text, *(important or lines)[:1]])[:300]


def describe_run(options):
    """What is needed to repeat a run, for the log."""
    repository = ["git", "-C", LLVM]
    def output(command):
        result = subprocess.run(command, capture_output=True, text=True)
        return result.stdout.strip() if result.returncode == 0 else ""
    commit = output([*repository, "log", "-1", "--format=%h, %cd",
                     "--date=format:%Y-%m-%d %H:%M"]) or "unknown"
    changed = output([*repository, "status", "--porcelain", "--", "superopt"])
    model = re.search(r"^model name\s*: (.*)", open("/proc/cpuinfo").read(),
                      re.M)
    lines = [
        ("command", shlex.join(sys.argv)),
        ("date", time.strftime("%Y-%m-%d %H:%M")),
        ("host", model[1] if model else "unknown"),
        ("source", commit + (", with local changes" if changed else "")),
        ("options", ", ".join(
            f"{name} {getattr(options, name)}" for name in
            ("cpu", "rounds", "layouts", "core", "timeout"))),
        ("steps", "only what is missing" if options.missed else ", ".join(
            ["code", *["tests"] * (not options.no_test),
             *["times"] * (not options.no_bench)])),
    ]
    for name, path in options.tools.items():
        # Also shows what a script around superopt adds.
        settings = output([path, *options.tool_flags, "--settings"])
        built = time.strftime("%Y-%m-%d %H:%M",
                              time.localtime(os.path.getmtime(path)))
        lines.append((name, f"{path}, from {built}"))
        lines.append(("", settings or "settings unknown, too old"))
    for label, text in lines:
        print(f"  {label:10}{text}", flush=True)
    return [f"{label}: {text}" if label else text for label, text in lines]


def run(command, **kwargs):
    result = subprocess.run(command, capture_output=True, text=True, **kwargs)
    if result.returncode:
        sys.exit(f"{' '.join(command)}\n{result.stderr[-3000:]}"
                 f"\nfailed with {describe(result)}")
    return result


def check(command, **kwargs):
    """Runs a test. Returns a list with the failure, if any."""
    try:
        result = subprocess.run(command, capture_output=True, text=True,
                                timeout=600, **kwargs)
    except subprocess.TimeoutExpired:
        return [f"{os.path.basename(command[-1])}: timeout"]
    if result.returncode:
        return [f"{os.path.basename(command[-1])}: {describe(result)}"]
    return []


def fetch(project):
    if not os.path.exists(project.src):
        print(f"  downloading {project.name} {project.tag}", flush=True)
        partial = project.src + ".partial"
        shutil.rmtree(partial, ignore_errors=True)
        partly = ["--filter=blob:none", "--sparse"] if project.folders else []
        run(["git", "clone", "--depth", "1", "--branch", project.tag, *partly,
             project.url, partial])
        if project.folders:
            run(["git", "-C", partial, "sparse-checkout", "set",
                 *project.folders])
        os.rename(partial, project.src)
    head = run(["git", "-C", project.src, "rev-parse", "HEAD"]).stdout.strip()
    if head != project.commit:
        sys.exit(f"{project.src} is at {head}, expected {project.commit}")


class Build:
    """A project compiled with one version of superopt, or without."""

    def __init__(self, project, version, tool):
        self.project, self.version, self.tool = project, version, tool
        self.dir = f"{project.options.work}/{project.name}/{version}"
        self.failures = []  # files that superopt could not process
        # By file and symbol.
        self.functions = {}
        self.changed = set()
        self.constant_bytes = 0
        os.makedirs(self.dir, exist_ok=True)

    def path(self, file, extension):
        return f"{self.dir}/{file.replace('/', '_')}.{extension}"

    def compile(self, pool):
        files = self.project.files()
        self.objects = [self.path(f, "o") for f in files]
        list(pool.map(self.compile_file, files))
        p = self.project
        compiler = "clang++" if p.driver.endswith("pp") else "clang"
        driver = f"{self.dir}/driver.o"
        run([compiler, *p.compile_flags(), "-c", f"{HERE}/{p.driver}", "-o",
             driver])
        # Where code ends up in memory changes its speed, by up to 10% in one
        # case. So link the files in several orders, the same for all versions.
        # If there is only one, move its functions.
        self.benches = [f"{self.dir}/bench", *(
            f"{self.dir}/bench{i}" for i in range(1, p.options.layouts))]

        def link(index):
            objects = list(self.objects)
            if index and len(objects) == 1:
                objects = [self.move_functions(files[0], index)]
            elif index:
                random.Random(index).shuffle(objects)
            run([compiler, driver, *objects, "-lm", "-o", self.benches[index]])
        list(pool.map(link, range(len(self.benches))))

    def move_functions(self, file, seed):
        """Assembles the file with a few unused cache lines before every
        function."""
        generator = random.Random(seed)
        text = re.sub(r"^\t\.type\t\S+,@function",
                      lambda m: f"\t.skip {64 * generator.randrange(8)}, 0xcc\n"
                                + m[0],
                      open(self.path(file, "s")).read(), flags=re.M)
        moved = self.path(file, f"{seed}.s")
        with open(moved, "w") as output:
            output.write(text)
        run(["clang", "-c", moved, "-o", self.path(file, f"{seed}.o")])
        return self.path(file, f"{seed}.o")

    def compile_file(self, file):
        options = self.project.options
        mir = mir_path(self.project, file)
        if self.tool:
            before, mir = mir, self.path(file, "mir")
            command = [self.tool, f"--mcpu={options.cpu}", "--verbose", before,
                       "-o", mir] + options.tool_flags
            try:
                result = subprocess.run(command, capture_output=True, text=True,
                                        timeout=options.timeout)
                error = describe(result) if result.returncode else None
            except subprocess.TimeoutExpired:
                error = "timeout"
            if error:
                self.failures.append(f"{file}: {error}")
                shutil.copy(before, mir)
            else:
                self.changed.update(
                    (file, name) for name in re.findall(
                        r"^(\S+): \d+ -> \d+ operations", result.stderr, re.M))
        llc = [f"{options.bin}/llc", "-O3", f"-mcpu={options.cpu}",
               "-relocation-model=pic", "-start-after=finalize-isel", mir]
        run([*llc, "-filetype=obj", "-o", self.path(file, "o")])
        run([*llc, "-o", self.path(file, "s")])
        self.read_assembly(file)
        sizes = run([f"{options.bin}/llvm-size", "-A", self.path(file, "o")])
        self.constant_bytes += sum(
            int(n) for n in re.findall(r"^\.rodata\S*\s+(\d+)", sizes.stdout,
                                       re.M))

    def read_assembly(self, file):
        current = None
        for line in open(self.path(file, "s")):
            if match := re.match(r"([\w$.]+):", line):
                if not match[1].startswith(".L"):
                    current = self.functions[file, match[1]] = {
                        "instructions": 0, "stack": 0}
                elif match[1].startswith(".Lfunc_end"):
                    current = None
            elif current and re.match(r"\t[a-z]", line):
                current["instructions"] += 1
                current["stack"] += bool(re.search(
                    r"# .*(Spill|Reload)", line))


def mir_path(project, file):
    """What superopt gets as input."""
    name = file.replace("/", "_")
    return f"{project.options.work}/{project.name}/{name}.mir"


def compile_to_mir(project, pool):
    """The steps that all versions share."""
    options = project.options
    where = f"{options.work}/{project.name}"
    os.makedirs(where, exist_ok=True)

    def compile_file(file):
        base = f"{where}/{file.replace('/', '_')}"
        compiler = "clang++" if file.endswith("pp") else "clang"
        run([compiler, *project.compile_flags(), *project.library_flags,
             *project.file_flags(file), "-c", "-emit-llvm",
             f"{project.src}/{file}", "-o", f"{base}.bc"])
        # MIR refers to variables on the stack by name.
        run([f"{options.bin}/opt", "-passes=instnamer", f"{base}.bc", "-o",
             f"{base}.named.bc"])
        # Functions start at a cache line. Otherwise a shorter function moves all
        # that follow, which can change their speed by several percent.
        run([f"{options.bin}/llc", "-O3", f"-mcpu={options.cpu}",
             "-relocation-model=pic", "-align-all-functions=6",
             "-stop-after=finalize-isel",
             f"{base}.named.bc", "-o", f"{base}.mir"])
    list(pool.map(compile_file, project.files()))


def compare_code(baseline, build):
    """Adds up what superopt changed in the final code."""
    result = dict(shorter=0, saved=0, longer=0, added=0)
    for key, old in baseline.functions.items():
        new = build.functions.get(key)
        if not new:
            continue
        difference = new["instructions"] - old["instructions"]
        if difference < 0:
            result["shorter"] += 1
            result["saved"] -= difference
        elif difference > 0:
            result["longer"] += 1
            result["added"] += difference
    result["changed"] = len(build.changed)
    result["functions"] = len(baseline.functions)
    for name, b in (("before", baseline), ("after", build)):
        result[name] = dict(
            instructions=sum(f["instructions"] for f in b.functions.values()),
            stack=sum(f["stack"] for f in b.functions.values()),
            constant_bytes=b.constant_bytes)
    return result


def hot_functions(build, options):
    """How much time the benchmark spends in each function, in percent."""
    data = f"{build.dir}/perf.data"
    command = ["perf", "record", "-q", "-e", "cycles:u", "-o", data,
               f"{build.dir}/bench", *build.project.bench_arguments()]
    if not shutil.which("perf") or subprocess.run(
            command, capture_output=True).returncode:
        return {}
    report = run(["perf", "report", "-i", data, "--stdio", "--no-demangle",
                  "-F", "overhead,symbol"]).stdout
    hot = collections.Counter()
    for share, symbol in re.findall(r"^\s*([\d.]+)%\s+\[\.\]\s+(\S+)", report,
                                    re.M):
        hot[symbol] += float(share)
    return hot


def measure(builds, options):
    """Times in ns by version and case, one for each round."""
    times = {b.version: collections.defaultdict(list) for b in builds}
    checksums = {}
    for index in range(options.rounds):
        # Alternate, so that a slow drift of the clock affects all alike.
        for build in builds if index % 2 == 0 else builds[::-1]:
            command = [build.benches[index % len(build.benches)],
                       *build.project.bench_arguments()]
            if shutil.which("taskset"):
                command = ["taskset", "-c", str(options.core), *command]
            for line in run(command).stdout.splitlines():
                case, time, checksum = line.split("\t")
                times[build.version][case].append(float(time))
                if checksums.setdefault(case, checksum) != checksum:
                    build.failures.append(f"benchmark '{case}' computes "
                                          "something else")
        if sys.stdout.isatty():
            print(f"\r  round {index + 1} of {options.rounds} ", end="",
                  flush=True)
    if sys.stdout.isatty():
        print("\r" + " " * 40 + "\r", end="")
    return times


def compare_times(old, new):
    """Change in percent, and whether it is more than noise.

    Compares the runs of each round, which happen right after each other. A
    change counts if nine of ten rounds agree on the direction and it is at
    least 1%. It can still come from where the code ends up in memory if a
    project is a single file, like simdutf.
    """
    ratios = [n / o - 1 for o, n in zip(old, new)]
    change = statistics.median(ratios)
    same_sign = sum(r * change > 0 for r in ratios)
    is_clear = same_sign >= 0.9 * len(ratios) and abs(change) >= 0.01
    return 100 * change, is_clear


def table(rows, header, left=(0,)):
    """Prints rows. left has the columns that are not aligned to the right."""
    left = {i % len(header) for i in left}
    rows = [header, *rows]
    widths = [max(len(str(r[i])) for r in rows) for i in range(len(header))]
    for index, row in enumerate(rows):
        cells = [str(c).ljust(w) if i in left else str(c).rjust(w)
                 for i, (c, w) in enumerate(zip(row, widths))]
        print("  " + "  ".join(cells).rstrip())
        if index == 0:
            print("  " + "  ".join("-" * w for w in widths))
    print()


def shorten(symbol, length=60):
    """The name of a function without its namespace, template arguments and
    parameters."""
    name = symbol
    if symbol.startswith("_Z") and shutil.which("c++filt"):
        name = run(["c++filt", symbol]).stdout.strip()
        name = name.replace("(anonymous namespace)::", "")
        while (simpler := re.sub(r"<[^<>]*>", "", name)) != name:
            name = simpler
        name = re.sub(r"\(.*", "", name).split("::")[-1]
    return name if len(name) <= length else name[:length - 1] + "~"


class Stopwatch:
    """Announces steps and remembers how long each one took."""

    def __init__(self):
        self.steps = {}
        self.current = None

    def start(self, step):
        self.stop()
        print(f"  {step}", flush=True)
        self.current = step, time.monotonic()

    def stop(self):
        if self.current:
            step, start = self.current
            self.steps[step] = round(time.monotonic() - start, 1)
        self.current = None


def process(project, options, pool):
    print(f"\n== {project.name} {project.tag} ==", flush=True)
    watch = Stopwatch()
    fetch(project)
    watch.start("compiling")
    compile_to_mir(project, pool)
    builds = [Build(project, BASELINE, None),
              *(Build(project, n, t) for n, t in options.tools.items())]
    for build in builds:
        build.compile(pool)
    baseline, others = builds[0], builds[1:]
    result = {"tag": project.tag, "versions": {}}

    tests = {}
    if not options.no_test:
        watch.start("testing")
        project.prepare_tests(pool)
        for build in builds:
            tests[build.version] = project.test(build, pool)
        if tests[BASELINE]:
            sys.exit(f"tests fail without superopt: {tests[BASELINE]}")

    hot, times = {}, {}
    if not options.no_bench:
        watch.start("measuring")
        hot = hot_functions(baseline, options)
        times = measure(builds, options)
    watch.stop()
    result["seconds"] = watch.steps

    for build in others:
        failures = build.failures + tests.get(build.version, [])
        code = compare_code(baseline, build)
        result["versions"][build.version] = {"code": code,
                                             "failures": sorted(set(failures))}
    print()
    rows = []
    for label, get in (
            ("Functions changed by superopt", lambda c: c["changed"]),
            ("Functions shorter", lambda c: c["shorter"]),
            ("  by instructions", lambda c: c["saved"]),
            ("Functions longer", lambda c: c["longer"]),
            ("  by instructions", lambda c: c["added"])):
        rows.append([label, f"of {len(baseline.functions)}"
                     if label.startswith("Functions changed") else "",
                     *(get(r["code"]) for r in result["versions"].values())])
    for label, key in (("Instructions", "instructions"),
                       ("Stack spills and reloads", "stack"),
                       ("Constant data, bytes", "constant_bytes")):
        codes = [r["code"] for r in result["versions"].values()]
        rows.append([label, codes[0]["before"][key],
                     *(c["after"][key] for c in codes)])
    names = [b.version for b in others]
    table(rows, ["Final code", BASELINE, *names])

    if hot:
        by_symbol = collections.defaultdict(list)
        for file, symbol in baseline.functions:
            by_symbol[symbol].append((file, symbol))
        rows = []
        known = [s for s, _ in hot.most_common() if len(by_symbol[s]) == 1]
        for symbol in known[:options.top]:
            key = by_symbol[symbol][0]
            get = lambda b: "{instructions} ({stack})".format(**b.functions[key])
            rows.append([shorten(symbol), f"{hot[symbol]:.1f}%", get(baseline),
                         *(get(b) + ("" if key in b.changed else " =")
                           for b in others)])
        table(rows, ["Instructions (spills) in the hottest functions", "time",
                     BASELINE, *names])
        result["hot"] = {s: hot[s] for s in known[:options.top]}

    if times:
        rows = []
        for case, old in times[BASELINE].items():
            row = [case, f"{statistics.median(old) / 1000:.2f}"]
            for build in others:
                change, is_clear = compare_times(old,
                                                 times[build.version][case])
                row.append(f"{change:+.1f}%{' !' if is_clear else '  '}")
                result["versions"][build.version].setdefault("times", {})[
                    case] = {"change_percent": change, "clear": is_clear}
            rows.append(row)
        table(rows, ["Time, negative is faster; ! is more than noise",
                     "us", *names])
        result["raw_times_ns"] = times

    for name, r in result["versions"].items():
        if r["failures"]:
            print(f"  {name}: {len(r['failures'])} FAILURES")
            for failure in r["failures"][:10]:
                print(f"    {failure}")
        elif tests:
            print(f"  {name}: all tests pass")
    return result


def find_missed(tool, files, options, pool):
    """Runs superopt on MIR files. Returns the blocks by function for each."""
    def run_file(file):
        with tempfile.NamedTemporaryFile() as report:
            command = [tool, f"--mcpu={options.cpu}", f"--missed={report.name}",
                       file, "-o", os.devnull] + options.tool_flags
            try:
                result = subprocess.run(command, capture_output=True, text=True,
                                        timeout=options.timeout)
            except subprocess.TimeoutExpired:
                return None, f"{file}: timeout"
            if result.returncode:
                return None, f"{file}: {describe(result)}"
            return missed.read(report.name), None
    results = list(pool.map(run_file, files))
    failures = [error for _, error in results if error]
    if failures:
        print(f"  superopt failed for {len(failures)} of {len(files)} files:")
        for failure in failures[:10]:
            print(f"    {failure}")
        print()
    return [functions for functions, _ in results if functions is not None]


def show_missed(options, pool):
    """The report for --missed. Returns whether superopt handled all files."""
    if len(options.tools) != 1:
        sys.exit("--missed needs exactly one --tool")
    [tool] = options.tools.values()
    mir = [p for p in options.projects if p.endswith(".mir")]
    if mir:
        files = find_missed(tool, mir, options, pool)
        summary = missed.Summary()
        blocks = [f for functions in files for f in functions.items()]
        # We do not know how often anything runs, so all instructions count the
        # same.
        sizes = [sum(b["scalar"] + b["moves"] + b["modelled"] +
                     len(b["missed"]) for b in bs) for _, bs in blocks]
        for (name, bs), size in zip(blocks, sizes):
            for b in bs:
                b["frequency"] = 1
            summary.add_function(name, bs, 100 * size / sum(sizes))
        print(f"\n== {len(files)} files ==\n")
        missed.show(summary, table, shorten, "instructions", options.top)
        return len(files) == len(mir)

    summaries, all_worked = {}, True
    for name in options.projects or PROJECTS:
        project = PROJECTS[name](options)
        print(f"preparing {name}", flush=True)
        fetch(project)
        compile_to_mir(project, pool)
        baseline = Build(project, BASELINE, None)
        baseline.compile(pool)
        hot = hot_functions(baseline, options)
        if not hot:
            sys.exit("perf does not work, so we do not know what is hot")
        # Functions with the same name in several files cannot be told apart.
        names = collections.Counter(symbol for _, symbol in baseline.functions)
        inputs = [mir_path(project, f) for f in project.files()]
        files = find_missed(tool, inputs, options, pool)
        all_worked &= len(files) == len(inputs)
        summary = summaries[name] = missed.Summary()
        found = {f: bs for functions in files for f, bs in functions.items()
                 if names[f] == 1 and hot[f]}
        # The rest is the driver and the C library.
        total = sum(hot[f] for f in found)
        for f, bs in found.items():
            summary.add_function(f, bs, 100 * hot[f] / total)
    for name, summary in summaries.items():
        print(f"\n== {name}, percent of its benchmark time ==\n")
        missed.show(summary, table, shorten, "time", options.top)
    if len(summaries) > 1:
        print("\n== All projects, each counts the same ==\n")
        both = missed.Summary()
        for summary in summaries.values():
            both.merge(summary, 1 / len(summaries))
        missed.show(both, table, shorten, "time", options.top, summaries)
    path = f"{options.work}/missed.json"
    with open(path, "w") as file:
        json.dump({n: s.as_json() for n, s in summaries.items()}, file,
                  indent=1)
    print(f"  details: {path}")
    return all_worked


def summarize(results, seconds):
    print("\n== Summary ==\n")
    rows = []
    for project, result in results.items():
        for version, r in result["versions"].items():
            before, after = r["code"]["before"], r["code"]["after"]
            times = list(r.get("times", {}).values())
            mean = (statistics.geometric_mean(
                1 + t["change_percent"] / 100 for t in times) - 1
                    if times else None)
            rows.append([
                f"{project}, {version}",
                f"{after['instructions'] - before['instructions']:+}",
                f"{after['stack'] - before['stack']:+}",
                f"{100 * mean:+.2f}%" if times else "-",
                sum(t["clear"] and t["change_percent"] < 0 for t in times),
                sum(t["clear"] and t["change_percent"] > 0 for t in times),
                len(r["failures"])])
    table(rows, ["", "instructions", "spills", "mean time", "faster", "slower",
                 "failures"])
    for project, result in results.items():
        steps = result["seconds"]
        print(f"  {project} took {sum(steps.values()):.0f} s: " + ", ".join(
            f"{step} {time:.0f} s" for step, time in steps.items()))
    print(f"  total: {seconds:.0f} s")


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    add = parser.add_argument
    add("projects", nargs="*", metavar="project",
        help=f"any of {', '.join(PROJECTS)}; all by default")
    add("--tool", action="append", default=[], metavar="NAME=PATH",
        help="a superopt binary to compare; can be repeated")
    add("--build", default=f"{LLVM}/build", help="LLVM build directory")
    add("--cpu", default="znver3", help="CPU to compile for and run on")
    add("--rounds", type=int, default=15, help="benchmark runs per version")
    add("--layouts", type=int, default=5, help="positions in memory to measure")
    add("--core", type=int, default=2, help="CPU core for the benchmarks")
    add("--top", type=int, default=10, help="how many hot functions to show")
    add("--timeout", type=int, default=600, help="for superopt, per file, in s")
    add("--missed", action="store_true",
        help="report what superopt could not do instead of measuring it")
    add("--no-reuse", dest="tool_flags", action="store_const", default=[],
        const=["--no-reuse"], help="search every block on its own, so that "
        "a change to one does not affect others")
    add("--no-bench", action="store_true", help="do not measure times")
    add("--no-test", action="store_true", help="do not run the tests")
    options = parser.parse_args()

    options.bin = f"{os.path.abspath(options.build)}/bin"
    options.work = f"{os.path.abspath(options.build)}/superopt-bench"
    options.tools = {}
    for tool in options.tool or [f"superopt={options.bin}/superopt"]:
        name, separator, path = tool.partition("=")
        if not separator or not re.fullmatch(r"[\w.-]+", name) or \
                name == BASELINE:
            parser.error(f"--tool needs NAME=PATH, not '{tool}'")
        if not os.access(path, os.X_OK):
            parser.error(f"cannot run {path}")
        options.tools[name] = os.path.abspath(path)
    unknown = set(options.projects) - set(PROJECTS)
    if options.missed and all(p.endswith(".mir") for p in options.projects):
        unknown = [p for p in unknown if not os.path.exists(p)]
    if unknown:
        parser.error(f"unknown project: {', '.join(unknown)}")
    if options.rounds < 1 or options.layouts < 1:
        parser.error("--rounds and --layouts have to be at least 1")
    for name in ("llc", "opt", "llvm-size"):
        if not os.path.exists(f"{options.bin}/{name}"):
            sys.exit(f"build {name} first: ninja -C {options.build} llc opt "
                     "llvm-size superopt")
    os.makedirs(f"{options.work}/src", exist_ok=True)
    description = describe_run(options)

    start = time.monotonic()
    if options.missed:
        with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
            all_worked = show_missed(options, pool)
        print(f"  took {time.monotonic() - start:.0f} s")
        sys.exit(0 if all_worked else 1)
    results = {}
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
        for name in options.projects or PROJECTS:
            results[name] = process(PROJECTS[name](options), options, pool)
    summarize(results, time.monotonic() - start)
    path = f"{options.work}/results.json"
    with open(path, "w") as file:
        json.dump({"run": description, **results}, file, indent=1)
    print(f"  details: {path}")
    failed = any(r["failures"] for p in results.values()
                 for r in p["versions"].values())
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
