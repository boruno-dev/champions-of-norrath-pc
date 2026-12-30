"""Registers in C locals under the PS2 calling convention (22 Dec). The next step after tools/narrow.py, which keeps every
register exact at every call and return; here tools/abicheck.py has shown, for the whole program, which functions keep the
convention, and in those
  - a call stores only the argument registers the callee may read (abicheck's "in" sets; all of them for a call through a
    register), $sp, and $ra where it is read as a value; after it only v0, v1, f0, f1 are loaded. The kept registers
    (s0-s7, fp, f20-f31) stay in the caller's locals and their c->r[] entries are never touched, so they need no
  - prologue saves / epilogue restores: those stack accesses are dropped (their slots keep whatever the stack held);
  - a return stores v0, v1, f0, f1 only (and $sp if it was changed in c->r[29]).
Each register n is two 32-bit locals, rN (low) and hN (high). X = registers whose value is canonical (hN not computed yet: it
is the sign of rN). M = registers equal to their c->r[] entry. W = registers whose c->r[] entry this function has written.
F = FPU locals that differ from c->fpr[]. The FPU condition is a local. An unaligned pair (ldl+ldr, sdl+sdr, lwl+lwr, swl+swr)
is one access. Functions that break the convention, their neighbours as abicheck lists them, and those with system calls or
anything unknown go through tools/narrow.py (exact), or stay as they are.
Memory (runtime/ee.h, "game code through host pointers"): a base register rN is translated once, where it is first used, to a
host pointer pN; accesses through it are plain loads and stores. V = registers whose pN is valid (kept up by moves and small
additions, across labels and calls), T = those that point into the stack (no page check for stores), C = registers with a known
constant. Stores near each other share one page check (cov). Where a base turns out to be a hardware address (ee_xl gives 0),
the function goes on in a second copy of its code, f_<addr>_s (mode "S", every access an ordinary one, out of line), which gets
the locals still needed (live_in) and the statement to go on with, and stays there until it returns. It is a cold function: small
code in another part of the program, so that what runs is close together.
What differs from the emitted code after a function: dead registers and the dropped save slots. tools/narrowcheck/run.py --abi
compares everything else.

usage: narrow_abi.py -o DIR out/gen_*.c      (all files at once: the convention is a property of the whole program)"""
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import abicheck as A  # noqa: E402
import hle_patch  # noqa: E402
import narrow as N  # noqa: E402
from localize import P, strip_comments  # noqa: E402

KEPT_R = set(range(16, 24)) | {28, 29, 30}
CALLER_R = set(range(1, 32)) - KEPT_R
ARG_R, ARG_F = set(range(4, 12)), set(range(12, 20))
PLAIN = re.compile(r"^(ee_break|ee_unimpl)$")
UNAL = re.compile(r"^ee_(ldl|ldr|lwl|lwr|sdl|sdr|swl|swr)\(c, (\d+), (.*)\)$", re.S)
ADDR = re.compile(r"^\(uint32_t\)(?:\(c->r\[(\d+)\] \+ (-?\d+)\)|c->r\[(\d+)\])$")
PAIR = {("ldl", "ldr"): ("ldu", 7), ("lwl", "lwr"): ("lwu", 3), ("sdl", "sdr"): ("sdu", 7), ("swl", "swr"): ("swu", 3)}
FCSET = re.compile(r"^c->fcr31 = \((.*)\) \? \(c->fcr31 \| FPU_C\) : \(c->fcr31 & ~FPU_C\)$", re.S)
SPSTEP = re.compile(r"^c->r\[29\] = \(uint64_t\)\(int64_t\)\(int32_t\)\(\(uint32_t\)c->r\[29\] \+ (-?\d+)\)$")
SPACC = re.compile(r"c->r\[29\](?: \+ (-?\d+))?")
SIZE = {"8": 1, "16": 2, "32": 4, "64": 8, "128": 16}
FW = re.compile(r"^c->fpr\[(\d+)\]\.([uf]) = (.*)$", re.S)
FU = r"c->fpr\[(\d+)\]\.u"
FREAD = re.compile(r"^ee_rd32\(c, (.*)\)$", re.S)
FSTORE = re.compile(r"^ee_wr32(s?)\(c, (.*), " + FU + r"\)$", re.S)
FANY = re.compile(r"c->fpr\[(\d+)\]\.([uf])")
ACC = re.compile(r"\bee_(?:(rd|wr)(8|16|32|64)(s?)\(c, |(lq|sq|sqs|lqc2|sqc2)\(c, (\d+), )(\(uint32_t\)(?:\(c->r\[(\d+)\] \+ (-?\d+)\)|c->r\[(\d+)\]))(?=[,)])")
STEP = re.compile(r"^c->r\[(\d+)\] = \(uint64_t\)\(int64_t\)\(int32_t\)\(\(uint32_t\)c->r\[(\d+)\] \+ (-?\d+)\)$")
MOVE = re.compile(r"^c->r\[(\d+)\] = c->r\[(\d+)\](?: \+ 0| \| 0)?$")
LUI = re.compile(r"^c->r\[(\d+)\] = \(uint64_t\)\(int64_t\)\(int32_t\)\((0x[0-9a-f]+)u\)$")
LI = re.compile(r"^c->r\[(\d+)\] = \(uint64_t\)\(int64_t\)\(int32_t\)\(\(uint32_t\)0 \+ (-?\d+)\)$")
ORI = re.compile(r"^c->r\[(\d+)\] = c->r\[(\d+)\] \| (0x[0-9a-f]+)u$")
HARD = re.compile(r"\b(EE_POLL|ee_syscall|ee_break|ee_unimpl|ee_cop0_op|ee_mtc0|ee_mfc0|ee_cpcond0|ee_call|f_[0-9a-f]{8}|vu0_vcallms|vu0_vcallmsr)\(|\bee_[ls][dw][lr]\(")
PTRS = not os.environ.get("NARROW_NOPTR")      # (NARROW_NOPTR=1: every access checked by itself, as before)
MASK = 0xffffffff
NOP = (frozenset(), frozenset(), frozenset())


def addr_of(t):
    m = ADDR.match(t)
    if not m:
        return None
    return (int(m.group(1)), int(m.group(2))) if m.group(1) else (int(m.group(3)), 0)


def pair_up(sts):
    """unaligned pairs of adjacent statements -> ("unal", op, register, address of the low half)"""
    out, i = [], 0
    while i < len(sts):
        st = sts[i]
        if st[0] == "block":
            st = ("block", pair_up(st[1]))
        elif st[0] == "if":
            b = st[2]
            st = ("if", st[1], ("block", pair_up(b[1])) if b and b[0] == "block" else b)
        elif st[0] == "expr" and i + 1 < len(sts) and sts[i + 1][0] == "expr":
            a, b = UNAL.match(st[1]), UNAL.match(sts[i + 1][1])
            if a and b and a.group(2) == b.group(2):
                x, y, swap = a, b, False
                if (a.group(1), b.group(1)) not in PAIR and (b.group(1), a.group(1)) in PAIR:
                    x, y, swap = b, a, True
                op = PAIR.get((x.group(1), y.group(1)))
                hi, lo = addr_of(x.group(3)), addr_of(y.group(3))
                n = int(a.group(2))
                if op and hi and lo and hi[0] == lo[0] and hi[1] == lo[1] + op[1] and not (op[0] in ("ldu", "lwu") and lo[0] == n):
                    out.append(("unal", op[0], n, y.group(3)))
                    i += 2
                    continue
        out.append(st)
        i += 1
    return out


def walk(sts):
    for st in sts:
        if st is None:
            continue
        yield st
        if st[0] == "block":
            yield from walk(st[1])
        elif st[0] == "if":
            yield from walk([st[2]])


def tidy(body):
    """without statements that are never reached and labels nothing jumps to (a call's return address): longer straight runs"""
    while True:
        refs = {}
        for st in walk(body):
            for l in [st[1]] if st[0] == "goto" else [l for _, l in st[2]] if st[0] == "switch" else []:
                refs[l] = refs.get(l, 0) + 1
        out, dead = [], False
        for i, st in enumerate(body):
            if st[0] == "label":
                if not refs.get(st[1]) and not dead:
                    continue
                if not refs.get(st[1]):
                    continue
                dead = False
            if dead:
                continue
            if st[0] == "goto" and i + 1 < len(body) and body[i + 1] == ("label", st[1]):
                if refs[st[1]] == 1:
                    refs[st[1]] = 0
                continue
            out.append(st)
            dead = st[0] in ("goto", "ret")
        if len(out) == len(body):
            return out
        body = out


def derived(t):
    """(register, "step", from, constant) or (register, "const", value) or (register, "or", from, constant) for a write that keeps or makes an address"""
    m = STEP.match(t)
    if m:
        return int(m.group(1)), "step", int(m.group(2)), int(m.group(3))
    m = MOVE.match(t)
    if m:
        return int(m.group(1)), "step", int(m.group(2)), 0
    m = LUI.match(t) or LI.match(t)
    if m:
        return int(m.group(1)), "const", int(m.group(2), 0) & MASK
    m = ORI.match(t)
    if m:
        return int(m.group(1)), "or", int(m.group(2)), int(m.group(3), 16)
    return None


def newconst(d, C):
    """the constant a derived() write gives, C: register -> constant"""
    if d[1] == "const":
        return d[2]
    v = 0 if d[2] == 0 else C.get(d[2])
    return None if v is None else (v + d[3]) & MASK if d[1] == "step" else v | d[3]


def host(a):
    """C text of the host address of a constant PS2 address, None: hardware"""
    if a < 0x02000000:
        return f"rb_ + 0x{a:x}u"
    if a >> 28 in (2, 3) and a & 0x0fffffff < 0x02000000:
        return f"rb_ + 0x{a & 0x0fffffff:x}u"
    if 0x70000000 <= a < 0x70004000:
        return f"c->spr + 0x{a & 0x3fff:x}u"
    return None


class Info:
    """what the look-ahead needs to know of one top-level statement"""
    def __init__(self, st):
        self.label = st[0] == "label"
        self.acc, self.ws, self.wr, self.exits, self.hard = [], set(), [], False, False
        self.go(st, False)

    def text(self, t, nested):
        for m in ACC.finditer(t):
            b, k = int(m.group(7) or m.group(9)), int(m.group(8) or 0)
            n = int(m.group(2)) // 8 if m.group(2) else 16
            self.acc.append((b, k, n, (m.group(1) or "") == "wr" or (m.group(4) or "").startswith("s"), nested, b in self.ws))
        if HARD.search(t):
            self.hard = True

    def go(self, x, nested):
        k = x[0]
        if k == "block":
            for y in x[1]:
                self.go(y, nested)
        elif k == "if":
            self.text(x[1], nested)
            if x[2]:
                self.go(x[2], True)
        elif k in ("goto", "ret"):
            self.exits = True
        elif k == "switch":
            self.exits = True
        elif k == "unal":
            b, o = addr_of(x[3])
            store = x[1][0] == "s"
            self.acc.append((b, o, 8 if x[1][1] == "d" else 4, store, nested, b in self.ws))
            if not store:
                self.ws.add(x[2]); self.wr.append((x[2], None, nested))
        elif k == "expr":
            self.text(x[1], nested)
            _, w, call = A.effects(x[1])
            d = derived(x[1])
            for r in w:
                if r < 32:
                    self.ws.add(r); self.wr.append((r, d if d and d[0] == r else None, nested))
            if call:
                self.ws |= CALLER_R


class Fn:
    def __init__(self, prog, used, fused, drop, S, PS=None, B=(), info=None, mode="F"):
        self.prog, self.used, self.fused, self.drop, self.S = prog, used, fused, drop, S
        self.edges = {}
        self.balanced = True
        self.mode, self.B, self.info = mode, frozenset(B), info         # mode F: through host pointers; S: the slow copy; "": neither
        self.PS, self.pedges = PS or {}, {}
        self.P = (frozenset({28, 29}) & self.B, frozenset({29}), frozenset())
        self.cov, self.covk = {}, set()
        self.sites = []

    # ---- memory through host pointers
    def hp(self, b, k):
        """the host address of rb + k as text, None if it is not known to have one here"""
        V, _T, C = self.P
        v = 0 if b == 0 else dict(C).get(b)
        if v is not None:
            return host((v + k) & MASK)
        return (f"p{b} + {k}" if k > 0 else f"p{b} - {-k}" if k else f"p{b}") if b in V else None

    def acc(self, t):
        """the accesses in t (as emitted) in this mode's form"""
        if not self.mode:
            return t

        def one(m):
            b, k = int(m.group(7) or m.group(9)), int(m.group(8) or 0)
            if self.mode == "F":
                p = self.hp(b, k)
                if p is None:
                    self.hard()
                    return m.group(0)
                if m.group(1):
                    return f"EE_{'L' if m.group(1) == 'rd' else 'S'}{m.group(2)}({p}"
                return f"ee_{'sq' if m.group(4) == 'sqs' else m.group(4)}_p(c, {m.group(5)}, {p}"
            if m.group(1):
                return f"ee_{m.group(1)}{m.group(2)}_o(c, {m.group(6)}"
            return f"ee_{'sq' if m.group(4) == 'sqs' else m.group(4)}_o(c, {m.group(5)}, {m.group(6)}"
        return ACC.sub(one, t)

    def hard(self):
        """something that may start a DMA transfer or run an interrupt handler: the pages checked have to be checked again"""
        self.cov, self.covk = {}, set()

    def pg1(self, b, k, n, unaligned=False):
        """the page check of one store of n bytes at rb + k"""
        if self.mode != "F" or self.hp(b, k) is None:
            return ""
        _V, T, C = self.P
        v = 0 if b == 0 else dict(C).get(b)
        if v is not None:
            a = (v + k) & MASK
            if a >> 28 == 7 or a >> 12 in self.covk:
                return ""
            self.covk.add(a >> 12)
            return f"EE_PGC(0x{a:x}u);"
        if b in T:
            return f"EE_PGS(r{b} + {k});"
        if b in self.cov and self.cov[b][0] <= k and k + n <= self.cov[b][1]:
            return ""
        self.cov[b] = (k, k + n)
        return f"EE_PGC2(r{b} + {k}, {n}u);" if unaligned else f"EE_PGC(r{b} + {k});"

    def pgpre(self, t):
        return N.join(*[self.pg1(int(m.group(7) or m.group(9)), int(m.group(8) or 0), int(m.group(2)) // 8 if m.group(2) else 16)
                        for m in ACC.finditer(t) if m.group(1) == "wr" or (m.group(4) or "").startswith("s")])

    def facts(self, ws, d=None):
        """registers ws were written (d: derived() of the statement): V, T, C, cov after it, and the code for a new pointer"""
        V, T, C = self.P
        cd, code = dict(C), ""
        nv, nt, nc = V - ws, T - ws, {x: v for x, v in cd.items() if x not in ws}
        for r in ws:
            if r in self.cov and not (d and d[0] == r and d[1] == "step"):
                del self.cov[r]
        if d and d[0]:
            r = d[0]
            v = newconst(d, cd)
            if d[1] == "step":
                cv = self.cov.get(d[2])
                self.cov.pop(r, None)
                if cv:
                    self.cov[r] = (cv[0] - d[3], cv[1] - d[3])
            if v is not None:
                nc[r] = v
                self.cov.pop(r, None)
            elif d[1] == "step":
                if d[2] in V and r in self.B:
                    nv |= {r}
                    if r != d[2] or d[3]:
                        code = f"p{r} = p{d[2]}" + (f" + {d[3]};" if d[3] > 0 else f" - {-d[3]};" if d[3] else ";")
                if d[2] in T:
                    nt |= {r}
        self.P = (nv, nt, frozenset(nc.items()))
        return code

    def prepare(self, body, i):
        """in front of statement i: its base registers (and those of the statements that follow it for sure) to host pointers, and
        the page check of a run of stores"""
        inf = self.info[i]
        if inf.label or not inf.acc:
            return ""
        V, T, C = self.P
        cd, code = dict(C), []
        need = {a[0] for a in inf.acc if a[0] and not a[5] and a[0] not in cd and a[0] not in V}
        if need:
            wr, j = set(inf.ws), i + 1
            while not (inf.exits or inf.hard) and j < min(len(body), i + 40) and not self.info[j].label:
                y = self.info[j]
                need |= {a[0] for a in y.acc if a[0] and not a[4] and not a[5] and a[0] not in wr and a[0] not in cd and a[0] not in V}
                wr |= y.ws
                if y.exits or y.hard:
                    break
                j += 1
            ns = sorted(need)
            code.append(f"if (__builtin_expect(({' | '.join(f'r{b}' for b in ns)}) < EE_TOP, 1)) {{ " + " ".join(f"p{b} = rb_ + r{b};" for b in ns)
                        + " } else if (!(" + " && ".join(f"(p{b} = ee_xl(c, r{b}))" for b in ns) + f")) {{ @{i}@ }}")
            self.sites.append(i)
            self.P = V, T, C = V | need, T, C
        for b, k, n, store, nested, fresh in inf.acc:
            if not store or nested or fresh or b in T or b in cd or b == 0:
                continue
            if b in self.cov and self.cov[b][0] <= k and k + n <= self.cov[b][1]:
                continue
            lo, hi = self.span(body, i, b, k, n, cd)
            if hi - lo > n:
                self.cov[b] = (lo, hi)
                code.append(f"EE_PGC2(r{b} + {lo}, {hi - lo}u);")
        return " ".join(code)

    def span(self, body, i, b, k, n, cd):
        """[lo, hi) of the stores through rb from statement i on that surely follow, up to anything that may put a page back"""
        lo, hi, dl, cd = k, k + n, 0, dict(cd)
        for j in range(i, min(len(body), i + 60)):
            y = self.info[j]
            if y.label:
                break
            if any(a[5] or a[0] in cd and host((cd[a[0]] + a[1]) & MASK) is None for a in y.acc):      # (perhaps hardware)
                break
            for b2, k2, n2, store, nested, _f in y.acc:
                if b2 == b and store and not nested:
                    l2, h2 = min(lo, k2 + dl), max(hi, k2 + n2 + dl)
                    if h2 - l2 <= 1024:
                        lo, hi = l2, h2
            if y.exits or y.hard:
                break
            stop = False
            for r, d, nested in y.wr:
                v = newconst(d, cd) if d else None
                if r == b:
                    if nested or not d or d[1] != "step" or d[2] != b:
                        stop = True
                    else:
                        dl += d[3]
                cd.pop(r, None)
                if v is not None and not nested:
                    cd[r] = v
            if stop:
                break
        return lo, hi

    @staticmethod
    def pmeet(a, b):
        return b if a is None else a if b is None else tuple(x & y for x, y in zip(a, b))

    # ---- values
    def val(self, n, X):
        if n == 0:
            return "((uint64_t)0)"
        return f"((uint64_t)(int64_t)(int32_t)r{n})" if n in X else f"(((uint64_t)h{n} << 32) | r{n})"

    def rd(self, t, X):
        t = self.acc(t).replace("(c->fcr31 & FPU_C)", "fcc")
        if "fcr31" in t:
            raise N.Skip("fcr31")
        t = A.REG.sub(lambda m: self.val(int(m.group(1)), X), t)
        return FANY.sub(lambda m: f"f{m.group(1)}" if m.group(2) == "f" else f"ee_f2u(f{m.group(1)})", t)

    def store(self, regs, st):
        """c->r[n] = the local, for regs not in sync"""
        X, M, W, F = st
        todo = sorted(n for n in regs & self.used if n not in M)
        return " ".join(f"c->r[{n}] = {self.val(n, X)};" for n in todo), (X, M | set(todo), W | set(todo), F)

    def load(self, regs, st):
        X, M, W, F = st
        regs = regs & self.used
        return (" ".join(f"r{n} = (uint32_t)c->r[{n}]; h{n} = (uint32_t)(c->r[{n}] >> 32);" for n in sorted(regs)), (X - regs, M | regs, W, F))

    def fstore(self, regs, st):
        X, M, W, F = st
        todo = sorted(regs & F)
        return " ".join(f"c->fpr[{n}].f = f{n};" for n in todo), (X, M, W, F - set(todo))

    # ---- joins
    @staticmethod
    def meet(a, b):
        return (a[0] & b[0], a[1] & b[1], a[2] | b[2], a[3] | b[3])

    def widen(self, st, X):
        """before joining a path where the registers of st's X outside X are not canonical: their high words"""
        return " ".join(f"h{n} = (uint32_t)((int32_t)r{n} >> 31);" for n in sorted(st[0] - X))

    def edge(self, lab, st):
        self.edges.setdefault(lab, []).append(tuple(frozenset(x) for x in st))
        self.pedges.setdefault(lab, []).append(self.P)
        return self.widen(st, self.S[lab][0])

    # ---- statements
    def call(self, g, code, st):
        live = self.prog["in"].get(g) if g else None
        if live is None:
            live = A.ARGS | A.RESULTS | {31}
        a, st = self.store({r for r in live if r < 32} | {28, 29}, st)       # ($gp: changed around callbacks)
        b, st = self.fstore({r - A.F0 for r in live if r >= A.F0}, st)
        X, M, W, F = st
        st = (X, M - CALLER_R, W, F | {n for n in self.fused if n < 20})
        d, st = self.load({2, 3}, st)
        X, M, W, F = st
        fl = self.fused & {0, 1}
        e = " ".join(f"f{n} = c->fpr[{n}].f;" for n in sorted(fl))
        return N.join(a, b, code + ";", d, e), (X, M, W, F - fl)

    def write(self, d, r, canon, st):
        X, M, W, F = st
        if canon:
            return f"r{d} = (uint32_t)({r});", (X | {d}, M - {d}, W, F)
        return f"{{ uint64_t t_ = {r}; r{d} = (uint32_t)t_; h{d} = (uint32_t)(t_ >> 32); }}", (X - {d}, M - {d}, W, F)

    def expr(self, t, st):
        if self.mode != "F":
            return self.expr1(t, st)
        pre = self.pgpre(t)
        code, st = self.expr1(t, st)
        if HARD.search(t):
            self.hard()
        _, ws, call = A.effects(t)
        after = self.facts({r for r in ws if r < 32} | (CALLER_R if call else set()), derived(t))
        return N.join(pre if code else "", code, after), st

    def fload(self, a, X):
        """a float loaded from the address a (as emitted)"""
        b, k = addr_of(a) or (None, 0)
        p = self.hp(b, k) if self.mode == "F" and b is not None else None
        if p is not None:
            return f"EE_LF({p})"
        self.hard()
        return f"ee_u2f(ee_rd32_o(c, {self.rd(a, X)}))" if self.mode == "S" else f"ee_rdf(c, {self.rd(a, X)})"

    def expr1(self, t, st):
        X, M, W, F = st
        if t == "EE_POLL(c)":
            return "EE_POLL(c);", st
        sv, ld = A.save_of(t), A.load_of(t)
        if any(x and x[0] in self.drop and x[1] == self.drop[x[0]][0] for x in (sv, ld)):
            return "", st
        m = FCSET.match(t)
        if m:
            return f"fcc = ({self.rd(m.group(1), X)});", st
        m = UNAL.match(t)
        if m:
            op, n, a = m.group(1), int(m.group(2)), self.rd(m.group(3), X)
            if op[0] == "s":
                return f"ee_{op}_v(c, {self.val(n, X)}, {a});", st
            if n == 0:
                raise N.Skip("load to r0")
            return self.write(n, f"ee_{op}_v(c, {self.val(n, X)}, {a})", op == "lwl", st)
        m = FW.match(t)
        if m:
            d, w, rhs = int(m.group(1)), m.group(2), m.group(3)
            if self.kind(rhs)[0] != "plain" or N.ANYW.search(rhs) or N.FWRITE.search(rhs):
                raise N.Skip("FPU write")
            if w == "f":
                r = self.rd(rhs, X)
            else:
                a, b = FREAD.match(rhs), re.match("^" + FU + r"(?: (\^ 0x80000000u|& 0x7fffffffu))?$", rhs)
                if a and N.match_paren(rhs, rhs.index("(")) == len(rhs) - 1:
                    r = self.fload(a.group(1), X)
                elif b:
                    r = {None: "f%s", "^ 0x80000000u": "-f%s", "& 0x7fffffffu": "__builtin_fabsf(f%s)"}[b.group(2)] % b.group(1)
                else:
                    r = f"ee_u2f({self.rd(rhs, X)})"
            return f"f{d} = {r};", (X, M, W, F | {d})
        if N.FWRITE.search(t):
            raise N.Skip("FPU write in a statement")
        m = N.WSTART.match(t)
        nw = len(N.ANYW.findall(t))
        if m:
            if nw != 1:
                raise N.Skip("several writes")
            d, rhs = int(m.group(1)), m.group(2)
            if d == 0 or self.kind(rhs)[0] != "plain":
                raise N.Skip("write")
            canon = N.canonical(rhs, X)
            mv = N.MOVE.match(rhs)
            if mv and not canon:
                s = int(mv.group(1))
                return f"r{d} = r{s}; h{d} = h{s};", (X - {d}, M - {d}, W, F)
            return self.write(d, self.rd(rhs, X), canon, st)
        if nw:
            raise N.Skip("write inside a statement")
        kind, x = self.kind(t)
        if kind == "call":
            return self.call(x, self.rd(t, X), st)
        if kind == "targ":
            a, st2 = self.store(x, st)
            r = self.rd(t, X)
            b, st3 = self.load(x, st2)
            return N.join(a, r + ";", b), (st3[0], st3[1], st3[2] | (x & self.used), st3[3])
        m = FSTORE.match(t)
        if m:
            b, k = addr_of(m.group(2)) or (None, 0)
            p = self.hp(b, k) if self.mode == "F" and b is not None else None
            if p is not None:
                return f"EE_SF({p}, f{m.group(3)});", st
            self.hard()
            if self.mode == "S":
                return f"ee_wr32_o(c, {self.rd(m.group(2), X)}, ee_f2u(f{m.group(3)}));", st
            return f"ee_wrf{m.group(1)}(c, {self.rd(m.group(2), X)}, f{m.group(3)});", st
        return self.rd(t, X) + ";", st

    def kind(self, t):
        ks = []
        for m in N.CALL.finditer(t):
            n = m.group(1)
            if A.FCALL.match(n):
                if m.start() != 0 or not t.endswith(")"):
                    raise N.Skip("call inside an expression")
                ks.append(("call", None if n == "ee_call" else n))
            elif N.TARGETED.match(n):
                if m.start() != 0 or not t.endswith(")"):
                    raise N.Skip("helper inside an expression")
                regs = set()
                for a in t[t.index("(") + 1:-1].split(",")[1:]:
                    a = a.strip()
                    if not a.isdigit():
                        break
                    if 0 < int(a) < 32:
                        regs.add(int(a))
                ks.append(("targ", regs))
            elif not (N.SAFE.match(n) or PLAIN.match(n)):
                raise N.Skip("unknown call " + n)
        if len(ks) > 1:
            raise N.Skip("two calls in a statement")
        return ks[0] if ks else ("plain", None)

    def ret(self, st):
        W, M = st[2], st[1]
        a, st = self.store({2, 3} | {n for n in W if n in KEPT_R and n not in M} | (set() if self.balanced else {29}), st)
        b, st = self.fstore({0, 1}, st)
        return N.join(a, b, "return;")

    def stmt(self, x, s):
        k = x[0]
        if k == "label":
            pre = self.edge(x[1], s) if s is not None else ""
            self.P = self.PS.get(x[1])
            if self.P is None:                      # first round: from the edges seen so far (the later ones can only take away)
                for e in self.pedges.get(x[1], []):
                    self.P = self.pmeet(self.P, e)
                self.P = self.P or NOP
            self.hard()
            return N.join(pre, x[1] + ":;"), self.S[x[1]]
        if s is None:
            self.P = NOP
            s = (frozenset(), frozenset(self.used), frozenset(), frozenset())       # unreachable until a label
        if k == "block":
            out = []
            for y in x[1]:
                c, s = self.stmt(y, s)
                out.append(c)
            return "{ " + N.join(*out) + " }", s
        if k == "goto":
            return N.join(self.edge(x[1], s), f"goto {x[1]};"), None
        if k == "ret":
            return self.ret(s), None
        if k == "switch":
            cases = " ".join(f"case {v}: {{ {N.join(self.edge(l, s), f'goto {l};')} }}" for v, l in x[2])
            return f"switch ({self.rd(x[1], s[0])}) {{ {cases} }}", s
        if k == "if":
            if self.kind(x[1])[0] != "plain":
                raise N.Skip("call in a condition")
            cond = self.rd(x[1], s[0])
            P0, cov0, covk0 = self.P, dict(self.cov), set(self.covk)
            body, sb = self.stmt(x[2], s) if x[2] else ("", s)
            if sb is None:
                self.P, self.cov, self.covk = P0, cov0, covk0
                return f"if ({cond}) {{ {body} }}", s
            self.P = self.pmeet(P0, self.P)
            self.cov, self.covk = {b: v for b, v in cov0.items() if self.cov.get(b) == v}, covk0 & self.covk
            j = self.meet(s, sb)
            els = self.widen(s, j[0])
            return f"if ({cond}) {{ {N.join(body, self.widen(sb, j[0]))} }}" + (f" else {{ {els} }}" if els else ""), j
        if k == "unal":
            _, op, n, a = x
            b, k = addr_of(a)
            p, pre, o = self.hp(b, k) if self.mode == "F" else None, "", "_o" if self.mode == "S" else ""
            if p is not None:
                z = 64 if op[1] == "d" else 32
                if op[0] == "s":
                    v = self.val(n, s[0]) if z == 64 else "0" if n == 0 else f"r{n}"
                    return N.join(self.pg1(b, k, z // 8, True), f"EE_SU{z}({p}, {v});"), s
                if n == 0:
                    raise N.Skip("load to r0")
                self.facts({n})
                return self.write(n, f"EE_LU{z}({p})", op == "lwu", s)
            self.hard()
            if op[0] == "l":
                self.facts({n})
            a = self.rd(a, s[0])
            if op == "sdu":
                return f"ee_sdu{o}(c, {a}, {self.val(n, s[0])});", s
            if op == "swu":
                return f"ee_swu{o}(c, {a}, {'0' if n == 0 else f'r{n}'});", s
            if n == 0:
                raise N.Skip("load to r0")
            return self.write(n, f"ee_{op}{o}(c, {a})", op == "lwu", s)
        if k == "expr":
            return self.expr(x[1], s)
        raise N.Skip("statement " + k)

    def run(self, body):
        """[code of each top-level statement], state at the end"""
        out, s = [], (frozenset(), frozenset(self.used), frozenset(), frozenset())
        for i, st in enumerate(body):
            pre = self.prepare(body, i) if self.mode == "F" and s is not None else ""
            c, s = self.stmt(st, s)
            out.append(N.join(pre, c))
        return out, s


TOK = re.compile(r"\b([rhf]\d+|fcc)\b( =(?!=))?|\{|\}|;|\bgoto (L_[0-9a-f]{8});")
LOW = [(re.compile(r"\(uint32_t\)\(\(\(uint64_t\)h(\d+) << 32\) \| r\1\)"), r"(uint32_t)(r\1)"),
       (re.compile(r"\(uint32_t\)\(\(\(\(uint64_t\)h(\d+) << 32\) \| r\1\) \+ "), r"(uint32_t)(r\1 + "),
       (re.compile(r"\(u?int(8|16)_t\)\(\(\(uint64_t\)h(\d+) << 32\) \| r\2\)"), r"(uint\1_t)(r\2)")]


def use_def(t):
    """(locals read before this text sets them, locals it surely sets, [(label, locals surely set before that goto)])"""
    for p, r in LOW:
        t = p.sub(r, t)
    use, done, pend, cond, exits = set(), set(), None, [], []
    for m in TOK.finditer(t):
        x = m.group(0)
        if x == "{":
            b = t[:m.start()].rstrip()
            cond.append(b.endswith((")", "else")))
        elif x == "}":
            cond.pop()
        elif x == ";":
            if pend and not any(cond):
                done.add(pend)
            pend = None
        elif m.group(3):
            exits.append((m.group(3), set(done)))
        elif m.group(2):
            pend = m.group(1)
        elif m.group(1) not in done:
            use.add(m.group(1))
    return use, done, exits


def live_in(body, code, on):
    """statement -> the locals the slow copy needs when it is entered there"""
    ud = {i: use_def(code[i]) for i in on}
    at = {st[1]: i for i, st in enumerate(body) if st[0] == "label"}
    live = {i: set() for i in on}
    ch = True
    while ch:
        ch = False
        for i in sorted(on, reverse=True):
            use, done, exits = ud[i]
            n = set(use)
            if body[i][0] not in ("goto", "ret") and i + 1 in live:
                n |= live[i + 1] - done
            for l, d in exits:              # (to behind the label: what is in front of it there is for falling into it)
                n |= live.get(at[l] + 1, set()) - d
            if n != live[i]:
                live[i] = n; ch = True
    return live


def reached(body, sites):
    """the top-level statements that may run after those in sites (each included)"""
    at = {st[1]: i for i, st in enumerate(body) if st[0] == "label"}
    seen, work = set(), list(sites)
    while work:
        i = work.pop()
        while i < len(body) and i not in seen:
            seen.add(i)
            for st in walk([body[i]]):
                work += [at[l] for l in ([st[1]] if st[0] == "goto" else [l for _, l in st[2]] if st[0] == "switch" else [])]
            if body[i][0] in ("goto", "ret"):
                break
            i += 1
    return seen


def droppable(ck, body):
    """({register: slot} of the prologue saves that can go, frame size): one slot each, nothing else touches it"""
    steps = [int(m.group(1)) for st in walk(body) if st[0] == "expr" for m in [SPSTEP.match(st[1])] if m]
    nsp = sum(1 for st in walk(body) if st[0] == "expr" and st[1].startswith("c->r[29] = "))
    neg = [k for k in steps if k < 0]
    if nsp != len(steps) or len(neg) != 1:
        return {}, 0
    cand = {r: next(iter(k)) for r, k in ck.saves.items() if len(k) == 1 and r not in ck.reread and (r >= A.F0 or r == 31 or r in KEPT_R - {28, 29})}
    named, acc, size = set(), [], {}
    for st in walk(body):
        if st[0] == "unal":
            m = SPACC.search(st[3])
            if m:
                acc.append((int(m.group(1) or 0), 8, None))
        if st[0] == "if" or st[0] == "switch":
            ts = [st[1]]
        elif st[0] == "expr":
            ts = [st[1]]
        else:
            continue
        for t in ts:
            for m in N.CALL.finditer(t):
                if N.TARGETED.match(m.group(1)) and not UNAL.match(t):
                    named |= {int(a) for a in re.match(r"[^)]*", t[m.end(1) + 1:]).group(0).replace(" ", "").split(",")[1:] if a.isdigit()}
            x = A.save_of(t) or A.load_of(t)
            if x and x[0] in cand and x[1] == cand[x[0]]:
                z = 4 if x[0] >= A.F0 else 16 if t.startswith(("ee_lq(", "ee_sq")) else 8
                size[x[0]] = max(z, size.get(x[0], 0))
                acc.append((x[1], z, x[0]))
                continue
            if SPSTEP.match(t):
                continue
            for m in SPACC.finditer(t):
                h = re.search(r"ee_(?:rd|wr)(8|16|32|64|128)s?\(c, \(uint32_t\)\(?$", t[:m.start()])
                acc.append((int(m.group(1) or 0), SIZE[h.group(1)] if h else 16, None))
    out = {}
    for r, k in cand.items():
        z = size.get(r, 8)
        if r in named or any(o != r and a < k + z and k < a + (n if o is None else n) for a, n, o in acc):
            continue
        out[r] = (k, z)
    return out, -neg[0]


def convert(prog, fname, lines):
    """one function's lines -> (new lines, dropped slots) or None"""
    text = strip_comments("\n".join(lines[2:-1]))
    if "ee_trace(" in text or re.search(r"\b[rhf]\d+\b", text) or "&c->r[" in text or "&c->fpr[" in text or "t_" in text or "ee_fop(" in text:
        return None
    if re.search(r"\b(ee_syscall|ee_cop0_op|ee_mtc0|ee_ctc1|ee_cfc1)\(", text):
        return None
    try:
        ck = A.Checker(text)
        if ck.run():
            return None
        body = pair_up(P(text).stmts(None))
        used = {int(n) for n in A.REG.findall(text)} - {0}
        for st in walk(body):
            if st[0] == "expr":
                m = re.match(r"^\w+\(c((?:, \d+)+)", st[1])
                if m:
                    used |= {int(a) for a in m.group(1).split(",")[1:] if 0 < int(a) < 32}
            elif st[0] == "unal" and st[2]:
                used.add(st[2])
        fused = {int(n) for n in A.FREG.findall(text)}
        drop, frame = droppable(ck, body)
        steps = [int(m.group(1)) for st in walk(body) if st[0] == "expr" for m in [SPSTEP.match(st[1])] if m]
        balanced = (not steps or sum(k < 0 for k in steps) == 1 and {abs(k) for k in steps} == {-min(steps)}
                    ) and len(steps) == sum(st[0] == "expr" and st[1].startswith("c->r[29] = ") for st in walk(body))   # else $sp is written back at a return
        if os.environ.get("NARROW_NODROP"):        # (for tools/narrowcheck: tells a wrong rewrite from a stray read of a dropped slot)
            drop = {}
        if not os.environ.get("NARROW_LABELS"):    # (tools/narrowcheck's label traces: keep them all)
            body = tidy(body)
        if not body or body[-1][0] not in ("ret", "goto"):
            body.append(("ret", 0))
        labels = {st[1] for st in walk(body) if st[0] == "label"}
        top = (frozenset(used), frozenset(used), frozenset(), frozenset())
        S = {l: top for l in labels}
        mode, info, B, PS = "F" if PTRS else "", [Info(st) for st in body] if PTRS else None, set(), {}
        if PTRS:
            B = {a[0] for y in info for a in y.acc} - {0}
            steps_ = [(d[0], d[2]) for y in info for _r, d, _n in y.wr if d and d[1] == "step"]
            while True:
                more = {b for a, b in steps_ if a in B and b} - B
                if not more:
                    break
                B |= more
        for _ in range(300):
            f = Fn(prog, used, fused, drop, S, PS, B, info, mode)
            f.run(body)
            newp = {l: None for l in labels}
            for l in labels:
                for e in f.pedges.get(l, []):
                    newp[l] = Fn.pmeet(newp[l], e)
                if PS.get(l) is not None:
                    newp[l] = Fn.pmeet(newp[l], PS[l])
            new = {}
            for l in labels:
                es = f.edges.get(l)
                v = S[l]
                for e in es or [(frozenset(), frozenset(used), frozenset(), frozenset())]:
                    v = Fn.meet(v, e)
                new[l] = v
            if new == S and newp == PS:
                break
            S, PS = new, newp
        else:
            return None
        f = Fn(prog, used, fused, drop, S, PS, B, info, mode)
        f.balanced = balanced
        res, _ = f.run(body)
        res, slow = [x for x in res if x], []
        if f.sites:                         # the slow copy, from the statements it is entered at
            g = Fn(prog, used, fused, drop, S, PS, B, info, "S")
            g.balanced = balanced
            code, _ = g.run(body)
            on = reached(body, f.sites)
            live = live_in(body, code, on)
            slot = sorted(set().union(*[live[i] for i in f.sites]), key=lambda x: (x[0] == "f", int(x[1:]) if x != "fcc" else 99, x))
            word = {x: f"ee_f2u({x})" if x[0] == "f" and x != "fcc" else x for x in slot}

            put = " ".join(f"b_[{k}] = {word[x]};" for k, x in enumerate(slot))

            def leave(m):               # one way out for all sites (u_ is never set: what a site does not need does not stay alive for it)
                i = int(m.group(1))
                if len(f.sites) == 1:
                    return f"{put} {fname}_s(c, b_, {i}); return;"
                return " ".join(f"{x} = {'v_' if x[0] == 'f' and x != 'fcc' else 'u_'};" for x in slot if x not in live[i]) + f" at_ = {i}; goto out_;"
            res = [re.sub(r"@(\d+)@", leave, x) for x in res]
            if len(f.sites) > 1:
                res.append(f"out_: __attribute__((cold)); {put} {fname}_s(c, b_, at_); return;")
            names = sorted({m.group(1) for i in on for m in TOK.finditer(code[i]) if m.group(1)} | set(slot))
            slow = [f"/* the rest of {fname} with ordinary accesses (tools/narrow_abi.py) */",
                    f"__attribute__((cold, noinline)) void {fname}_s(R5900 *c, const uint32_t *b_, int at_) {{"]
            ints, fls = [x for x in names if x[0] in "rh"], [x for x in names if x[0] == "f" and x != "fcc"]
            if ints:
                slow.append("  uint32_t " + ", ".join(f"{x} = b_[{slot.index(x)}]" if x in slot else f"{x} = 0" for x in ints) + ";")
            if fls:
                slow.append("  float " + ", ".join(f"{x} = ee_u2f(b_[{slot.index(x)}])" if x in slot else f"{x} = 0" for x in fls) + ";")
            if "fcc" in names:
                slow.append("  int fcc = " + (f"(int)b_[{slot.index('fcc')}]" if "fcc" in slot else "0") + ";")
            slow.append("  switch (at_) { " + " ".join(f"case {i}: goto G_{i};" for i in f.sites) + " }")
            slow += ["  " + N.join(f"G_{i}:;" if i in f.sites else "", code[i]) for i in sorted(on) if code[i] or i in f.sites]
            slow.append("}")
            res.insert(0, f"uint32_t b_[{max(len(slot), 1)}], u_; int at_; float v_; void {fname}_s(R5900 *c, const uint32_t *b_, int at_);")
    except (N.Skip, ValueError, AssertionError, IndexError, KeyError):
        return None
    out = lines[:2]
    # registers that may be read before they are written, and the kept ones whose c->r[] entry must come back
    live = prog["in"].get(fname, A.ARGS | {31})                # (also what is only passed on to a callee)
    need = {n for n in ck.entry | live if n < 32} | {n for n in used if n in KEPT_R and n not in drop} | (used & {29, 2, 3}) | ({31} & used - set(drop))
    fneed = {n - A.F0 for n in ck.entry | live if n >= A.F0 and n < 64} | {n for n in fused if n >= 20 and n + A.F0 not in drop} | (fused & {0, 1})
    if used:
        out.append("  uint32_t " + ", ".join(f"r{n} = (uint32_t)c->r[{n}], h{n} = (uint32_t)(c->r[{n}] >> 32)" if n in need else f"r{n} = 0, h{n} = 0" for n in sorted(used)) + ";")
    if fused:
        out.append("  float " + ", ".join(f"f{n} = c->fpr[{n}].f" if n in fneed else f"f{n} = 0" for n in sorted(fused)) + ";")
    if "fcr31" in text:
        out.append("  int fcc = 0;")
    if "rb_" in "".join(res) or any(re.search(r"\bp\d+\b", x) for x in res):
        out.append("  uint8_t *const rb_ = c->ram" + "".join(f", *p{n}" + (f" = rb_ + r{n}" if n in (28, 29) else "") for n in sorted(B)) + ";")
    if True:            # (tools/narrowcheck reads this line)
        rest = sorted((k, r) for r, ks in ck.saves.items() for k in ks if r not in drop)
        out.append("  /* abi-dropped: frame %d; %s; left: %s */" % (frame, " ".join(f"{k}:{z}" for r, (k, z) in sorted(drop.items())), " ".join(f"{k}:{r}" for k, r in rest)))
    out += ["  " + c for c in res]
    out.append("}")
    out += slow
    return out


def convert_file(prog, src):
    lines = hle_patch.unpatch(src).split("\n")
    out, n_abi, n_exact, n_kept, k = [], 0, 0, 0, 0
    while k < len(lines):
        l = lines[k]
        if l.startswith("/* ") and k + 1 < len(lines) and lines[k + 1].startswith("void f_") and not lines[k + 1].rstrip().endswith("}"):
            j = k + 1
            while lines[j] != "}":
                j += 1
            fn = lines[k:j + 1]
            f = lines[k + 1][5:15]
            new = None if f in prog["exact"] else convert(prog, f, fn)
            if new is not None:
                n_abi += 1
            else:
                N.FPR = True
                new = N.narrow(fn)
                if new is None:
                    new = fn; n_kept += 1
                else:
                    n_exact += 1
            out.extend(new)
            k = j + 1
            continue
        out.append(l)
        k += 1
    return "\n".join(out), (n_abi, n_exact, n_kept)


def one(a):
    prog, p, dest = a
    new, n = convert_file(prog, open(p, encoding="utf-8", errors="surrogateescape").read())
    open(os.path.join(dest, os.path.basename(p)), "w", encoding="utf-8", errors="surrogateescape").write(new)
    return n


def main():
    assert sys.argv[1] == "-o"
    dest, paths = sys.argv[2], sys.argv[3:]
    os.makedirs(dest, exist_ok=True)
    prog = A.program(paths, hle_patch.unpatch)
    with open(os.path.join(dest, "abi.json"), "w") as o:          # for tools/narrowcheck/run.py --abi
        json.dump({"exact": sorted(prog["exact"]), "loses": sorted(f for f, k in prog["bad"].items() if "kept" in k), "in": {f: sorted(v) for f, v in prog["in"].items()}}, o)
    from multiprocessing import Pool
    with Pool() as pool:
        tot = [sum(x) for x in zip(*pool.imap_unordered(one, [(prog, p, dest) for p in paths]))]
    print("%d functions under the convention, %d exact (tools/narrow.py), %d as emitted" % tuple(tot))


if __name__ == "__main__":
    main()
