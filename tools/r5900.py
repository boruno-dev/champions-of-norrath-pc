"""R5900 (PS2 Emotion Engine) instruction decoder.

decode(word) -> Insn with a canonical lowercase op name and the raw fields.
Covers the MIPS III subset the EE implements, EE-specific instructions (MMI, LQ/SQ, MULT1...),
COP0, COP1 (EE single-precision FPU) and COP2 (VU0 macro mode).
"""
from dataclasses import dataclass, field


@dataclass
class Insn:
    word: int
    op: str                      # canonical name, e.g. "addiu", "paddw", "vadd", "mul.s"
    rs: int = 0
    rt: int = 0
    rd: int = 0
    sa: int = 0
    imm: int = 0                 # sign-extended 16-bit immediate
    uimm: int = 0                # zero-extended 16-bit immediate
    target: int = 0              # j/jal 26-bit index
    # COP1 / COP2 fields
    fs: int = 0
    ft: int = 0
    fd: int = 0
    dest: int = 0                # VU dest mask: bit3=x bit2=y bit1=z bit0=w
    bc: int = 0                  # VU broadcast field 0..3 = x,y,z,w
    extra: dict = field(default_factory=dict)


def _s16(v):
    return v - 0x10000 if v & 0x8000 else v


SPECIAL = {0: "sll", 2: "srl", 3: "sra", 4: "sllv", 6: "srlv", 7: "srav", 8: "jr", 9: "jalr",
           10: "movz", 11: "movn", 12: "syscall", 13: "break", 15: "sync", 16: "mfhi", 17: "mthi",
           18: "mflo", 19: "mtlo", 20: "dsllv", 22: "dsrlv", 23: "dsrav", 24: "mult", 25: "multu",
           26: "div", 27: "divu", 32: "add", 33: "addu", 34: "sub", 35: "subu", 36: "and", 37: "or",
           38: "xor", 39: "nor", 40: "mfsa", 41: "mtsa", 42: "slt", 43: "sltu", 44: "dadd",
           45: "daddu", 46: "dsub", 47: "dsubu", 48: "tge", 49: "tgeu", 50: "tlt", 51: "tltu",
           52: "teq", 54: "tne", 56: "dsll", 58: "dsrl", 59: "dsra", 60: "dsll32", 62: "dsrl32",
           63: "dsra32"}
REGIMM = {0: "bltz", 1: "bgez", 2: "bltzl", 3: "bgezl", 8: "tgei", 9: "tgeiu", 10: "tlti",
          11: "tltiu", 12: "teqi", 14: "tnei", 16: "bltzal", 17: "bgezal", 18: "bltzall",
          19: "bgezall", 24: "mtsab", 25: "mtsah"}
PRIMARY = {2: "j", 3: "jal", 4: "beq", 5: "bne", 6: "blez", 7: "bgtz", 8: "addi", 9: "addiu",
           10: "slti", 11: "sltiu", 12: "andi", 13: "ori", 14: "xori", 15: "lui", 20: "beql",
           21: "bnel", 22: "blezl", 23: "bgtzl", 24: "daddi", 25: "daddiu", 26: "ldl", 27: "ldr",
           30: "lq", 31: "sq", 32: "lb", 33: "lh", 34: "lwl", 35: "lw", 36: "lbu", 37: "lhu",
           38: "lwr", 39: "lwu", 40: "sb", 41: "sh", 42: "swl", 43: "sw", 44: "sdl", 45: "sdr",
           46: "swr", 47: "cache", 49: "lwc1", 51: "pref", 54: "lqc2", 55: "ld", 57: "swc1",
           62: "sqc2", 63: "sd"}
MMI = {0: "madd", 1: "maddu", 4: "plzcw", 16: "mfhi1", 17: "mthi1", 18: "mflo1", 19: "mtlo1",
       24: "mult1", 25: "multu1", 26: "div1", 27: "divu1", 32: "madd1", 33: "maddu1",
       48: "pmfhl", 49: "pmthl", 52: "psllh", 54: "psrlh", 55: "psrah", 60: "psllw",
       62: "psrlw", 63: "psraw"}
MMI0 = {0: "paddw", 1: "psubw", 2: "pcgtw", 3: "pmaxw", 4: "paddh", 5: "psubh", 6: "pcgth",
        7: "pmaxh", 8: "paddb", 9: "psubb", 10: "pcgtb", 16: "paddsw", 17: "psubsw", 18: "pextlw",
        19: "ppacw", 20: "paddsh", 21: "psubsh", 22: "pextlh", 23: "ppach", 24: "paddsb",
        25: "psubsb", 26: "pextlb", 27: "ppacb", 30: "pext5", 31: "ppac5"}
MMI1 = {1: "pabsw", 2: "pceqw", 3: "pminw", 4: "padsbh", 5: "pabsh", 6: "pceqh", 7: "pminh",
        10: "pceqb", 16: "padduw", 17: "psubuw", 18: "pextuw", 20: "padduh", 21: "psubuh",
        22: "pextuh", 24: "paddub", 25: "psubub", 26: "pextub", 27: "qfsrv"}
MMI2 = {0: "pmaddw", 2: "psllvw", 3: "psrlvw", 4: "pmsubw", 8: "pmfhi", 9: "pmflo", 10: "pinth",
        12: "pmultw", 13: "pdivw", 14: "pcpyld", 16: "pmaddh", 17: "phmadh", 18: "pand",
        19: "pxor", 20: "pmsubh", 21: "phmsbh", 26: "pexeh", 27: "prevh", 28: "pmulth",
        29: "pdivbw", 30: "pexew", 31: "prot3w"}
MMI3 = {0: "pmadduw", 3: "psravw", 8: "pmthi", 9: "pmtlo", 10: "pinteh", 12: "pmultuw",
        13: "pdivuw", 14: "pcpyud", 18: "por", 19: "pnor", 26: "pexch", 27: "pcpyh", 30: "pexcw"}
COP1_S = {0: "add.s", 1: "sub.s", 2: "mul.s", 3: "div.s", 4: "sqrt.s", 5: "abs.s", 6: "mov.s",
          7: "neg.s", 22: "rsqrt.s", 24: "adda.s", 25: "suba.s", 26: "mula.s", 28: "madd.s",
          29: "msub.s", 30: "madda.s", 31: "msuba.s", 36: "cvt.w.s", 40: "max.s", 41: "min.s",
          48: "c.f.s", 50: "c.eq.s", 52: "c.lt.s", 54: "c.le.s"}
BCN = ["x", "y", "z", "w"]
VU1 = {}
for i, n in enumerate(["vadd", "vsub", "vmadd", "vmsub", "vmax", "vmini", "vmul"]):
    for b in range(4):
        VU1[i * 4 + b] = n + "bc"
VU1.update({28: "vmulq", 29: "vmaxi", 30: "vmuli", 31: "vminii", 32: "vaddq", 33: "vmaddq",
            34: "vaddi", 35: "vmaddi", 36: "vsubq", 37: "vmsubq", 38: "vsubi", 39: "vmsubi",
            40: "vadd", 41: "vmadd", 42: "vmul", 43: "vmax", 44: "vsub", 45: "vmsub", 46: "vopmsub",
            47: "vmini", 48: "viadd", 49: "visub", 50: "viaddi", 52: "viand", 53: "vior",
            56: "vcallms", 57: "vcallmsr"})
VU2 = {}
for i, n in enumerate(["vadda", "vsuba", "vmadda", "vmsuba"]):
    for b in range(4):
        VU2[i * 4 + b] = n + "bc"
for b in range(4):
    VU2[24 + b] = "vmulabc"
VU2.update({16: "vitof0", 17: "vitof4", 18: "vitof12", 19: "vitof15", 20: "vftoi0", 21: "vftoi4",
            22: "vftoi12", 23: "vftoi15", 28: "vmulaq", 29: "vabs", 30: "vmulai", 31: "vclipw",
            32: "vaddaq", 33: "vmaddaq", 34: "vaddai", 35: "vmaddai", 36: "vsubaq", 37: "vmsubaq",
            38: "vsubai", 39: "vmsubai", 40: "vadda", 41: "vmadda", 42: "vmula", 44: "vsuba",
            45: "vmsuba", 46: "vopmula", 47: "vnop", 48: "vmove", 49: "vmr32", 52: "vlqi",
            53: "vsqi", 54: "vlqd", 55: "vsqd", 56: "vdiv", 57: "vsqrt", 58: "vrsqrt", 59: "vwaitq",
            60: "vmtir", 61: "vmfir", 62: "vilwr", 63: "viswr", 64: "vrnext", 65: "vrget",
            66: "vrinit", 67: "vrxor"})


def decode(w):
    opc = w >> 26
    rs, rt, rd, sa, fn = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, w & 63
    i = Insn(w, "unknown", rs, rt, rd, sa, _s16(w & 0xffff), w & 0xffff, w & 0x3ffffff)
    if opc == 0:
        i.op = SPECIAL.get(fn, "unknown")
    elif opc == 1:
        i.op = REGIMM.get(rt, "unknown")
    elif opc == 28:
        if fn == 8:
            i.op = MMI0.get(sa, "unknown")
        elif fn == 40:
            i.op = MMI1.get(sa, "unknown")
        elif fn == 9:
            i.op = MMI2.get(sa, "unknown")
        elif fn == 41:
            i.op = MMI3.get(sa, "unknown")
        else:
            i.op = MMI.get(fn, "unknown")
    elif opc == 16:                                   # COP0
        if rs == 0:
            i.op = "mfc0"
        elif rs == 4:
            i.op = "mtc0"
        elif rs == 8:
            i.op = ["bc0f", "bc0t", "bc0fl", "bc0tl"][rt] if rt < 4 else "unknown"
        elif rs == 16:
            i.op = {1: "tlbr", 2: "tlbwi", 6: "tlbwr", 8: "tlbp", 24: "eret", 56: "ei",
                    57: "di"}.get(fn, "cop0")
        else:
            i.op = "cop0"
    elif opc == 17:                                   # COP1
        i.ft, i.fs, i.fd = rt, rd, sa
        if rs == 0:
            i.op = "mfc1"
        elif rs == 2:
            i.op = "cfc1"
        elif rs == 4:
            i.op = "mtc1"
        elif rs == 6:
            i.op = "ctc1"
        elif rs == 8:
            i.op = ["bc1f", "bc1t", "bc1fl", "bc1tl"][rt] if rt < 4 else "unknown"
        elif rs == 16:
            i.op = COP1_S.get(fn, "cop1")
        elif rs == 20 and fn == 32:
            i.op = "cvt.s.w"
        else:
            i.op = "cop1"
    elif opc == 18:                                   # COP2 (VU0 macro mode)
        i.ft, i.fs, i.fd = rt, rd, sa
        i.dest = (w >> 21) & 15
        i.bc = w & 3
        if w & (1 << 25):
            if fn < 60:
                i.op = VU1.get(fn, "unknown")
            else:
                i.op = VU2.get((sa << 2) | (fn & 3), "unknown")
            if i.op in ("vdiv", "vsqrt", "vrsqrt"):
                i.extra["fsf"] = (w >> 21) & 3
                i.extra["ftf"] = (w >> 23) & 3
            if i.op in ("viaddi",):
                i.extra["imm5"] = sa - 32 if sa & 16 else sa
            if i.op in ("vcallms", "vcallmsr"):
                i.extra["imm15"] = (w >> 6) & 0x7fff
        elif rs == 1:
            i.op = "qmfc2"
        elif rs == 2:
            i.op = "cfc2"
        elif rs == 5:
            i.op = "qmtc2"
        elif rs == 6:
            i.op = "ctc2"
        elif rs == 8:
            i.op = ["bc2f", "bc2t", "bc2fl", "bc2tl"][rt] if rt < 4 else "unknown"
        else:
            i.op = "unknown"
    else:
        i.op = PRIMARY.get(opc, "unknown")
    return i


BRANCHES = {"beq", "bne", "blez", "bgtz", "beql", "bnel", "blezl", "bgtzl", "bltz", "bgez",
            "bltzl", "bgezl", "bltzal", "bgezal", "bltzall", "bgezall", "bc1f", "bc1t", "bc1fl",
            "bc1tl", "bc0f", "bc0t", "bc0fl", "bc0tl", "bc2f", "bc2t", "bc2fl", "bc2tl"}
LIKELY = {"beql", "bnel", "blezl", "bgtzl", "bltzl", "bgezl", "bltzall", "bgezall", "bc1fl",
          "bc1tl", "bc0fl", "bc0tl", "bc2fl", "bc2tl"}
JUMPS = {"j", "jal", "jr", "jalr"}


def has_delay_slot(op):
    return op in BRANCHES or op in JUMPS
