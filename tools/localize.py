"""Keep a function's MIPS registers in C locals (r1..r31) instead of c->r[] (memory).

The generated code otherwise loads and stores the 64-bit register file around every instruction (any store
through a pointer may alias it). Here each function works on locals, and c->r[] is made current only where
other code can see it, using two exact analyses over the function's control-flow graph:
  - "dirty" (forward, may): registers written since c->r[] was last made current. Only these are written back.
  - "live" (backward): registers whose local value may still be read, counting the write-backs above as reads.
    Only these are reloaded after a sync, and only these are loaded at entry.
Invariant: a register that is not dirty has its true value in c->r[]; a dirty one has it in the local.

Sync points:
  - full: calls of game functions (f_..., ee_call), syscalls, break, COP0 ops, ee_unimpl and the poll's slow
    path: write back all dirty registers, then reload the live ones;
  - targeted: helpers that take register numbers (unaligned loads/stores, lq/sq, mult/div, MMI, qmtc2/qmfc2):
    only those registers;
  - return: write back all dirty registers.
Memory accesses (ee_rd*/ee_wr*), FPU and VU0 helpers do not touch c->r[]. Interrupt handlers run on their own
context (kernel.c call_handler). A function with a call this pass does not know is left as it was.

usage: localize.py <gen files...>   (rewrites them in place; also used by emit_c.py)
"""
import re
import sys

REG = re.compile(r"c->r\[(\d+)\]")
WREG = re.compile(r"c->r\[(\d+)\] =(?!=)")
SAFE = re.compile(r"^(ee_(rd|wr)(8|16|32|64|128)|ee_fdiv|ee_cvtw|ee_lqc2|ee_sqc2|ee_cfc1|ee_ctc1|ee_cfc2|ee_ctc2|"
                  r"ee_cpcond0|ee_cpcond2|ee_mfc0|vu0_\w+|EE_PROF|EE_POLL)$")
FULL = re.compile(r"^(f_[0-9a-f]{8}|ee_call|ee_syscall|ee_break|ee_cop0_op|ee_mtc0|ee_unimpl)$")
TARGETED = re.compile(r"^(ee_(ldl|ldr|sdl|sdr|lwl|lwr|swl|swr|lq|sq|qmtc2|qmfc2|mult1?|multu1?|madd1?|maddu1?|"
                      r"div1?|divu1?)|mmi_\w+)$")
CALL = re.compile(r"\b([A-Za-z_]\w*)\(c([,)])")
LABEL = re.compile(r"L_[0-9a-f]{8}:;")
CASE = re.compile(r"case (0x[0-9a-f]+u): goto (L_[0-9a-f]{8});")


def bits(regs):
    m = 0
    for r in regs:
        if r:
            m |= 1 << r
    return m


def regs_of(m):
    return [r for r in range(1, 32) if m >> r & 1]


# ---------- parsing: the C subset emit_c writes ----------
class P:
    def __init__(self, s):
        self.s, self.i = s, 0

    def ws(self):
        while self.i < len(self.s) and self.s[self.i] in " \t\n":
            self.i += 1

    def until_semi(self):
        d, j = 0, self.i
        while True:
            ch = self.s[j]
            if ch == "(":
                d += 1
            elif ch == ")":
                d -= 1
            elif ch == ";" and d == 0:
                t = self.s[self.i:j].strip()
                self.i = j + 1
                return t
            elif ch in "{}" and d == 0:
                raise ValueError("brace in a statement: " + self.s[self.i:j + 1])
            j += 1

    def paren(self):
        self.ws()
        assert self.s[self.i] == "(", self.s[self.i:self.i + 40]
        d, j = 0, self.i
        while True:
            if self.s[j] == "(":
                d += 1
            elif self.s[j] == ")":
                d -= 1
                if d == 0:
                    t = self.s[self.i + 1:j]
                    self.i = j + 1
                    return t
            j += 1

    def word(self, w):
        nx = self.s[self.i + len(w):self.i + len(w) + 1]
        return self.s.startswith(w, self.i) and not (nx.isalnum() or nx == "_")

    def stmts(self, end):
        out = []
        while True:
            self.ws()
            if end is None:
                if self.i >= len(self.s):
                    return out
            elif self.s[self.i] == end:
                self.i += 1
                return out
            st = self.stmt()
            if st is not None:
                out.append(st)

    def stmt(self):
        self.ws()
        s, i = self.s, self.i
        if s[i] == "{":
            self.i += 1
            return ("block", self.stmts("}"))
        if s[i] == ";":
            self.i += 1
            return None
        m = LABEL.match(s, i)
        if m:
            self.i = m.end()
            return ("label", s[i:m.end() - 2])
        if self.word("if"):
            self.i += 2
            cond = self.paren()
            return ("if", cond, self.stmt())
        if self.word("goto"):
            self.i += 4
            return ("goto", self.until_semi())
        if self.word("return"):
            self.i += 6
            assert self.until_semi() == ""
            return ("ret", self.i)
        if self.word("switch"):
            self.i += 6
            e = self.paren()
            self.ws()
            assert s[self.i] == "{"
            self.i += 1
            cases = []
            while True:
                self.ws()
                if s[self.i] == "}":
                    self.i += 1
                    break
                m = CASE.match(s, self.i)
                assert m, s[self.i:self.i + 60]
                cases.append((m.group(1), m.group(2)))
                self.i = m.end()
            return ("switch", e, cases)
        if self.word("do") or self.word("while") or self.word("for") or self.word("else"):
            raise ValueError("unexpected statement: " + s[i:i + 60])
        return ("expr", self.until_semi())


def strip_comments(t):
    return re.sub(r"/\*.*?\*/", "", t, flags=re.S)


# ---------- control-flow graph ----------
class Node:
    __slots__ = ("kind", "succ", "pred", "use", "dfn", "regs", "din", "dout", "lin", "lout")

    def __init__(self, kind):
        self.kind = kind                                  # plain, full, targ, ret, nop
        self.succ, self.pred = [], []
        self.use = self.dfn = self.regs = 0
        self.din = self.dout = self.lin = self.lout = 0


def expr_kind(t):
    for m in CALL.finditer(t):
        n = m.group(1)
        if FULL.match(n) or TARGETED.match(n):
            if m.start() != 0 or not t.endswith(")"):
                raise ValueError("call inside an expression: " + t)
            if FULL.match(n):
                return "full", 0
            args = t[t.index("(") + 1:-1].split(",")[1:]
            regs = []
            for a in args:
                a = a.strip()
                if not a.isdigit():
                    break
                if 0 < int(a) < 32:
                    regs.append(int(a))
            return "targ", bits(regs)
    return "plain", 0


def reads_writes(t):
    w = bits(int(n) for n in WREG.findall(t))
    r = bits(int(n) for n in REG.findall(WREG.sub("", t)))
    return r, w


class Graph:
    def __init__(self):
        self.nodes, self.labels, self.gotos, self.ast = [], {}, [], {}

    def new(self, kind):
        n = Node(kind)
        self.nodes.append(n)
        return n

    def link(self, a, b):
        a.succ.append(b)
        b.pred.append(a)

    def lower(self, st, cur):
        """add st after node cur (None when unreachable); returns the node control leaves st from, or None"""
        k = st[0]
        if k == "block":
            for x in st[1]:
                cur = self.lower(x, cur)
            return cur
        if k == "label":
            n = self.labels.setdefault(st[1], self.new("nop"))
            if cur is not None:
                self.link(cur, n)
            return n
        if k == "goto":
            if cur is not None:
                self.gotos.append((cur, st[1]))
            return None
        if k == "ret":
            n = self.new("ret")
            if cur is not None:
                self.link(cur, n)
            self.ast[id(st)] = n
            return None
        if k in ("if", "switch"):
            c = self.new("plain")
            c.use = reads_writes(st[1])[0]
            if cur is not None:
                self.link(cur, c)
            if k == "switch":
                for _, lab in st[2]:
                    self.gotos.append((c, lab))
                return c
            end = self.lower(st[2], c)
            j = self.new("nop")
            self.link(c, j)
            if end is not None:
                self.link(end, j)
            return j
        t = st[1]
        if t == "EE_POLL(c)":
            c, sync, j = self.new("nop"), self.new("full"), self.new("nop")
            if cur is not None:
                self.link(cur, c)
            self.link(c, sync)
            self.link(sync, j)
            self.link(c, j)
            self.ast[id(st)] = sync
            return j
        kind, regs = expr_kind(t)
        n = self.new(kind)
        n.regs = regs
        n.use, n.dfn = reads_writes(t)                   # (full/targ: reads of argument expressions only)
        if kind != "plain":
            assert n.dfn == 0, t
        if cur is not None:
            self.link(cur, n)
        self.ast[id(st)] = n
        return n

    def build(self, body):
        self.entry = self.new("nop")
        end = self.lower(("block", body), self.entry)
        self.tail = None
        if end is not None:                               # falls off the end: an implicit return
            self.tail = self.new("ret")
            self.link(end, self.tail)
        for a, lab in self.gotos:
            self.link(a, self.labels[lab])

    def solve(self):
        ns = self.nodes
        # forward: may-dirty
        work, inw = list(reversed(ns)), set(map(id, ns))
        while work:
            n = work.pop()
            inw.discard(id(n))
            din = 0
            for p in n.pred:
                din |= p.dout
            n.din = din
            dout = 0 if n.kind == "full" else din & ~n.regs if n.kind == "targ" else din | n.dfn
            if dout != n.dout:
                n.dout = dout
                for s in n.succ:
                    if id(s) not in inw:
                        work.append(s); inw.add(id(s))
        # backward: live (write-backs count as reads)
        work, inw = list(ns), set(map(id, ns))
        while work:
            n = work.pop()
            inw.discard(id(n))
            lout = 0
            for s in n.succ:
                lout |= s.lin
            n.lout = lout
            if n.kind in ("full", "ret"):
                lin = n.din | n.use
            elif n.kind == "targ":
                lin = (n.din & n.regs) | n.use | (lout & ~n.regs)
            else:
                lin = n.use | (lout & ~n.dfn)
            if lin != n.lin:
                n.lin = lin
                for p in n.pred:
                    if id(p) not in inw:
                        work.append(p); inw.add(id(p))


# ---------- printing ----------
def loc(t):
    return REG.sub(lambda m: "0" if m.group(1) == "0" else f"r{m.group(1)}", t)


def wb(m):
    return " ".join(f"c->r[{r}] = r{r};" for r in regs_of(m))


def rl(m):
    return " ".join(f"r{r} = c->r[{r}];" for r in regs_of(m))


def wrap(pre, call, post):
    s = " ".join(x for x in (pre, call, post) if x)
    return "{ " + s + " }" if pre or post else s


def show(st, g):
    k = st[0]
    if k == "block":
        return "{ " + " ".join(show(x, g) for x in st[1]) + " }"
    if k == "label":
        return st[1] + ":;"
    if k == "goto":
        return f"goto {st[1]};"
    if k == "ret":
        return wrap(wb(g.ast[id(st)].din), "return;", "")
    if k == "if":
        return f"if ({loc(st[1])}) {show(st[2], g)}"
    if k == "switch":
        return f"switch ({loc(st[1])}) {{ " + " ".join(f"case {v}: goto {l};" for v, l in st[2]) + " }"
    t = st[1]
    n = g.ast[id(st)]
    if t == "EE_POLL(c)":
        return f"if (__builtin_expect(--ee_poll_budget < 0, 0)) {wrap(wb(n.din), 'ee_poll(c);', rl(n.lout)) or ';'}"
    if n.kind == "full":
        return wrap(wb(n.din), loc(t) + ";", rl(n.lout))
    if n.kind == "targ":
        return wrap(wb(n.din & n.regs), loc(t) + ";", rl(n.lout & n.regs))
    return loc(t) + ";"


def localize(lines):
    """lines: one function as emit_c writes it ('/* name */', 'void f_..(R5900 *c) {', body..., '}').
    Returns the new lines, or None to keep the function as it is."""
    text = strip_comments("\n".join(lines[2:-1]))
    if "ee_trace(" in text or re.search(r"\br\d+\b", text):
        return None
    used = bits(int(n) for n in REG.findall(text))
    if not used:
        return None
    for m in CALL.finditer(text):
        n = m.group(1)
        if not (SAFE.match(n) or FULL.match(n) or TARGETED.match(n)):
            return None
    body = P(text).stmts(None)
    g = Graph()
    g.build(body)
    g.solve()
    out = lines[:2]
    ent = g.entry.lout & used
    rest = used & ~ent
    decl = []
    if ent:
        decl.append(", ".join(f"r{r} = c->r[{r}]" for r in regs_of(ent)))
    if rest:
        decl.append(", ".join(f"r{r}" for r in regs_of(rest)))
    out.append("  uint64_t " + ", ".join(decl) + ";")
    for st in body:
        s = show(st, g)
        out.append(s if st[0] == "label" else "  " + s)
    if g.tail is not None and g.tail.din:
        out.append("  " + wb(g.tail.din))
    out.append("}")
    return out


def localize_file(path):
    src = open(path, encoding="utf-8", errors="surrogateescape").read()
    lines = src.split("\n")
    out, n_done, n_kept = [], 0, 0
    k = 0
    while k < len(lines):
        l = lines[k]
        if l.startswith("/* ") and k + 1 < len(lines) and lines[k + 1].startswith("void f_") \
                and not lines[k + 1].rstrip().endswith("}"):
            j = k + 1
            while lines[j] != "}":
                j += 1
            fn = lines[k:j + 1]
            new = localize(fn)
            if new is None:
                out.extend(fn); n_kept += 1
            else:
                out.extend(new); n_done += 1
            k = j + 1
            continue
        out.append(l)
        k += 1
    open(path, "w", encoding="utf-8", errors="surrogateescape").write("\n".join(out))
    return n_done, n_kept


if __name__ == "__main__":
    td = tk = 0
    for p in sys.argv[1:]:
        d, kk = localize_file(p)
        td += d; tk += kk
    print(f"localized {td} functions, left {tk} as they were")
