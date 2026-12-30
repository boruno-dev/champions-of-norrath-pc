"""32-bit register locals for the game code (22 Dec).

The generated code keeps the 64-bit MIPS registers in c->r[] (memory): every instruction loads its operands and stores its
result, and on a 32-bit ARM each value is a pair. tools/localize.py moved them into uint64_t locals, which spilled (+75% loads).
Here each register n used by a function gets one uint32_t local rN, its low word, and the high word is never held in a
register:
  - dirty: n was written by a 32-bit operation since the last label / sync point. The value is canonical (its high word is the
    sign of its low word, as every 32-bit MIPS operation leaves it), rN holds it and c->r[n] is stale.
  - clean: c->r[n] is exact (any 64-bit value) and rN equals its low word.
Reads are exact either way: dirty -> (uint64_t)(int64_t)(int32_t)rN, clean -> (uint64_t)hi << 32 | rN with hi read from
c->r[n]; GCC drops the high word wherever only the low one is used (address arithmetic, 32-bit operations), so most reads
become plain registers. A write whose value is canonical (32-bit operations, sign/zero-extending loads, compares, moves and
logic of canonical values) goes to rN only (dirty); any other value (64-bit operations, ld, lwu, mflo...) goes to c->r[n] and
rN (clean). Dirty registers are written back (sign-extended) before every label, goto, return, switch and call that may
read c->r[]: every label is a clean point, so the state is always known exactly and no analysis across blocks is needed.
After calls (full: game functions, syscalls...; targeted: helpers given register numbers) the locals are loaded again; GCC
removes the loads nobody reads. Memory accesses, FPU and VU0 helpers do not touch c->r[]; ee_poll's slow path writes back.
A function with anything this pass does not know is left as it was.

usage: narrow.py [-o DIR] <gen files...>   (rewrites them in place, or writes the rewritten copies to DIR)
The Vita build uses them with -DNARROW=ON (vita/CMakeLists.txt: game code from out_narrow/):
    python tools/narrow.py -o out_narrow out/gen_*.c
Checked against the emitted code by tools/narrowcheck (run.py: PC, random start states; bench.py: Vita / Vita3K timing).
"""
import re
import sys

import os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from localize import P, strip_comments  # noqa: E402

REG = re.compile(r"c->r\[(\d+)\]")
FREG = re.compile(r"c->fpr\[(\d+)\]")
FWRITE = re.compile(r"c->fpr\[(\d+)\]\.[uf] =(?!=)")
WSTART = re.compile(r"^c->r\[(\d+)\] = (.*)$", re.S)
ANYW = re.compile(r"c->r\[\d+\]\s*([-+*/%&|^]|<<|>>)?=(?!=)")
SAFE = re.compile(r"^(ee_(rd|wr)(8|16|32|64|128)s?|ee_fdiv|ee_cvtw|ee_lqc2|ee_sqc2|ee_cfc1|ee_ctc1|ee_cfc2|ee_ctc2|"
                  r"ee_cpcond0|ee_cpcond2|ee_mfc0|vu0_\w+|EE_PROF|EE_POLL)$")
FULL = re.compile(r"^(f_[0-9a-f]{8}|ee_call|ee_syscall|ee_break|ee_cop0_op|ee_mtc0|ee_unimpl)$")
TARGETED = re.compile(r"^(ee_(ldl|ldr|sdl|sdr|lwl|lwr|swl|swr|lq|sq|sqs|qmtc2|qmfc2|mult1?|multu1?|madd1?|maddu1?|"
                      r"div1?|divu1?)|mmi_\w+)$")
CALL = re.compile(r"\b([A-Za-z_]\w*)\(c([,)])")


FPR = True          # FPU registers in locals too (False: general registers only)


class Skip(Exception):
    pass


def match_paren(s, i):
    """s[i] == '(': index of the matching ')'"""
    d = 0
    for j in range(i, len(s)):
        if s[j] == "(":
            d += 1
        elif s[j] == ")":
            d -= 1
            if d == 0:
                return j
    return -1


def top_level(s):
    """the parts of s outside parentheses, with the parenthesised parts blanked"""
    out, d = [], 0
    for ch in s:
        if ch == "(":
            d += 1
            out.append(" ")
        elif ch == ")":
            d -= 1
            out.append(" ")
        else:
            out.append(ch if d == 0 else " ")
    return "".join(out)


def whole_operand(s):
    """is s one primary expression: (..) or name(..) or name or name[..] spanning all of s?"""
    s = s.strip()
    if not s:
        return False
    if s[0] == "(":
        return match_paren(s, 0) == len(s) - 1
    m = re.match(r"[A-Za-z_]\w*", s)
    if not m:
        return False
    j = m.end()
    if j == len(s):
        return True
    if s[j] == "(":
        return match_paren(s, j) == len(s) - 1
    return False


CANON_CASTS = ("(uint64_t)(int64_t)(int32_t)", "(uint64_t)(int64_t)(int16_t)", "(uint64_t)(int64_t)(int8_t)",
               "(uint64_t)(uint16_t)", "(uint64_t)(uint8_t)")
ZEXT_SMALL = re.compile(r"^\(uint64_t\)(ee_rd8|ee_rd16)\(")
MOVE = re.compile(r"^c->r\[(\d+)\](?: \+ 0| \| 0)?$")
LOGK = re.compile(r"^c->r\[(\d+)\] ([|^&]) (0x[0-9a-f]+u?|\d+u?)$")
LOGR = re.compile(r"^c->r\[(\d+)\] ([|^&]) c->r\[(\d+)\]$")
NOR = re.compile(r"^~\(c->r\[(\d+)\] \| c->r\[(\d+)\]\)$")
CMP = re.compile(r"(<=|>=|==|!=|(?<![<>])<(?![<=])|(?<![<>-])>(?![>=]))")


def canonical(rhs, dirty):
    """is the value of rhs (original text) known to be canonical, given the dirty set (canonical registers)?"""
    rhs = rhs.strip()
    ok = lambda n: n == 0 or n in dirty
    for cst in CANON_CASTS:
        if rhs.startswith(cst) and whole_operand(rhs[len(cst):]):
            return True
    m = ZEXT_SMALL.match(rhs)
    if m and match_paren(rhs, rhs.index("(", 10)) == len(rhs) - 1:
        return True
    if re.fullmatch(r"[-0-9a-fx +|&^()u]+", rhs) and "c->" not in rhs:       # constants: 0 + 0, 0 | 0x8000...
        try:
            v = eval(re.sub(r"(0x[0-9a-f]+|\d+)u", r"\1", rhs))
        except Exception:
            return False
        return 0 <= v < 0x80000000
    m = MOVE.match(rhs)
    if m:
        return ok(int(m.group(1)))
    m = LOGK.match(rhs)
    if m:
        k = int(m.group(3).rstrip("u"), 0)
        if k >= 0x80000000:
            return False
        return True if m.group(2) == "&" else ok(int(m.group(1)))
    m = LOGR.match(rhs) or NOR.match(rhs)
    if m:
        return ok(int(m.group(1))) and ok(int(m.group(m.lastindex)))
    t = top_level(rhs)
    if "?" not in t and "&&" not in t and "||" not in t and CMP.search(t):
        return True                                   # a compare: 0 or 1
    return False


def rd(text, dirty):
    def sub(m):
        n = int(m.group(1))
        if n == 0:
            return "((uint64_t)0)"
        if n in dirty:
            return f"((uint64_t)(int64_t)(int32_t)r{n})"
        return f"(((uint64_t)((const uint32_t *)&c->r[{n}])[1] << 32) | r{n})"
    return REG.sub(sub, text)


def wb(dirty):
    return " ".join(f"c->r[{n}] = (uint64_t)(int64_t)(int32_t)r{n};" for n in sorted(dirty))


def join(*xs):
    return " ".join(x for x in xs if x)


def fp(text):
    return FREG.sub(lambda m: f"f{m.group(1)}", text) if FPR else text


class Fn:
    """The state at a point is (X, F): X the general registers held only in their locals (dirty: canonical, c->r[] stale), F the
    FPU registers whose locals may differ from c->fpr[] (FPU locals are always exact: 32-bit, no canonical form).
    S: label -> X when control reaches it (the intersection over the edges arriving); SF: label -> F (the union);
    edges / fedges: label -> what arrives. Before a call that may read c->fpr[] and at returns the F registers are stored."""
    def __init__(self, used, S, fused=(), SF=None):
        self.used, self.S, self.edges, self.fedges = used, S, {}, {}
        self.fused = sorted(fused)
        self.SF = SF or {}
        self.frl = " ".join(f"f{n} = c->fpr[{n}];" for n in self.fused)

    def edge(self, lab, st):
        X, F = st
        self.edges.setdefault(lab, []).append(frozenset(X))
        self.fedges.setdefault(lab, []).append(frozenset(F))
        return wb(X - self.S.get(lab, frozenset()))

    def reload(self, regs):
        return " ".join(f"r{n} = (uint32_t)c->r[{n}];" for n in sorted(regs) if n)

    def call_kind(self, t):
        kinds = []
        for m in CALL.finditer(t):
            n = m.group(1)
            if FULL.match(n) or TARGETED.match(n):
                if m.start() != 0 or not t.endswith(")"):
                    raise Skip("call inside an expression")
                if FULL.match(n):
                    kinds.append(("full", set()))
                else:
                    regs = set()
                    for a in t[t.index("(") + 1:-1].split(",")[1:]:
                        a = a.strip()
                        if not a.isdigit():
                            break
                        if 0 < int(a) < 32:
                            regs.add(int(a))
                    kinds.append(("targ", regs))
            elif not SAFE.match(n):
                raise Skip("unknown call " + n)
        if len(kinds) > 1:
            raise Skip("two syncing calls in a statement")
        return kinds[0] if kinds else ("plain", set())

    def expr(self, t, st):
        """one expression statement: (code, state after)"""
        X, F = st
        if t == "EE_POLL(c)":
            # ee_poll runs interrupt handlers on their own context and may switch EE threads (each on its own host
            # thread): nothing reads this thread's c->r[] / c->fpr[] meanwhile, so dirty registers stay in their locals
            return ("EE_POLL(c);", st)
        fw = {int(n) for n in FWRITE.findall(t)} if FPR else set()
        m = WSTART.match(t)
        nw = len(ANYW.findall(t))
        if m:
            if nw != 1 or fw:
                raise Skip("several writes")
            d, rhs = int(m.group(1)), m.group(2)
            if d == 0:
                raise Skip("write to r0")
            kind, regs = self.call_kind(rhs)
            if kind != "plain":
                raise Skip("syncing call in a write")
            r = fp(rd(rhs, X))
            if canonical(rhs, X):
                return (f"r{d} = (uint32_t)({r});", (X | {d}, F))
            return (f"{{ uint64_t t_ = {r}; c->r[{d}] = t_; r{d} = (uint32_t)t_; }}", (X - {d}, F))
        if nw:
            raise Skip("write inside a statement: " + t[:60])
        kind, regs = self.call_kind(t)
        if kind != "plain" and fw:
            raise Skip("FPU write in a call statement")
        r = fp(rd(t, X))
        if kind == "full":
            return (join(wb(X), fwb(F), r + ";", self.reload(self.used), self.frl), (frozenset(), frozenset()))
        if kind == "targ":
            return (join(wb(X & regs), r + ";", self.reload(regs & self.used)), (X - regs, F))
        return (r + ";", (X, F | fw))

    def stmt(self, st, s):
        """(code, state after or None when control does not fall through)"""
        k = st[0]
        if k == "label":
            pre = self.edge(st[1], s) if s is not None else ""
            return (join(pre, st[1] + ":;"), (self.S.get(st[1], frozenset()), self.SF.get(st[1], frozenset())))
        if s is None:
            s = (frozenset(), frozenset())                # unreachable until a label: any consistent state
        X, F = s
        if k == "block":
            out = []
            for x in st[1]:
                c, s = self.stmt(x, s)
                out.append(c)
            return ("{ " + join(*out) + " }", s)
        if k == "goto":
            return (join(self.edge(st[1], s), f"goto {st[1]};"), None)
        if k == "ret":
            return (join(wb(X), fwb(F), "return;"), None)
        if k == "switch":
            cases = " ".join(f"case {v}: {{ {join(self.edge(l, s), f'goto {l};')} }}" for v, l in st[2])
            return (f"switch ({fp(rd(st[1], X))}) {{ {cases} }}", s)
        if k == "if":
            cond = fp(rd(st[1], X))
            body, sb = self.stmt(st[2], s)
            if sb is None:
                return (f"if ({cond}) {{ {body} }}", s)
            Xb, Fb = sb
            I = X & Xb
            els = wb(X - I)
            return (f"if ({cond}) {{ {join(body, wb(Xb - I))} }}" + (f" else {{ {els} }}" if els else ""), (I, F | Fb))
        if k == "expr":
            return self.expr(st[1], s)
        raise Skip("statement " + k)

    def run(self, body):
        out, s = [], (frozenset(), frozenset())
        for st in body:
            c, s = self.stmt(st, s)
            out.append((st[0], c))
        return out, s


def fwb(F):
    return " ".join(f"c->fpr[{n}] = f{n};" for n in sorted(F))


def narrow(lines):
    """lines: one function as emit_c writes it ('/* name */', 'void f_..(R5900 *c) {', body..., '}').
    Returns the new lines, or None to keep the function as it is."""
    text = strip_comments("\n".join(lines[2:-1]))
    if "ee_trace(" in text or re.search(r"\b[rf]\d+\b", text) or "&c->r[" in text or "&c->fpr[" in text or "t_" in text:
        return None
    used = {int(n) for n in REG.findall(text)} - {0}
    fused = {int(n) for n in FREG.findall(text)} if FPR else set()
    if not used and not fused:
        return None
    try:
        body = P(text).stmts(None)
        labels = set()

        def find_labels(st):
            if st[0] == "label":
                labels.add(st[1])
            elif st[0] == "block":
                for x in st[1]:
                    find_labels(x)
            elif st[0] == "if":
                find_labels(st[2])
        for st in body:
            find_labels(st)
        S = {l: frozenset(used) for l in labels}
        SF = {l: frozenset() for l in labels}
        for _ in range(200):
            f = Fn(used, S, fused, SF)
            f.run(body)
            new = {l: S[l].intersection(*f.edges[l]) if f.edges.get(l) else frozenset() for l in labels}
            newf = {l: SF[l].union(*f.fedges[l]) if f.fedges.get(l) else SF[l] for l in labels}
            if new == S and newf == SF:
                break
            S, SF = new, newf
        else:
            return None
        f = Fn(used, S, fused, SF)
        res, st = f.run(body)
        out = lines[:2]
        if used:
            out.append("  uint32_t " + ", ".join(f"r{n} = (uint32_t)c->r[{n}]" for n in sorted(used)) + ";")
        if fused:
            out.append("  fpr_t " + ", ".join(f"f{n} = c->fpr[{n}]" for n in sorted(fused)) + ";")
        for kind, c in res:
            out.append("  " + c)
        if st is not None and (st[0] or st[1]):
            out.append("  " + join(wb(st[0]), fwb(st[1])))
        out.append("}")
        return out
    except (Skip, ValueError, AssertionError, IndexError):
        return None


def narrow_file(path):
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
            new = narrow(fn)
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
    import os
    import shutil
    args, td, tk = sys.argv[1:], 0, 0
    dest = None
    if args[:1] == ["-o"]:
        dest, args = args[1], args[2:]
        os.makedirs(dest, exist_ok=True)
    for p in args:
        if dest:
            q = os.path.join(dest, os.path.basename(p))
            shutil.copyfile(p, q)
            p = q
        d, kk = narrow_file(p)
        td += d; tk += kk
    print(f"narrowed {td} functions, left {tk} as they were")
