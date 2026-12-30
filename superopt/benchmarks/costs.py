#!/usr/bin/env python3
"""The speed of instructions: what superopt assumes and what a CPU does.

    costs.py check --cpu znver4
        Measures every instruction that superopt knows on this machine with
        llvm-exegesis, and shows where superopt is wrong. Needs an LLVM that was
        built with libpfm, and access to performance counters:
            sudo sysctl kernel.perf_event_paranoid=1

    costs.py import instructions.xml --cpu znver4
        Makes lib/X86/X86CostsZnver4.inc from the measurements of uops.info,
        which are at https://uops.info/instructions.xml.
"""

import argparse
import os
import re
import subprocess
import sys
import xml.etree.ElementTree

HERE = os.path.dirname(os.path.abspath(__file__))
LLVM = os.path.dirname(os.path.dirname(HERE))
ARCHITECTURES = {"znver4": "ZEN4"}

# uops.info takes the lower half in these, which is only a move. These are for
# the upper one, mostly from https://github.com/llvm/llvm-project/issues/246724.
CORRECTIONS = [
    (r"VEXTRACT[FI](128|\d+X\dZ256)rr", 3, 0.5),
    (r"VSHUF[FI]\d+X\dZ256rr", 3, 0.5),  # the same as VPERM2I128
    (r"VEXTRACT[FI](64X4|32X8)Zrr", 4, 1.0),
]


def known_costs(options):
    """What superopt assumes, by name: latency and cycles per instruction."""
    output = subprocess.run(
        [f"{options.bin}/superopt", "--costs", f"--mcpu={options.cpu}"],
        capture_output=True, text=True, check=True).stdout
    return {name: (float(latency), float(throughput)) for
            name, latency, throughput in map(str.split, output.splitlines())}


def assembly(instruction):
    """An instruction of uops.info with registers, or None."""
    is_evex = instruction.get("evex") == "1"
    operands, mask = [], ""
    for number, operand in enumerate(instruction.findall("operand")):
        if operand.get("suppressed") == "1":
            continue
        kind, width = operand.get("type"), operand.get("width")
        if kind == "imm":
            operands.append("1")
        elif kind == "mem":
            operands.append(f"{operand.get('memory-prefix', '')} [rax]")
        elif kind != "reg":
            return None
        elif operand.get("opmask") == "1":
            mask = "{k1}"
        elif (operand.text or "").startswith(("XMM", "YMM", "ZMM")):
            # Only EVEX can use the upper registers.
            operands.append(f"{operand.text[:3].lower()}"
                            f"{number + 1 + 16 * is_evex}")
        elif re.match(r"K\d", operand.text or ""):
            operands.append(f"k{number + 2}")
        elif width in ("32", "64"):
            operands.append({"32": "ecx", "64": "rcx"}[width])
        else:
            return None
    if not operands:
        return None
    if instruction.get("zeroing") == "1":
        mask += "{z}"
    return f"{instruction.get('asm')} {operands[0]} {mask}" + "".join(
        f", {o}" for o in operands[1:])


def opcode_names(lines, options):
    """What LLVM calls the instructions, or None for what it does not accept."""
    result = subprocess.run(
        [f"{options.bin}/llvm-mc", "-triple=x86_64", f"-mcpu={options.cpu}",
         "-x86-asm-syntax=intel", "-show-inst"],
        input=".intel_syntax noprefix\n" + "\n".join(lines) + "\n",
        capture_output=True, text=True)
    failed = {int(n) - 2 for n in
              re.findall(r"^<stdin>:(\d+):\d+: error", result.stderr, re.M)}
    names = iter(re.findall(r"<MCInst #\d+ (\w+)", result.stdout))
    return [None if i in failed else next(names) for i in range(len(lines))]


def import_costs(options):
    architecture = ARCHITECTURES[options.cpu]
    lines, costs = [], []
    for _, item in xml.etree.ElementTree.iterparse(options.file):
        if item.tag != "instruction":
            continue
        measurement = item.find(
            f"architecture[@name='{architecture}']/measurement")
        if measurement is not None and \
                item.get("extension", "").startswith("AVX") and \
                (line := assembly(item)):
            latencies = []
            # Masks arrive as fast as vectors, except in a few cases that only
            # wait because of how they were measured.
            masks = {o.get("idx") for o in item.findall("operand")
                     if o.get("opmask") == "1"}
            for latency in measurement.findall("latency"):
                if latency.get("target_op") != "1" or \
                        latency.get("start_op") in masks or \
                        latency.get("start_op") == "1" and \
                        latency.get("cycles") == "0":
                    continue
                exact = latency.get("cycles_is_upper_bound") != "1"
                latencies.append(
                    float(latency.get("cycles") or 0) if exact else 0)
            throughput = min(float(measurement.get(key)) for key in
                             ("TP_loop", "TP_unrolled")
                             if measurement.get(key))
            lines.append(line)
            # If one of them is not known, neither is the slowest.
            costs.append((max(latencies) if latencies and all(latencies) else 0,
                          throughput))
        item.clear()
    measured = {}
    for name, cost in zip(opcode_names(lines, options), costs):
        if name:
            measured.setdefault(name, cost)
    known = known_costs(options)
    path = f"{HERE}/../lib/X86/X86Costs{options.cpu.capitalize()}.inc"
    rows = []
    for name in known:  # in the order of opcodes
        if name not in measured:
            continue
        latency, throughput = measured[name]
        for pattern, *correction in CORRECTIONS:
            if re.match(pattern, name):
                latency, throughput = correction
        rows.append(f"COST({name}, {round(latency)}, "
                    f"{round(100 * throughput)})\n")
    with open(path, "w") as file:
        file.write("// Made by benchmarks/costs.py from the measurements of "
                   "https://uops.info.\n// Name, latency, and hundredths of a "
                   "cycle for each instruction.\n\n")
        file.writelines(rows)
    missing = [name for name in known if name not in measured]
    print(f"{len(rows)} instructions, {len(missing)} without a measurement")
    print("  " + " ".join(missing))


def measure(names, mode, options):
    """Cycles by name, for those that llvm-exegesis can measure alone."""
    result = {}
    size = 50
    for start in range(0, len(names), size):
        print(f"\r  {mode}: {start} of {len(names)}", end="", file=sys.stderr,
              flush=True)
        process = subprocess.run(
            ["taskset", "-c", str(options.core),
             f"{options.bin}/llvm-exegesis", f"--mode={mode}",
             f"--opcode-name={','.join(names[start:start + size])}",
             "--repetition-mode=min", "--loop-body-size=64",
             *options.exegesis], capture_output=True, text=True)
        if "---" not in process.stdout:
            sys.exit(f"\nllvm-exegesis failed:\n{process.stderr[-2000:]}\n"
                     f"{__doc__}")
        for document in process.stdout.split("\n---\n"):
            code = re.search(r"^  instructions:\n((?:    - .*\n)+)", document,
                             re.M)
            value = re.search(r"value: ([\d.e+-]+)", document)
            if not code or not value or re.search(r"^error: +'?[^'\s]",
                                                  document, re.M):
                continue
            used = {re.match(r"\s+- '?(\w+)", line)[1]
                    for line in code[1].splitlines()}
            if len(used) == 1:  # otherwise, it waits for something else, too
                [name] = used
                result[name] = min(result.get(name, 1e9), float(value[1]))
    print("\r" + " " * 50 + "\r", end="", file=sys.stderr)
    return result


def check(options):
    known = known_costs(options)
    names = list(known)
    if options.only:
        names = [n for n in names if re.search(options.only, n)]
    latencies = measure(names, "latency", options)
    throughputs = measure(names, "inverse_throughput", options)
    wrong = 0
    print(f"{'':32}{'latency':>18}{'cycles for each':>20}")
    print(f"{'':32}{'superopt':>10}{'CPU':>8}{'superopt':>12}{'CPU':>8}")
    for name in names:
        latency, throughput = known[name]
        cpu_latency = latencies.get(name)
        cpu_throughput = throughputs.get(name)
        # A bit more is always needed for the loop around it.
        is_wrong = (cpu_latency is not None and
                    abs(cpu_latency - latency) > 0.3) or \
            (cpu_throughput is not None and
             abs(cpu_throughput - throughput) > 0.1 + 0.1 * throughput)
        wrong += is_wrong
        if is_wrong or options.all:
            show = lambda v: "-" if v is None else f"{v:.2f}"
            print(f"{name:32}{latency:10.0f}{show(cpu_latency):>8}"
                  f"{throughput:12.2f}{show(cpu_throughput):>8}")
    print(f"{wrong} of {len(names)} differ; measured {len(latencies)} latencies"
          f" and {len(throughputs)} throughputs")


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    for name, run in (("check", check), ("import", import_costs)):
        command = commands.add_parser(name)
        command.set_defaults(run=run)
        command.add_argument("--build", default=f"{LLVM}/build",
                             help="LLVM build directory")
        command.add_argument("--cpu", default="znver4")
        if name == "import":
            command.add_argument("file", help="instructions.xml")
            continue
        command.add_argument("--core", type=int, default=2)
        command.add_argument("--only", help="regular expression for names")
        command.add_argument("--all", action="store_true",
                             help="also show what is right")
        command.add_argument("--exegesis", action="append", default=[],
                             metavar="OPTION", help="passed to llvm-exegesis")
    options = parser.parse_args()
    options.bin = f"{os.path.abspath(options.build)}/bin"
    if options.command == "import" and options.cpu not in ARCHITECTURES:
        parser.error(f"only for {', '.join(ARCHITECTURES)}")
    options.run(options)


if __name__ == "__main__":
    main()
