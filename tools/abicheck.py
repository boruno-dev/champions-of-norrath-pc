"""Does every generated function keep the PS2 compiler's calling convention? (22 Dec; for tools/narrow.py --abi)

Convention (EE GCC): arguments a0-a3, t0-t3 (r4-r11), f12-f19; results v0, v1 (r2, r3), f0; kept by the callee s0-s7, gp, sp,
fp (r16-r23, r28-r30), f20-f31; everything else (at, v0, v1, a*, t*, f0-f19, hi, lo, the FPU condition) is dead across a call.
Checked on every path of every function (a may-analysis: each register is E = as at entry, K = left by a call, D = defined):
  entry:   a register read while it may be E, that is not an argument / kept register (the caller passes something else);
  call:    a register read while it may be K, that is not a result (the function counts on what a callee leaves);
  entry:   also a kept register read as a value before it is set (a piece of another function, reached by computed goto);
  kept:    a return or a jump through a register with a kept register that may be neither untouched nor loaded back from the stack slot it was saved in.
usage: python abicheck.py [-v] out/gen_*.c   -> the functions that break it, by kind"""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from localize import P, strip_comments  # noqa: E402

REG = re.compile(r"c->r\[(\d+)\]")
FREG = re.compile(r"c->fpr\[(\d+)\]")
CALL = re.compile(r"\b([A-Za-z_]\w*)\(c([,)])")
FCALL = re.compile(r"^(f_[0-9a-f]{8}(_gen)?|ee_call)$")
F0, CC, HI, LO, HI1, LO1, SA = 32, 64, 65, 66, 67, 68, 69
KEPT = set(range(16, 24)) | {28, 29, 30} | set(range(F0 + 20, F0 + 32))
ARGS = set(range(4, 12)) | set(range(F0 + 12, F0 + 20))
RESULTS = {2, 3, F0, F0 + 1}
FROM = {2: 70, 3: 71, F0: 72, F0 + 1: 73}      # state entries: the callees that may have left the value of v0, v1, f0, f1
ENTRY_OK = ARGS | KEPT | {0, 31}
ALL = [r for r in range(1, 70)]
NAME = {CC: "fcc", HI: "hi", LO: "lo", HI1: "hi1", LO1: "lo1", SA: "sa"}
SLOT = r"\(uint32_t\)(?:\(c->r\[29\] \+ (-?\d+)\)|c->r\[29\])"
SAVE = [(re.compile(r"^ee_wr64s?\(c, " + SLOT + r", c->r\[(\d+)\]\)$"), 0), (re.compile(r"^ee_wr32s?\(c, " + SLOT + r", c->fpr\[(\d+)\]\.u\)$"), F0)]
SAVEQ = re.compile(r"^ee_sqs?\(c, (\d+), " + SLOT + r"\)$")
LOAD = [(re.compile(r"^c->r\[(\d+)\] = ee_rd64\(c, " + SLOT + r"\)$"), 0), (re.compile(r"^c->fpr\[(\d+)\]\.u = ee_rd32\(c, " + SLOT + r"\)$"), F0)]
LOADQ = re.compile(r"^ee_lq\(c, (\d+), " + SLOT + r"\)$")


def regname(r):
    return NAME.get(r) or (f"f{r - F0}" if r >= F0 else f"r{r}")


def save_of(t):
    """(register, slot) if t stores a register in a stack slot"""
    for p, b in SAVE:
        m = p.match(t)
        if m:
            return b + int(m.group(2)), int(m.group(1) or 0)
    m = SAVEQ.match(t)
    return (int(m.group(1)), int(m.group(2) or 0)) if m else None


def load_of(t):
    for p, b in LOAD:
        m = p.match(t)
        if m:
            return b + int(m.group(1)), int(m.group(2) or 0)
    m = LOADQ.match(t)
    return (int(m.group(1)), int(m.group(2) or 0)) if m else None


def effects(t):
    """(reads, writes, is a game call) of one expression statement"""
    rs, ws, call = set(), set(), False
    m = re.match(r"^c->r\[(\d+)\] = (.*)$", t, re.S)
    body = t
    if m:
        ws.add(int(m.group(1))); body = m.group(2)
    else:
        m = re.match(r"^c->fpr\[(\d+)\]\.[uf] = (.*)$", t, re.S)
        if m:
            ws.add(F0 + int(m.group(1))); body = m.group(2)
        else:
            m = re.match(r"^c->(hi1|lo1|hi|lo|sa) = (.*)$", t, re.S)
            if m:
                ws.add({"hi": HI, "lo": LO, "hi1": HI1, "lo1": LO1, "sa": SA}[m.group(1)]); body = m.group(2)
            elif t.startswith("c->fcr31 = "):
                ws.add(CC); body = t[len("c->fcr31 = "):].split("?")[0]
    rs |= {int(x) for x in REG.findall(body)} | {F0 + int(x) for x in FREG.findall(body)}
    if "c->fcr31" in body:
        rs.add(CC)
    for k, v in (("hi1", HI1), ("lo1", LO1), ("hi", HI), ("lo", LO), ("sa", SA)):
        if re.search(rf"c->{k}\b", body):
            rs.add(v)
    for m in CALL.finditer(body):
        n = m.group(1)
        a = [int(x) for x in re.match(r"[^)]*", body[m.end(1) + 1:]).group(0).split(",")[1:] if x.strip().isdigit()]
        if FCALL.match(n):
            call = True
        elif n in ("ee_syscall", "ee_break", "ee_unimpl", "ee_cop0_op"):
            rs |= set(range(3, 12)) if n == "ee_syscall" else set()          # v1 = number; a0-a3, t0-... (GetGsDxDyOffset takes five)
            ws |= {2} if n == "ee_syscall" else set()
        elif n in ("ee_lq", "ee_ldl", "ee_lwl", "ee_qmfc2") and a:
            ws.add(a[0])
        elif n in ("ee_ldr", "ee_lwr") and a:
            ws.add(a[0])
        elif n in ("ee_sq", "ee_sqs", "ee_sdl", "ee_sdr", "ee_swl", "ee_swr", "ee_qmtc2") and a:
            rs.add(a[0])
        elif re.match(r"ee_(mult|madd|div)", n) and len(a) >= 3:
            one = n.endswith("1")
            rs |= {a[1], a[2]}
            if n.startswith("ee_madd"):
                rs |= {HI1, LO1} if one else {HI, LO}
            if not n.startswith("ee_div") and a[0]:
                ws.add(a[0])
            ws |= {HI1, LO1} if one else {HI, LO}
        elif n.startswith("mmi_") and len(a) >= 3:
            ws.add(a[0]); rs |= {a[1], a[2]}
    return rs - {0}, ws - {0}, call


class Checker:
    def __init__(self, text):
        self.body = P(text).stmts(None)
        self.L = {}
        self.bad = {}
        self.saves = {}
        self.changed = False
        self.reread = set()          # kept registers read again after they were loaded back
        self.entry = set()           # registers read while they may hold the value from the entry
        self.passed = {}             # callee (None: through a register) -> argument registers that may still hold the entry value
        self.callees = set()
        self.result = set()          # (callee, r): v0, v1, f0, f1 read after a call
        self.leaves = set()          # results that may still be the entry value at a return
        self.via = set()             # (callee, r): results that may be what a callee left, at a return

    def flag(self, kind, r, t):
        self.bad.setdefault((kind, r), t[:110])

    def merge(self, lab, s):
        o = self.L.get(lab)
        n = s if o is None else [a | b for a, b in zip(o, s)]        # (the last four are sets: | works for both)
        if n != o:
            self.L[lab] = n; self.changed = True

    def use(self, s, rs, t):
        for r in rs:
            v = s[r]
            if v & 8:
                self.reread.add(r)
            if v & 1:
                self.entry.add(r)
            if v & 1 and (r not in ENTRY_OK or r in KEPT - {28, 29}):      # (a kept register read as a value: only a piece of a function)
                self.flag("entry", r, t)
            if v & 2 and r not in RESULTS:
                self.flag("call", r, t)
            elif v & 2:
                self.result.update((g, r) for g in s[FROM[r]])

    # state per register: bit 0 E, bit 1 K, bit 2 D, bit 3 (kept registers) loaded back from its slot
    def expr(self, t, s):
        s = list(s)
        sv, ld = save_of(t), load_of(t)
        if sv and s[sv[0]] == 1 and (sv[0] in KEPT or sv[0] == 31):       # the prologue: the caller's value goes to its slot
            self.saves.setdefault(sv[0], set()).add(sv[1])
            return s
        rs, ws, call = effects(t)
        self.use(s, rs, t)
        if call:
            g = FCALL.match(t[:t.index("(")]) if "(" in t else None
            g = g.group(1) if g and g.group(1) != "ee_call" else None
            self.callees.add(g)
            if s[31] & 8:
                self.reread.add(31)
            self.passed.setdefault(g, set()).update(r for r in ARGS | {31} if s[r] & 1)
            for r in ALL:
                if r not in KEPT:
                    s[r] = 2
            for r in FROM.values():
                s[r] = frozenset((g,))
        for r in ws:
            s[r] = 8 if ld and ld[0] == r and (r in KEPT or r == 31) and ld[1] in self.saves.get(r, ()) else 4
        return s

    def stmt(self, st, s):
        k = st[0]
        if k == "label":
            if s is not None:
                self.merge(st[1], s)
            return self.L.get(st[1])
        if s is None:
            return None
        if k == "block":
            for i, x in enumerate(st[1]):
                if x[0] == "ret" and i and st[1][i - 1][0] == "expr" and st[1][i - 1][1].startswith("ee_call(") and s is not None:
                    # a jump through a register: a tail call (its frame is closed: nothing to check) or the switch's
                    # "target not in the table" case, which stops the program
                    # (which has the switch in front). Else a jump into another piece of the same function (computed goto:
                    # the regular expression matcher f_00135de8 and others), which finds this one's values in every register.
                    if not any(y[0] == "switch" for y in st[1][:i]):
                        for r in KEPT - {29}:
                            if s[r] & 6:
                                self.flag("kept", r, "jump through a register")
                    return None
                s = self.stmt(x, s)
            return s
        if k == "goto":
            self.merge(st[1], s); return None
        if k == "ret":
            for r, i in FROM.items():
                if s[r] & 1:
                    self.leaves.add(r)
                if s[r] & 2:
                    self.via.update((g, r) for g in s[i])
            for r in KEPT:
                if s[r] & 6 and r != 29:
                    self.flag("kept", r, "return")
            return None
        if k == "switch":
            self.use(s, effects(st[1])[0], st[1])
            for _, l in st[2]:
                self.merge(l, s)
            return s
        if k == "if":
            self.use(s, effects(st[1])[0], st[1])
            b = self.stmt(st[2], s)
            return s if b is None else [x | y for x, y in zip(s, b)]
        if k == "expr":
            m = re.match(r"^(?:int|uint32_t|uint64_t) \w+ = (.*)$", st[1], re.S)
            return self.expr(m.group(1) if m else st[1], s)
        raise ValueError(k)

    def run(self):
        for _ in range(100):
            self.changed = False
            s = [1] * 70 + [frozenset()] * 4
            for st in self.body:
                s = self.stmt(st, s)
            if s is not None:
                self.stmt(("ret", 0), s)
            if not self.changed:
                return self.bad
        raise ValueError("no fixpoint")


def saves_of(func):
    """[(slot, register)] of one function's prologue saves (func: its whole text)"""
    ck = Checker(strip_comments(func[func.index("{") + 1:func.rindex("}")]))
    ck.run()
    return [(k, r) for r, ks in ck.saves.items() for k in ks]


def functions(path, unpatch=None):
    src = open(path, encoding="utf-8", errors="surrogateescape").read()
    lines = (unpatch(src) if unpatch else src).split("\n")
    k = 0
    while k < len(lines):
        if lines[k].startswith("void f_") and lines[k].endswith("{") and k and lines[k - 1].startswith("/* "):
            j = k + 1
            while lines[j] != "}":
                j += 1
            yield lines[k - 1][3:-3], lines[k][5:15], strip_comments("\n".join(lines[k + 1:j]))
            k = j
        k += 1


def open_jumps():
    """functions in several pieces, with their pieces (tools/open_jumps.py)"""
    p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "data", "open_jumps.txt")
    return {f for l in open(p) if l[0] != "?" for f in l.split()}


def program(paths, unpatch=None):
    """The whole program: {"exact": functions that must keep exact register semantics (the ones that break the convention, the
    callers of those that take or change registers outside it, the callees of those that read what a call leaves),
    "in": {function: argument registers it (or what it calls) may read}, "ra": functions that read r31 as a value}"""
    direct, passed, callees, info, bad, deep, n = {}, {}, {}, {}, {}, [], 0
    pieces = open_jumps()
    for p in paths:
        for name, f, text in functions(p, unpatch):
            n += 1
            try:
                ck = Checker(text)
                b = ck.run()
            except (ValueError, AssertionError, IndexError):
                b, ck = {("entry", 0): "", ("call", 0): "", ("kept", 0): ""}, None
            if f in pieces:
                b = {("entry", 0): "", ("kept", 0): "", **b}
            if b:
                bad[f] = {k for k, _ in b}
                if any(k == "call" and r not in (HI, 31) for k, r in b):       # (hi: only the unused half of a madd; r31: messages)
                    deep.append(f)
            direct[f] = (ck.entry & (ARGS | {31})) if ck else ARGS | {31}
            passed[f] = ck.passed if ck else {}
            callees[f] = ck.callees if ck else set()
            info[f] = (ck.leaves, ck.via, ck.result) if ck else (RESULTS, set(), set())
    live = {f: set(d) for f, d in direct.items()}
    ch = True
    while ch:
        ch = False
        for f, ps in passed.items():
            for g, rs in ps.items():
                a = (rs if g not in live else rs & live[g]) - live[f]          # (g unknown: native or through a register: all)
                if a:
                    live[f] |= a; ch = True
    # A result register that a function may not write (a path without a return value), read by a caller afterwards: the value is
    # then the one from before the call, so it has to be passed in like an argument.
    leaves = {f: set(i[0]) for f, i in info.items()}
    ch = True
    while ch:
        ch = False
        for f, i in info.items():
            a = {r for g, r in i[1] if r in leaves.get(g, RESULTS)} - leaves[f]
            if a:
                leaves[f] |= a; ch = True
    want = [(g, r) for i in info.values() for g, r in i[2]]
    n_through = 0
    while want:
        g, r = want.pop()
        if g in live and r in leaves[g] and r not in live[g]:
            live[g].add(r); n_through += 1
            want += [x for x in info[g][1] if x[1] == r]
    exact, seen = set(bad), set()
    for f, cs in callees.items():
        if any("entry" in bad.get(g, ()) or "kept" in bad.get(g, ()) for g in cs if g):
            exact.add(f)
        if "call" in bad.get(f, ()):
            exact |= {g for g in cs if g}
    while deep:                      # what a callee leaves in a register also depends on everything it calls
        for g in callees.get(deep.pop(), ()):
            if g and g not in seen:
                seen.add(g); exact.add(g); deep.append(g)
    return {"exact": exact, "in": live, "n": n, "bad": bad, "through": n_through}


def main():
    args = sys.argv[1:]
    verbose = args[:1] == ["-v"]
    n, bad, fail = 0, {}, 0
    for p in args[1 if verbose else 0:]:
        for name, f, text in functions(p):
            n += 1
            try:
                b = Checker(text).run()
            except (ValueError, AssertionError, IndexError) as e:
                fail += 1
                print(f"  not analysed: {f} {name}: {str(e)[:80]}")
                continue
            if b:
                bad[f] = (name, b)
    kinds = {}
    for f, (name, b) in bad.items():
        for (k, r) in b:
            kinds.setdefault(k, {}).setdefault(f, []).append(regname(r))
    print(f"{n} functions, {fail} not analysed, {len(bad)} break the convention")
    for k, fs in kinds.items():
        print(f"{k}: {len(fs)} functions")
        if verbose:
            for f, rs in list(fs.items())[:400]:
                print(f"   {f} {bad[f][0]}: {' '.join(sorted(rs))}   e.g. {bad[f][1][next(x for x in bad[f][1] if x[0] == k)]}")


if __name__ == "__main__":
    main()
