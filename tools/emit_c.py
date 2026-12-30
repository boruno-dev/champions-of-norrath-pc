"""Static recompiler: turns the R5900 functions exported from Ghidra into C.

usage: emit_c.py <data dir> <out dir> <elf> [functions per file]

Each PS2 function at address A becomes `void f_A(R5900 *c)`. Registers live in the R5900 struct
(runtime/ee.h). Branches inside a function become gotos; branches or jumps that leave the function
become calls followed by return (tail calls). Indirect jumps use Ghidra's jump-table targets when known,
otherwise the runtime's address lookup (ee_call).
"""
import os
import sys
from collections import defaultdict

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from r5900 import decode, BRANCHES, LIKELY, JUMPS, BCN  # noqa: E402
import cfg  # noqa: E402

STATS = defaultdict(int)          # op -> count emitted as an "unimplemented" call


# functions seen with NaN-pattern float operands (EE_FCOUNT study, 2026-12-16): their FPU ops keep the exact clamps
FCLAMP_EXACT = {"quatNormalize"}

from localize import localize

def R(n):
    return "0" if n == 0 else f"c->r[{n}]"


def S32(x):
    return f"(uint64_t)(int64_t)(int32_t)({x})"


def load_data(d):
    funcs = []
    for line in open(os.path.join(d, "functions.tsv"), encoding="utf-8"):
        e, name, ranges = line.rstrip("\n").split("\t")
        rs = []
        for r in ranges.split(","):
            a, b = r.split("-")
            rs.append((int(a.split("::")[-1], 16), int(b.split("::")[-1], 16)))
        funcs.append((int(e.split("::")[-1], 16), name, rs))
    words = {}
    ip = os.path.join(d, "insns.tsv")            # only a cross-check: the words themselves come from the ELF
    for line in open(ip, encoding="utf-8") if os.path.exists(ip) else ():
        a, w, _ = line.split("\t")
        words[int(a, 16)] = int(w, 16)
    jumps = {}
    for line in open(os.path.join(d, "jumps.tsv"), encoding="utf-8"):
        a, _, t = line.rstrip("\n").split("\t")
        jumps[int(a, 16)] = [int(x, 16) for x in t.split(",") if x]
    return funcs, words, jumps


class FuncEmitter:
    def __init__(self, entry, name, ranges, words, jumps, starts):
        self.entry, self.name, self.ranges = entry, name, ranges
        self.words, self.jumps, self.starts = words, jumps, starts
        self.addrs = sorted(ranges)          # body addresses from cfg.discover
        self.inbody = set(self.addrs)
        self.labels = set()
        self.loops = set()        # labels reached from a later address: loop heads get an interrupt poll
        self.cur = entry
        self.out = []

    # ---------- helpers ----------
    def call_to(self, target):
        """C statement that calls the code at target (then the caller decides whether to return)."""
        if target in self.starts:
            return f"f_{target:08x}(c);"
        return f"ee_call(c, 0x{target:08x}u);"

    def jump_to(self, target):
        """Transfer control to target: goto when inside this function, else tail call."""
        if target in self.inbody:
            self.labels.add(target)
            if target <= self.cur:
                self.loops.add(target)
            return f"goto L_{target:08x};"
        return f"{{ {self.call_to(target)} return; }}"

    # ---------- per instruction ----------
    def simple(self, a, i):
        """C for a non-control-flow instruction."""
        op, rs, rt, rd, sa = i.op, i.rs, i.rt, i.rd, i.sa
        imm, uimm = i.imm, i.uimm
        ea = f"(uint32_t)({R(rs)} + {imm})" if imm else f"(uint32_t){R(rs)}"

        def w(reg, expr):
            return "" if reg == 0 else f"c->r[{reg}] = {expr};"

        # --- ALU ---
        if op == "sll":
            return "" if i.word == 0 else w(rd, S32(f"(uint32_t){R(rt)} << {sa}"))
        if op == "srl": return w(rd, S32(f"(uint32_t){R(rt)} >> {sa}"))
        if op == "sra": return w(rd, S32(f"(int32_t){R(rt)} >> {sa}"))
        if op == "sllv": return w(rd, S32(f"(uint32_t){R(rt)} << ({R(rs)} & 31)"))
        if op == "srlv": return w(rd, S32(f"(uint32_t){R(rt)} >> ({R(rs)} & 31)"))
        if op == "srav": return w(rd, S32(f"(int32_t){R(rt)} >> ({R(rs)} & 31)"))
        if op == "dsll": return w(rd, f"{R(rt)} << {sa}")
        if op == "dsrl": return w(rd, f"{R(rt)} >> {sa}")
        if op == "dsra": return w(rd, f"(uint64_t)((int64_t){R(rt)} >> {sa})")
        if op == "dsll32": return w(rd, f"{R(rt)} << {sa + 32}")
        if op == "dsrl32": return w(rd, f"{R(rt)} >> {sa + 32}")
        if op == "dsra32": return w(rd, f"(uint64_t)((int64_t){R(rt)} >> {sa + 32})")
        if op == "dsllv": return w(rd, f"{R(rt)} << ({R(rs)} & 63)")
        if op == "dsrlv": return w(rd, f"{R(rt)} >> ({R(rs)} & 63)")
        if op == "dsrav": return w(rd, f"(uint64_t)((int64_t){R(rt)} >> ({R(rs)} & 63))")
        if op == "movz": return "" if rd == 0 else f"if ({R(rt)} == 0) c->r[{rd}] = {R(rs)};"
        if op == "movn": return "" if rd == 0 else f"if ({R(rt)} != 0) c->r[{rd}] = {R(rs)};"
        if op in ("add", "addu"): return w(rd, S32(f"(uint32_t){R(rs)} + (uint32_t){R(rt)}"))
        if op in ("sub", "subu"): return w(rd, S32(f"(uint32_t){R(rs)} - (uint32_t){R(rt)}"))
        if op in ("dadd", "daddu"): return w(rd, f"{R(rs)} + {R(rt)}")
        if op in ("dsub", "dsubu"): return w(rd, f"{R(rs)} - {R(rt)}")
        if op == "and": return w(rd, f"{R(rs)} & {R(rt)}")
        if op == "or": return w(rd, f"{R(rs)} | {R(rt)}")
        if op == "xor": return w(rd, f"{R(rs)} ^ {R(rt)}")
        if op == "nor": return w(rd, f"~({R(rs)} | {R(rt)})")
        if op == "slt": return w(rd, f"(int64_t){R(rs)} < (int64_t){R(rt)}")
        if op == "sltu": return w(rd, f"{R(rs)} < {R(rt)}")
        if op in ("addi", "addiu"): return w(rt, S32(f"(uint32_t){R(rs)} + {imm}"))
        if op in ("daddi", "daddiu"): return w(rt, f"{R(rs)} + (uint64_t){imm}LL")
        if op == "slti": return w(rt, f"(int64_t){R(rs)} < {imm}")
        if op == "sltiu": return w(rt, f"{R(rs)} < (uint64_t){imm}LL")
        if op == "andi": return w(rt, f"{R(rs)} & 0x{uimm:x}u")
        if op == "ori": return w(rt, f"{R(rs)} | 0x{uimm:x}u")
        if op == "xori": return w(rt, f"{R(rs)} ^ 0x{uimm:x}u")
        if op == "lui": return w(rt, S32(f"0x{uimm << 16:x}u"))
        if op == "mfhi": return w(rd, "c->hi")
        if op == "mflo": return w(rd, "c->lo")
        if op == "mthi": return f"c->hi = {R(rs)};"
        if op == "mtlo": return f"c->lo = {R(rs)};"
        if op == "mfhi1": return w(rd, "c->hi1")
        if op == "mflo1": return w(rd, "c->lo1")
        if op == "mthi1": return f"c->hi1 = {R(rs)};"
        if op == "mtlo1": return f"c->lo1 = {R(rs)};"
        if op == "mfsa": return w(rd, "c->sa")
        if op == "mtsa": return f"c->sa = (uint32_t){R(rs)};"
        if op == "mtsab": return f"c->sa = ((((uint32_t){R(rs)}) & 15) ^ ({uimm} & 15)) * 8;"
        if op == "mtsah": return f"c->sa = ((((uint32_t){R(rs)}) & 7) ^ ({uimm} & 7)) * 16;"
        if op in ("mult", "multu", "mult1", "multu1", "madd", "maddu", "madd1", "maddu1",
                  "div", "divu", "div1", "divu1"):
            return f"ee_{op}(c, {rd}, {rs}, {rt});"
        if op == "sync" or op == "cache" or op == "pref":
            return ""
        if op in ("syscall", "break"):
            return f"c->pc = 0x{a:08x}u; ee_{op}(c);"
        if op in ("tge", "tgeu", "tlt", "tltu", "teq", "tne", "tgei", "tgeiu", "tlti", "tltiu",
                  "teqi", "tnei"):
            return f"/* trap {op} ignored */"
        # --- loads / stores ---
        loads = {"lb": "(uint64_t)(int64_t)(int8_t)ee_rd8", "lbu": "(uint64_t)ee_rd8",
                 "lh": "(uint64_t)(int64_t)(int16_t)ee_rd16", "lhu": "(uint64_t)ee_rd16",
                 "lw": "(uint64_t)(int64_t)(int32_t)ee_rd32", "lwu": "(uint64_t)ee_rd32",
                 "ld": "ee_rd64"}
        if op in loads:
            if rt == 0:
                return ""
            return f"c->r[{rt}] = {loads[op]}(c, {ea});"
        stores = {"sb": ("ee_wr8", "(uint8_t)"), "sh": ("ee_wr16", "(uint16_t)"),
                  "sw": ("ee_wr32", "(uint32_t)"), "sd": ("ee_wr64", "")}
        if op in stores:
            fn, cast = stores[op]
            if rs == 29: fn += "s"          # through $sp: no page bookkeeping (ee.h ee_wr32s)
            return f"{fn}(c, {ea}, {cast}{R(rt)});"
        if op in ("lwl", "lwr", "ldl", "ldr", "swl", "swr", "sdl", "sdr"):
            return f"ee_{op}(c, {rt}, {ea});"
        if op == "lq":
            return "" if rt == 0 else f"ee_lq(c, {rt}, {ea});"
        if op == "sq":
            return f"ee_sq{'s' if rs == 29 else ''}(c, {rt}, {ea});"
        if op == "lwc1": return f"c->fpr[{rt}].u = ee_rd32(c, {ea});"
        if op == "swc1": return f"ee_wr32{'s' if rs == 29 else ''}(c, {ea}, c->fpr[{rt}].u);"
        if op == "lqc2": return f"ee_lqc2(c, {rt}, {ea});"
        if op == "sqc2": return f"ee_sqc2(c, {rt}, {ea});"
        # --- COP0 ---
        if op == "mfc0": return f"{{ uint64_t t = {S32(f'ee_mfc0(c, {rd})')}; " + (f"c->r[{rt}] = t; }}" if rt else "(void)t; }")
        if op == "mtc0": return f"ee_mtc0(c, {rd}, (uint32_t){R(rt)});"
        if op in ("ei", "di", "eret", "tlbr", "tlbwi", "tlbwr", "tlbp", "cop0"):
            return f"ee_cop0_op(c, 0x{i.word:08x}u);"
        # --- COP1 ---
        fs, ft, fd = i.fs, i.ft, i.fd
        F = lambda n: f"c->fpr[{n}].f"
        # an operand: exponent 255 is +-huge to the EE, not Inf/NaN. ee_fopF / ee_fclampF skip the clamps on the Vita
        # (ee.h; CON_EEFCLAMP=1 restores them); FCLAMP_EXACT functions always clamp
        ex = self.name in FCLAMP_EXACT
        FO, FC = ("ee_fop", "ee_fclamp") if ex else ("ee_fopF", "ee_fclampF")
        O = lambda n: f"{FO}(c->fpr[{n}].f)"
        if op == "mfc1": return w(rt, S32(f"c->fpr[{fs}].u"))
        if op == "mtc1": return f"c->fpr[{fs}].u = (uint32_t){R(rt)};"
        if op == "cfc1": return w(rt, S32(f"ee_cfc1(c, {fs})"))
        if op == "ctc1": return f"ee_ctc1(c, {fs}, (uint32_t){R(rt)});"
        fpu = {"add.s": f"{F(fd)} = {FC}({O(fs)} + {O(ft)});",
               "sub.s": f"{F(fd)} = {FC}({O(fs)} - {O(ft)});",
               "mul.s": f"{F(fd)} = {FC}({O(fs)} * {O(ft)});",
               "div.s": f"{F(fd)} = ee_fdiv(c, {O(fs)}, {O(ft)});",
               "sqrt.s": f"{F(fd)} = sqrtf(fabsf({O(ft)}));",
               "rsqrt.s": f"{F(fd)} = ee_fdiv(c, {O(fs)}, sqrtf(fabsf({O(ft)})));",
               "abs.s": f"{F(fd)} = fabsf({O(fs)});",
               "mov.s": f"c->fpr[{fd}].u = c->fpr[{fs}].u;",
               "neg.s": f"c->fpr[{fd}].u = c->fpr[{fs}].u ^ 0x80000000u;",
               "adda.s": f"c->facc = {FC}({O(fs)} + {O(ft)});",
               "suba.s": f"c->facc = {FC}({O(fs)} - {O(ft)});",
               "mula.s": f"c->facc = {FC}({O(fs)} * {O(ft)});",
               "madd.s": f"{F(fd)} = {FC}(c->facc + {O(fs)} * {O(ft)});",
               "msub.s": f"{F(fd)} = {FC}(c->facc - {O(fs)} * {O(ft)});",
               "madda.s": f"c->facc = {FC}(c->facc + {O(fs)} * {O(ft)});",
               "msuba.s": f"c->facc = {FC}(c->facc - {O(fs)} * {O(ft)});",
               "cvt.w.s": f"c->fpr[{fd}].u = (uint32_t)ee_cvtw({O(fs)});",
               "cvt.s.w": f"{F(fd)} = (float)(int32_t)c->fpr[{fs}].u;",
               "max.s": f"{F(fd)} = {O(fs)} > {O(ft)} ? {O(fs)} : {O(ft)};",
               "min.s": f"{F(fd)} = {O(fs)} < {O(ft)} ? {O(fs)} : {O(ft)};",
               "c.f.s": "c->fcr31 &= ~FPU_C;",
               "c.eq.s": f"c->fcr31 = ({O(fs)} == {O(ft)}) ? (c->fcr31 | FPU_C) : (c->fcr31 & ~FPU_C);",
               "c.lt.s": f"c->fcr31 = ({O(fs)} < {O(ft)}) ? (c->fcr31 | FPU_C) : (c->fcr31 & ~FPU_C);",
               "c.le.s": f"c->fcr31 = ({O(fs)} <= {O(ft)}) ? (c->fcr31 | FPU_C) : (c->fcr31 & ~FPU_C);"}
        if op in fpu:
            return fpu[op]
        # --- COP2 moves ---
        if op == "qmfc2": return "" if rt == 0 else f"ee_qmfc2(c, {rt}, {rd});"
        if op == "qmtc2": return f"ee_qmtc2(c, {rt}, {rd});"
        if op == "cfc2": return w(rt, S32(f"ee_cfc2(c, {rd})"))
        if op == "ctc2": return f"ee_ctc2(c, {rd}, (uint32_t){R(rt)});"
        # --- VU0 macro ops: one runtime helper per op, all fields passed ---
        if op.startswith("v") or op in ("vcallms", "vcallmsr"):
            x = i.extra
            return (f"vu0_{op}(c, {i.dest}, {i.ft}, {i.fs}, {i.fd}, {i.bc}, "
                    f"{x.get('fsf', 0)}, {x.get('ftf', 0)}, {x.get('imm5', x.get('imm15', 0))});")
        # --- MMI (128-bit integer) ops ---
        if op.startswith("p") or op in ("qfsrv", "plzcw"):
            if rd == 0 and op not in ("pmthi", "pmtlo", "pmthl", "pmaddw", "pmsubw", "pmaddh",
                                      "phmadh", "pmsubh", "phmsbh", "pmultw", "pmultuw", "pmulth",
                                      "pdivw", "pdivuw", "pdivbw", "pmadduw"):
                return ""
            return f"mmi_{op}(c, {rd}, {rs}, {rt}, {sa});"
        STATS[op] += 1
        return f"ee_unimpl(c, 0x{a:08x}u, 0x{i.word:08x}u); /* {op} */"

    def cond(self, i):
        rs, rt = i.rs, i.rt
        base = i.op[:-1] if i.op in LIKELY else i.op
        base = base.replace("all", "al")
        if base == "beq": return f"{R(rs)} == {R(rt)}"
        if base == "bne": return f"{R(rs)} != {R(rt)}"
        if base == "blez": return f"(int64_t){R(rs)} <= 0"
        if base == "bgtz": return f"(int64_t){R(rs)} > 0"
        if base in ("bltz", "bltzal"): return f"(int64_t){R(rs)} < 0"
        if base in ("bgez", "bgezal"): return f"(int64_t){R(rs)} >= 0"
        if base == "bc1f": return "!(c->fcr31 & FPU_C)"
        if base == "bc1t": return "(c->fcr31 & FPU_C)"
        if base == "bc0f": return "!ee_cpcond0(c)"
        if base == "bc0t": return "ee_cpcond0(c)"
        if base == "bc2f": return "!ee_cpcond2(c)"
        if base == "bc2t": return "ee_cpcond2(c)"
        raise ValueError(i.op)

    def emit(self):
        o = self.out
        skip = set()
        body = []          # (address, lines, kind)  kind: "n" normal, "ds" delay slot reachable only by goto, "out" fall-out
        for a in self.addrs:
            if a in skip:
                continue
            self.cur = a
            i = decode(self.words[a])
            nxt = a + 4
            if i.op in BRANCHES or i.op in JUMPS:
                ds = decode(self.words[nxt]) if nxt in self.words else decode(0)
                bad_ds = ds.op in BRANCHES or ds.op in JUMPS
                dsc = "/* branch in delay slot ignored */" if bad_ds else self.simple(nxt, ds)
                if nxt in self.inbody:
                    skip.add(nxt)
                after = a + 8
                body.append((a, self.control(a, i, dsc, after), "n"))
                if nxt in self.inbody:
                    body.append((nxt, [dsc, self.flow_next(after)], "ds"))
                if i.op in ("jal", "jalr") and after not in self.inbody:
                    body.append((after, [f"{{ {self.call_to(after)} return; }} /* falls out of function */"], "out"))
                continue
            if i.op == "eret":
                # kernel-mode return: the code always stores its return address in EPC/ErrorEPC first
                body.append((a, ["return; /* eret */"], "n"))
                continue
            body.append((a, [self.simple(a, i)], "n"))
            if nxt not in self.inbody:
                body.append((nxt, [f"{{ {self.call_to(nxt)} return; }} /* falls out of function */"], "out"))
        o.append(f"/* {self.name} */")
        o.append(f"void f_{self.entry:08x}(R5900 *c) {{")
        if self.addrs and self.addrs[0] != self.entry:
            self.labels.add(self.entry)
            o.append(f"  goto L_{self.entry:08x};")
        for a, lines, kind in body:
            if kind == "ds" and a not in self.labels:
                continue
            if kind != "out" and a in self.labels:
                o.append(f"L_{a:08x}:;" + (" EE_POLL(c);" if a in self.loops else ""))
            o.extend("  " + l for l in lines if l)
        o.append("}")
        return o

    def flow_next(self, after):
        if after in self.inbody:
            self.labels.add(after)
            return f"goto L_{after:08x};"
        return f"{{ {self.call_to(after)} return; }}"

    def control(self, a, i, dsc, after):
        op = i.op
        ret_addr = f"0x{after:08x}u"
        if op == "j":
            t = (a & 0xf0000000) | (i.target << 2)
            return [dsc, self.jump_to(t)]
        if op == "jal":
            t = (a & 0xf0000000) | (i.target << 2)
            return [f"c->r[31] = {S32(ret_addr)};", dsc, self.call_to(t)]
        if op == "jr":
            if i.rs == 31:
                return [dsc, "return;"]
            targets = [t for t in self.jumps.get(a, []) if t in self.inbody]
            lines = [f"{{ uint32_t t = (uint32_t){R(i.rs)};", dsc]
            if targets:
                lines.append("switch (t) {")
                for t in sorted(set(targets)):
                    self.labels.add(t)
                    lines.append(f"  case 0x{t:08x}u: goto L_{t:08x};")
                lines.append("}")
            lines.append("ee_call(c, t); return; }")
            return lines
        if op == "jalr":
            lines = [f"{{ uint32_t t = (uint32_t){R(i.rs)};"]
            if i.rd:
                lines.append(f"c->r[{i.rd}] = {S32(ret_addr)};")
            lines += [dsc, "ee_call(c, t); }"]
            return lines
        # conditional branches
        t = (a + 4 + (i.imm << 2)) & 0xffffffff
        link = op in ("bltzal", "bgezal", "bltzall", "bgezall")
        cond = self.cond(i)
        lines = []
        if link:
            lines.append(f"c->r[31] = {S32(ret_addr)};")
        if op in LIKELY:
            if link:
                lines.append(f"if ({cond}) {{ {dsc} {self.call_to(t)} }}")
            else:
                lines.append(f"if ({cond}) {{ {dsc} {self.jump_to(t)} }}")
        else:
            if link:
                lines.append(f"{{ int bt = {cond}; {dsc} if (bt) {{ {self.call_to(t)} }} }}")
            elif cond == "0 == 0":               # unconditional "b"
                lines += [dsc, self.jump_to(t)]
            else:
                lines.append(f"{{ int bt = {cond}; {dsc} if (bt) {self.jump_to(t)} }}")
        lines.append(self.flow_next(after))
        return lines


def main():
    data, out, elf_path = sys.argv[1], sys.argv[2], sys.argv[3]
    per = int(sys.argv[4]) if len(sys.argv) > 4 else 200
    gfuncs, _gwords, gjumps = load_data(data)
    names = {e: n for e, n, _ in gfuncs}
    elf = cfg.Elf(elf_path)
    bodies, tables, cstats = cfg.discover(elf, list(names) + [elf.entry], gjumps)
    print(f"cfg: {len(bodies)} functions ({len(bodies) - len(names)} not in Ghidra), "
          f"jump tables resolved {cstats['tables_resolved']}, unresolved {cstats['tables_unresolved']}, "
          f"entries found via data pointers {cstats['data_entries']}")
    words = {}
    for e, body in bodies.items():
        for a in body:
            w = elf.word(a)
            if w is not None:
                words[a] = w
            if elf.word(a + 4) is not None:
                words[a + 4] = elf.word(a + 4)
    jumps = tables
    funcs = [(e, names.get(e, f"sub_{e:08x}"), bodies[e]) for e in sorted(bodies)]
    starts = set(bodies)
    hle = {}
    hp = os.path.join(os.path.dirname(os.path.abspath(__file__)), "hle.txt")
    for line in open(hp):
        line = line.split("#")[0].split()
        if len(line) >= 2:
            if line[0].startswith("0x"):
                hle[int(line[0], 16)] = line[1]
                continue
            match = [e for e, n in names.items() if n == line[0]]
            if len(match) != 1:
                sys.exit(f"hle.txt: {line[0]} matches {len(match)} functions")
            hle[match[0]] = line[1]
    traced = set()
    tp = os.path.join(os.path.dirname(os.path.abspath(__file__)), "trace.txt")
    if os.path.exists(tp):
        for line in open(tp):
            line = line.split("#")[0].strip()
            if line:
                traced |= {e for e, n in names.items() if n == line}
    os.makedirs(out, exist_ok=True)

    def write_if_changed(path, text):
        if os.path.exists(path) and open(path).read() == text:
            return
        with open(path, "w") as fh:
            fh.write(text)
    chunks = [funcs[k:k + per] for k in range(0, len(funcs), per)]
    h = "#pragma once\n#include \"ee.h\"\n"
    for e, _, _ in funcs:
        h += f"void f_{e:08x}(R5900 *c);\n"
    for e, n in sorted(hle.items()):
        h += f"void {n}(R5900 *c);\n"
    write_if_changed(os.path.join(out, "funcs.h"), h)
    with open(os.path.join(out, "table.c"), "w") as t:
        t.write("#include \"funcs.h\"\nconst EEFunc ee_func_table[] = {\n")
        for e, n, _ in sorted(funcs):
            t.write(f"  {{0x{e:08x}u, f_{e:08x}, \"{n.replace(chr(34), '')}\"}},\n")
        t.write(f"}};\nconst int ee_func_count = {len(funcs)};\n")
    for k, ch in enumerate(chunks):
        text = "#include \"funcs.h\"\n\n"
        for j, (e, n, r) in enumerate(ch):
            idx = k * per + j                     # index in ee_func_table: call counter slot
            if e in hle:
                text += f"/* {n}: replaced by native {hle[e]} (tools/hle.txt) */\nvoid f_{e:08x}(R5900 *c) {{ EE_PROF({idx}); {hle[e]}(c); }}\n\n"
            else:
                lines = FuncEmitter(e, n, r, words, jumps, starts).emit()
                lines.insert(2, f"  EE_PROF({idx});" + (f" ee_trace(c, {idx});" if e in traced else ""))
                if os.environ.get("EMIT_LOCALIZE"):    # registers in C locals (tools/localize.py): off, no gain on Vita
                    lines = localize(lines) or lines
                text += "\n".join(lines) + "\n\n"
        write_if_changed(os.path.join(out, f"gen_{k:03d}.c"), text)
    print(f"{len(funcs)} functions -> {len(chunks)} files")
    if STATS:
        print("unimplemented ops:", dict(STATS))


if __name__ == "__main__":
    main()
