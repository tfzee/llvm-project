"""Summarizes what superopt does not support yet and where it gave up.

Used by run.py --missed. The data is what superopt --missed=FILE writes: one JSON
object for each block.
"""

import collections
import json
import re

# By the name of the instruction without its operands. The first match counts.
FAMILIES = [(name, re.compile(pattern)) for name, pattern in (
    ("add, subtract", r"P(ADD|SUB)[BWDQ]$"),
    ("add, subtract with saturation", r"P(ADD|SUB)U?S[BW]$"),
    ("compare", r"PCMP(EQ|GT)[BWDQ]$"),
    ("minimum, maximum, absolute", r"P(MIN|MAX|ABS)"),
    ("multiply", r"P(MUL|MADD)"),
    ("average, sum of differences", r"(PAVG|M?PSADBW)"),
    ("horizontal add, subtract", r"PH(ADD|SUB|MIN)"),
    ("negate by sign", r"PSIGN"),
    ("pack with saturation", r"PACK[SU]S"),
    ("sign extension", r"PMOVSX"),
    ("shift by a register", r"PS(LL|RL|RA)V?[WDQ]$"),
    ("blend by a register", r"P?BLENDV"),
    ("table lookup (PSHUFB)", r"PSHUFB$"),
    ("other permutes by a register", r"PERM(D|PS|ILPS|ILPD)$"),
    ("insert element", r"(PINSR|INSERTPS)"),
    ("vector to scalar", r"(PEXTR|EXTRACTPS|MOVPDI2DI|MOVPQIto64|MOVSS2DI|"
                         r"MOVSDto64|P?MOVMSK)"),
    ("scalar to vector", r"(MOVDI2|MOV64to)"),
    ("test", r"P?TEST"),
    ("shuffles and logic that we have",
     r"(PSHUF|P?UNPCK|SHUFP|P?BLEND|PERM|PALIGN|PMOVZX|P?BROADCAST|MOVDDUP|"
     r"MOVS[LH]DUP|MOVLHPS|MOVHLPS|MOVZPQI|P?AND|P?OR|P?XOR|PS[LR]|INSERT|"
     r"EXTRACT|MOVS[SD]|MOVQI2|V?_?SET)"),
    ("floating point", r"(CVT|FM|FN|.*(PS|PD|SS|SD|PH|SH)$)"),
)]


def mnemonic(opcode):
    """VPADDDYrr -> PADDD"""
    name = re.sub(r"_(alt|Int|REV)$", "", opcode)
    name = re.sub(r"(Z128|Z256|Z|Y)?[a-z]+$", "", name)
    return name.removeprefix("V")


def family(name):
    return next((f for f, pattern in FAMILIES if pattern.match(name)), "other")


class Summary:
    """Adds up blocks. Every instruction has a weight, in percent of all."""

    def __init__(self):
        self.kinds = collections.Counter()  # weight of instructions
        self.missed = collections.defaultdict(lambda: dict(
            weight=0, count=0, neighbours=0, opcodes=collections.Counter(),
            functions=collections.Counter()))
        self.limits = collections.defaultdict(lambda: dict(
            weight=0, blocks=0, functions=collections.Counter()))
        self.rejected = collections.defaultdict(lambda: dict(
            weight=0, blocks=0, saved=0, functions=collections.Counter()))
        self.functions = {}

    def add_function(self, name, blocks, share):
        """Adds the blocks of a function that takes share of the time.

        We only know the time for whole functions. Within one it is divided by
        how often LLVM expects the blocks to run, as if all instructions were
        equally slow.
        """
        def size(b):
            return b["scalar"] + b["moves"] + b["modelled"] + len(b["missed"])
        total = sum(b["frequency"] * size(b) for b in blocks)
        if not total or not share:
            return
        mine = self.functions[name] = collections.Counter()
        for block in blocks:
            unit = share * block["frequency"] / total  # for one instruction
            for kind in ("scalar", "moves", "modelled"):
                mine[kind] += unit * block[kind]
            for m in block["missed"]:
                opcode = mnemonic(m["opcode"])
                reason = m["reason"]
                row = self.missed[family(opcode), reason]
                row["weight"] += unit
                row["count"] += 1
                row["neighbours"] += m["neighbour"]
                row["opcodes"][opcode] += unit
                row["functions"][name] += unit
                mine["missed"] += unit
                mine["family", family(opcode)] += unit
            for table, key in ((self.limits, "limits"),
                               (self.rejected, "rejected")):
                for reason, number in block[key].items():
                    row = table[reason]
                    row["weight"] += unit * size(block)
                    row["blocks"] += 1
                    row["functions"][name] += unit * size(block)
                    if key == "rejected":
                        row["saved"] += number
        for kind in ("scalar", "moves", "modelled", "missed"):
            self.kinds[kind] += mine[kind]

    def merge(self, other, factor):
        for kind, weight in other.kinds.items():
            self.kinds[kind] += factor * weight
        for table, others in ((self.missed, other.missed),
                              (self.limits, other.limits),
                              (self.rejected, other.rejected)):
            for key, row in others.items():
                for field, value in row.items():
                    if isinstance(value, collections.Counter):
                        for k, v in value.items():
                            table[key][field][k] += factor * v
                    else:
                        table[key][field] += (
                            factor * value if field == "weight" else value)

    def as_json(self):
        return {
            "kinds": self.kinds,
            "missed": [{"family": f, "reason": r, **row}
                       for (f, r), row in self.missed.items()],
            "limits": self.limits, "rejected": self.rejected}


def read(path):
    """The blocks of each function in a file that superopt wrote."""
    functions = collections.defaultdict(list)
    for line in open(path):
        block = json.loads(line)
        functions[block["function"]].append(block)
    return functions


def percent(weight):
    return "<0.1%" if 0 < weight < 0.05 else f"{weight:.1f}%"


def show(summary, table, shorten, unit, top, per_project=None):
    """Prints a summary. per_project adds a column for each of these."""
    per_project = per_project or {}

    print(f"  Share of {unit}:")
    for kind, text in (
            ("scalar", "no vectors, superopt cannot help"),
            ("moves", "loads, stores and copies of vectors"),
            ("modelled", "supported vector instructions"),
            ("missed", "vector instructions that are not supported")):
        print(f"    {percent(summary.kinds[kind]):>6}  {text}")
    print()

    def most(counter, number, name=lambda n: n):
        return ", ".join(name(k) for k, _ in counter.most_common(number))

    def by_weight(rows):
        return sorted(rows.items(), key=lambda r: -r[1]["weight"])

    rows = []
    for (group, reason), row in by_weight(summary.missed)[:top]:
        rows.append([
            f"{group}: {reason}"
            if reason != "unsupported instruction" else group,
            percent(row["weight"]),
            *(percent(p.missed[group, reason]["weight"])
              if (group, reason) in p.missed else "-"
              for p in per_project.values()),
            row["count"], f"{100 * row['neighbours'] / row['count']:.0f}%",
            most(row["opcodes"], 3)])
    if rows:
        table(rows, ["Not supported yet", unit, *per_project, "count",
                     "next to supported", "mostly"], left={0, -1})

    rows = [[reason, percent(row["weight"]), row["blocks"],
             most(row["functions"], 2, lambda n: shorten(n, 30))]
            for reason, row in by_weight(summary.limits)]
    if rows:
        table(rows, ["Limits that we ran into", f"{unit} of these blocks",
                     "blocks", "mostly in"], left={0, -1})

    rows = [[reason, percent(row["weight"]), row["blocks"], row["saved"],
             most(row["functions"], 2, lambda n: shorten(n, 30))]
            for reason, row in by_weight(summary.rejected)]
    if rows:
        table(rows, ["Shorter versions that we found but rejected",
                     f"{unit} of these blocks", "blocks", "instructions",
                     "mostly in"], left={0, -1})

    rows = []
    hottest = sorted(summary.functions.items(),
                     key=lambda f: -sum(f[1][k] for k in (
                         "scalar", "moves", "modelled", "missed")))
    for name, mine in hottest[:top]:
        total = sum(mine[k] for k in ("scalar", "moves", "modelled", "missed"))
        families = collections.Counter({k[1]: v for k, v in mine.items()
                                        if isinstance(k, tuple)})
        rows.append([shorten(name, 45), percent(total),
                     *(f"{100 * mine[k] / total:.0f}%"
                       for k in ("scalar", "moves", "modelled", "missed")),
                     most(families, 2)])
    if rows:
        table(rows, ["Functions", unit, "scalar", "moves", "supported",
                     "missing", "mostly"], left={0, -1})
