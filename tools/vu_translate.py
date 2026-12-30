# VU1 microprogram translator: vu/img_*.bin + vu/entries.txt -> out/vu1_gen.c
#
# Each recorded (code image, entry) becomes one C function. The pipeline timing that runtime/vu.c models
# at run time (VF stalls, 4-cycle MAC/status/clip latency, Q/P latencies, the branch VI-delay quirk) is
# simulated here instead, so the generated code only does the arithmetic plus a few assignments placed at the
# points where results become visible. Blocks are specialised per pipeline state on entry ("variants").
# The semantics mirror runtime/vu.c exactly; CON_VUCHECK=1 compares both at run time.
#
# Usage: python -I tools/vu_translate.py [vu-dir] [out/vu1_gen.c]
import re, sys, os, struct, collections

VUDIR = sys.argv[1] if len(sys.argv) > 1 else 'vu'
OUT = sys.argv[2] if len(sys.argv) > 2 else 'out/vu1_gen.c'
UNIT = sys.argv[3] if len(sys.argv) > 3 else 'vu1'   # vu1, or vu0: 4 KB data memory, no XGKICK, its own program table
FMAC_LAT = 4
MAXVAR = 24            # variants per pc before giving up (bail to the interpreter)

def s11(x): x &= 0x7ff; return x - 0x800 if x & 0x400 else x
def u2f_lit(u):
    return f'U2F(0x{u:08x}u)'

def DOF(d, i): return d & (8 >> i)

# ---------------------------------------------------------------- need(): cycle when sources are ready
def rdy(vr, reg, fields):
    if reg == 0: return 0
    m = 0
    for i in range(4):
        if fields & (8 >> i): m = max(m, vr.get((reg, i), 0))
    return m

def need(vr, hi, lo):
    dest = (hi >> 21) & 15; ft = (hi >> 16) & 31; fs = (hi >> 11) & 31; op = hi & 63; bc = hi & 3
    if op < 0x3c:
        if op < 0x1c: m = max(rdy(vr, fs, dest), rdy(vr, ft, 8 >> bc))
        elif op < 0x28: m = rdy(vr, fs, dest)
        elif op == 0x2e: m = max(rdy(vr, fs, 14), rdy(vr, ft, 14))
        else: m = max(rdy(vr, fs, dest), rdy(vr, ft, dest))
    else:
        x = ((hi >> 4) & 0x7c) | (hi & 3)
        if x < 0x10 or (0x18 <= x < 0x1c): m = max(rdy(vr, fs, dest), rdy(vr, ft, 8 >> (x & 3)))
        elif x < 0x18 or x in (0x1d, 0x1c, 0x1e) or (0x20 <= x <= 0x27): m = rdy(vr, fs, dest)
        elif x == 0x1f: m = max(rdy(vr, fs, 14), rdy(vr, ft, 1))
        elif x == 0x2e: m = max(rdy(vr, fs, 14), rdy(vr, ft, 14))
        elif x == 0x2f: m = 0
        else: m = max(rdy(vr, fs, dest), rdy(vr, ft, dest))
    if hi & 0x80000000: return m
    ld = (lo >> 21) & 15; it = (lo >> 16) & 31; is_ = (lo >> 11) & 31
    fsf = 8 >> ((lo >> 21) & 3); ftf = 8 >> ((lo >> 23) & 3)
    if lo >> 31:
        if (lo & 63) < 0x3c: return m
        x = ((lo >> 4) & 0x7c) | (lo & 3)
        l = 0
        if x in (0x30, 0x31): l = rdy(vr, is_, 15)
        elif x in (0x35, 0x37): l = rdy(vr, is_, ld)
        elif x in (0x38, 0x3a): l = max(rdy(vr, is_, fsf), rdy(vr, it, ftf))
        elif x == 0x39: l = rdy(vr, it, ftf)
        elif x in (0x3c, 0x42, 0x43, 0x78, 0x79, 0x7a, 0x7c, 0x7d, 0x7e): l = rdy(vr, is_, fsf)
        elif x in (0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76): l = rdy(vr, is_, 15)
        return max(m, l)
    if (lo >> 25) == 0x01: return max(m, rdy(vr, is_, ld))
    return m

def vi_written(lo):
    it = (lo >> 16) & 15; is_ = (lo >> 11) & 15; id_ = (lo >> 6) & 15
    if lo >> 31:
        op = lo & 63
        if op in (0x30, 0x31, 0x34, 0x35): return id_, 0
        if op == 0x32: return it, 0
        if op < 0x3c: return -1, 0
        x = ((lo >> 4) & 0x7c) | (lo & 3)
        if x in (0x34, 0x36): return is_, 0
        if x in (0x35, 0x37): return it, 0
        if x in (0x3c, 0x3e, 0x68, 0x69): return it, 0
        return -1, 0
    o = lo >> 25
    if o in (0x04, 0x08, 0x09, 0x21, 0x25): return it, 0
    if o in (0x10, 0x12, 0x13): return 1, 1
    if o in (0x14, 0x16, 0x17, 0x18, 0x1a, 0x1b, 0x1c): return it, 1
    return -1, 0

# ---------------------------------------------------------------- upper: C code computing u0..u3
class Up:
    pass

def upper(hi):
    u = Up()
    dest = (hi >> 21) & 15; ft = (hi >> 16) & 31; fs = (hi >> 11) & 31; fd = (hi >> 6) & 31; bc = hi & 3
    op = hi & 63
    u.reg = -1; u.to_acc = 0; u.flags = 1; u.dest = dest; u.has_clip = 0; u.code = []; u.nop = False
    S = lambda i: f'CI(VF[{fs}].f[{i}])'      # operands: exponent-255 bits are +-huge to the VU, not Inf/NaN
    T = lambda i: f'CI(VF[{ft}].f[{i}])'
    A = lambda i: f'ACC.f[{i}]'
    kind = None; b = None
    def bsrc(src):
        if src == 'bc': f = lambda i: T(bc); f.bc = True; return f
        if src == 'q': return lambda i: 'Q'
        if src == 'i': return lambda i: 'CI(I)'
        return T
    if op < 0x3c:
        u.reg = fd
        if op < 0x1c: b = bsrc('bc'); kind = op >> 2
        else:
            tab = {0x1c: ('q', 6), 0x1d: ('i', 4), 0x1e: ('i', 6), 0x1f: ('i', 5), 0x20: ('q', 0), 0x21: ('q', 2),
                   0x22: ('i', 0), 0x23: ('i', 2), 0x24: ('q', 1), 0x25: ('q', 3), 0x26: ('i', 1), 0x27: ('i', 3),
                   0x28: ('t', 0), 0x29: ('t', 2), 0x2a: ('t', 6), 0x2b: ('t', 4), 0x2c: ('t', 1), 0x2d: ('t', 3), 0x2f: ('t', 5)}
            if op == 0x2e:   # OPMSUB
                u.code = [f'u0 = CL({A(0)} - {S(1)} * {T(2)});', f'u1 = CL({A(1)} - {S(2)} * {T(0)});', f'u2 = CL({A(2)} - {S(0)} * {T(1)});']
                u.dest = 14; return u
            if op not in tab: u.reg = -1; u.flags = 0; u.nop = True; return u
            src, kind = tab[op]; b = bsrc(src)
    else:
        x = ((hi >> 4) & 0x7c) | (hi & 3)
        u.to_acc = 1
        if x < 0x10: b = bsrc('bc'); kind = x >> 2
        elif 0x18 <= x < 0x1c: b = bsrc('bc'); kind = 6
        elif x in (0x10, 0x11, 0x12, 0x13):
            sc = ['1.0f', '(1.0f / 16)', '(1.0f / 4096)', '(1.0f / 32768)'][x & 3]
            u.to_acc = 0; u.reg = ft; u.flags = 0
            if sum(DOF(dest, i) for i in range(4)) >= 2: u.code = [f'uv = VITOF(VF[{fs}].f, {sc});']; u.vec = True; return u
            u.code = [f'u{i} = (float)VF[{fs}].s[{i}] * {sc};' for i in range(4) if DOF(dest, i)]
            return u
        elif x in (0x14, 0x15, 0x16, 0x17):
            sc = ['1.0f', '16.0f', '4096.0f', '32768.0f'][x & 3]
            u.to_acc = 0; u.reg = ft; u.flags = 0
            if sum(DOF(dest, i) for i in range(4)) >= 2: u.code = [f'uv = VFTOI(VLDI(VF[{fs}].f), {sc});']; u.vec = True; return u
            u.code = [f'u{i} = FTOI({S(i)}, {sc});' for i in range(4) if DOF(dest, i)]
            return u
        elif x == 0x1d:
            u.code = [f'u{i} = fabsf({S(i)});' for i in range(4) if DOF(dest, i)]
            u.to_acc = 0; u.reg = ft; u.flags = 0; return u
        elif x == 0x1f:
            u.code = [f'{{ float w = fabsf({T(3)}); uc = 0; if ({S(0)} > w) uc |= 1; if ({S(0)} < -w) uc |= 2; if ({S(1)} > w) uc |= 4; '
                      f'if ({S(1)} < -w) uc |= 8; if ({S(2)} > w) uc |= 16; if ({S(2)} < -w) uc |= 32; }}']
            u.has_clip = 1; u.to_acc = 0; u.reg = -1; return u
        elif x == 0x2e:   # OPMULA
            u.code = [f'u0 = CL({S(1)} * {T(2)});', f'u1 = CL({S(2)} * {T(0)});', f'u2 = CL({S(0)} * {T(1)});']
            u.dest = 14; return u
        else:
            tab = {0x1c: ('q', 6), 0x1e: ('i', 6), 0x20: ('q', 0), 0x21: ('q', 2), 0x22: ('i', 0), 0x23: ('i', 2), 0x24: ('q', 1),
                   0x25: ('q', 3), 0x26: ('i', 1), 0x27: ('i', 3), 0x28: ('t', 0), 0x29: ('t', 2), 0x2a: ('t', 6), 0x2c: ('t', 1), 0x2d: ('t', 3)}
            if x not in tab: u.to_acc = 0; u.reg = -1; u.flags = 0; u.nop = True; return u
            src, kind = tab[x]; b = bsrc(src)
    lanes = [i for i in range(4) if DOF(u.dest, i)]
    if len(lanes) >= 2:          # 4 lanes at once (one NEON op and one clamp on the Vita), then the fields it writes
        if b is T: bv = f'VLDI(VF[{ft}].f)'
        elif getattr(b, 'bc', False): bv = f'VBC(VF[{ft}].f, {bc})'   # broadcast field: clamp as a vector
        else: bv = f'VDUP({b(0)})'
        av = f'VLDI(VF[{fs}].f)'
        e = [f'V_ADD({av}, {bv})', f'V_SUB({av}, {bv})', f'V_MADD(VLD(ACC.f), {av}, {bv})', f'V_MSUB(VLD(ACC.f), {av}, {bv})',
             f'V_MAX({av}, {bv})', f'V_MIN({av}, {bv})', f'V_MUL({av}, {bv})'][kind]
        u.code.append(f'uv = {e};')       # stays in a NEON register; committed by one (masked) store
        u.vec = True
        if kind in (4, 5): u.flags = 0
        return u
    for i in range(4):
        if not DOF(u.dest, i): continue
        a, c = S(i), b(i)
        e = [f'{a} + {c}', f'{a} - {c}', f'{A(i)} + {a} * {c}', f'{A(i)} - {a} * {c}',
             f'({a} > {c} ? {a} : {c})', f'({a} < {c} ? {a} : {c})', f'{a} * {c}'][kind]
        u.code.append(f'u{i} = CL({e});')
    if kind in (4, 5): u.flags = 0
    return u

# ---------------------------------------------------------------- lower
def lower(lo, pc, mask, emit, subst):
    """Emits C for one lower instruction. Returns ('none'|'branch'|'cbranch'|'jump', target, wr_vf, q/p issue info).
       subst: {vi register: C expression} for the branch VI-delay quirk."""
    dest = (lo >> 21) & 15; it = (lo >> 16) & 31; is_ = (lo >> 11) & 31; id_ = (lo >> 6) & 31
    fsf = (lo >> 21) & 3; ftf = (lo >> 23) & 3
    imm11 = s11(lo)
    VI = lambda r: subst.get(r & 15, f'VI[{r & 15}]') if (r & 15) else '0'
    Sf = lambda i: f'VF[{is_}].f[{i}]'
    Tf = lambda i: f'VF[{it}].f[{i}]'
    Mf = lambda i: f'CI(VF[{is_}].f[{i}])'   # math operands (DIV, SQRT, EFU): exponent 255 as +-max
    Nf = lambda i: f'CI(VF[{it}].f[{i}])'
    res = {'kind': 'none', 'tgt': None, 'wv': -1, 'q': None, 'p': None, 'waitq': False, 'waitp': False}
    def setvi(r, expr):
        if r & 15: emit(f'VI[{r & 15}] = (uint16_t)({expr});')
    def ldvf(r, addr):
        if r and dest == 15:
            emit(f'VST(VF[{r}].f, VLD((const float *)MEM({addr})));'); res['wv'] = r; return
        if r:
            mk = ', '.join(str(int(bool(DOF(dest, i)))) for i in range(4))
            emit(f'VLQM(VF[{r}].f, (const float *)MEM({addr}), {mk});')
            res['wv'] = r
    def stvf(r, addr):
        if dest == 15: emit(f'VST((float *)MEM({addr}), VLD(VF[{r}].f));'); return
        mk = ', '.join(str(int(bool(DOF(dest, i)))) for i in range(4))
        emit(f'VLQM((float *)MEM({addr}), VF[{r}].f, {mk});')
    def tgt_rel(): return (pc + 8 + imm11 * 8) & mask
    if lo >> 31:
        op = lo & 63
        if op == 0x30: setvi(id_, f'{VI(is_)} + {VI(it)}'); return res
        if op == 0x31: setvi(id_, f'{VI(is_)} - {VI(it)}'); return res
        if op == 0x32:
            imm5 = id_ - 32 if id_ & 16 else id_
            setvi(it, f'{VI(is_)} + ({imm5})'); return res
        if op == 0x34: setvi(id_, f'{VI(is_)} & {VI(it)}'); return res
        if op == 0x35: setvi(id_, f'{VI(is_)} | {VI(it)}'); return res
        if op < 0x3c: return res
        x = ((lo >> 4) & 0x7c) | (lo & 3)
        if x == 0x30:
            if it: emit('{ float t[4] = {' + ', '.join(Sf(i) for i in range(4)) + '};' + ''.join(f' VF[{it}].f[{i}] = t[{i}];' for i in range(4) if DOF(dest, i)) + ' }'); res['wv'] = it
            return res
        if x == 0x31:
            if it: emit('{ float t[4] = {' + ', '.join(Sf(i) for i in (1, 2, 3, 0)) + '};' + ''.join(f' VF[{it}].f[{i}] = t[{i}];' for i in range(4) if DOF(dest, i)) + ' }'); res['wv'] = it
            return res
        if x in (0x34, 0x36):
            r = is_ & 15
            if x == 0x36 and r: emit(f'VI[{r}]--;')
            ldvf(it, f'VI[{r}]' if r else '0')
            if x == 0x34 and r: emit(f'VI[{r}]++;')
            return res
        if x in (0x35, 0x37):
            r = it & 15
            if x == 0x37 and r: emit(f'VI[{r}]--;')
            stvf(is_, f'VI[{r}]' if r else '0')
            if x == 0x35 and r: emit(f'VI[{r}]++;')
            return res
        if x == 0x38:
            emit(f'{{ float a = {Mf(fsf)}, b = {Nf(ftf)}; ST &= ~0x30u; if (b == 0) {{ ST |= (a == 0) ? 0x410 : 0x820; qv = U2F(((F2U(a) ^ F2U(b)) & 0x80000000u) | 0x7f7fffffu); }} else qv = CL(a / b); }}')
            res['q'] = 7; return res
        if x == 0x39:
            emit(f'{{ float b = {Nf(ftf)}; ST &= ~0x30u; if (b < 0) ST |= 0x410; qv = sqrtf(fabsf(b)); }}')
            res['q'] = 7; return res
        if x == 0x3a:
            emit(f'{{ float a = {Mf(fsf)}, b = {Nf(ftf)}; ST &= ~0x30u; if (b == 0) {{ ST |= 0x820; qv = U2F((F2U(a) & 0x80000000u) | 0x7f7fffffu); }} else {{ if (b < 0) ST |= 0x410; qv = CL(a / sqrtf(fabsf(b))); }} }}')
            res['q'] = 13; return res
        if x == 0x3b: res['waitq'] = True; return res
        if x == 0x3c: setvi(it, f'F2U({Sf(fsf)})'); return res
        if x == 0x3d:
            if it: emit(f'{{ int32_t s = (int16_t){VI(is_)};' + ''.join(f' VF[{it}].s[{i}] = s;' for i in range(4) if DOF(dest, i)) + ' }'); res['wv'] = it
            return res
        if x == 0x3e:
            for i in range(4):
                if DOF(dest, i):
                    if it & 15: emit(f'VI[{it & 15}] = (uint16_t)((const uint32_t *)MEM({VI(is_)}))[{i}];')
                    break
            return res
        if x == 0x3f:
            emit(f'{{ uint32_t *m = (uint32_t *)MEM({VI(is_)}); uint32_t w = {VI(it)};' + ''.join(f' m[{i}] = w;' for i in range(4) if DOF(dest, i)) + ' }')
            return res
        if x in (0x40, 0x41):
            if x == 0x40: emit('R = RNEXT(R);')
            if it: emit('{' + ''.join(f' VF[{it}].u[{i}] = R;' for i in range(4) if DOF(dest, i)) + ' }'); res['wv'] = it
            return res
        if x == 0x42: emit(f'R = 0x3f800000u | (F2U({Sf(fsf)}) & 0x7fffff);'); return res
        if x == 0x43: emit(f'R = 0x3f800000u | ((R ^ F2U({Sf(fsf)})) & 0x7fffff);'); return res
        if x == 0x64:
            if it: emit('{' + ''.join(f' VF[{it}].f[{i}] = P;' for i in range(4) if DOF(dest, i)) + ' }'); res['wv'] = it
            return res
        if x == 0x68: setvi(it, 'V->top'); return res
        if x == 0x69: setvi(it, 'V->itop'); return res
        if x == 0x6c:
            if UNIT == 'vu1': emit(f'FLUSH_OUT(); gif_path1({VI(is_)});')
            return res
        sq3 = f'({Mf(0)} * {Mf(0)} + {Mf(1)} * {Mf(1)} + {Mf(2)} * {Mf(2)})'
        efu = {0x70: (sq3, 11), 0x71: (f'CL(1.0f / {sq3})', 18), 0x72: (f'sqrtf{sq3}', 18), 0x73: (f'CL(1.0f / sqrtf{sq3})', 24),
               0x74: (f'atan2f({Mf(1)}, {Mf(0)})', 54), 0x75: (f'atan2f({Mf(2)}, {Mf(0)})', 54),
               0x76: (f'({Mf(0)} + {Mf(1)} + {Mf(2)} + {Mf(3)})', 12), 0x78: (f'sqrtf(fabsf({Mf(fsf)}))', 12),
               0x79: (f'CL(1.0f / sqrtf(fabsf({Mf(fsf)})))', 18), 0x7a: (f'CL(1.0f / {Mf(fsf)})', 12),
               0x7c: (f'sinf({Mf(fsf)})', 29), 0x7d: (f'atanf({Mf(fsf)})', 54), 0x7e: (f'expf(-{Mf(fsf)})', 44)}
        if x in efu:
            e, lat = efu[x]; emit(f'pv = {e};'); res['p'] = lat; return res
        if x == 0x7b: res['waitp'] = True; return res
        return res
    op = lo >> 25
    imm12 = ((lo >> 10) & 0x800) | (lo & 0x7ff); imm24 = lo & 0xffffff; imm15 = (lo & 0x7ff) | (((lo >> 21) & 15) << 11)
    base = lambda r: f'{VI(r)} + ({imm11})'
    if op == 0x00: ldvf(it, base(is_)); return res
    if op == 0x01: stvf(is_, base(it)); return res
    if op == 0x04:
        for i in range(4):
            if DOF(dest, i):
                if it & 15: emit(f'VI[{it & 15}] = (uint16_t)((const uint32_t *)MEM({base(is_)}))[{i}];')
                break
        return res
    if op == 0x05:
        emit(f'{{ uint32_t *m = (uint32_t *)MEM({base(is_)}); uint32_t w = {VI(it)};' + ''.join(f' m[{i}] = w;' for i in range(4) if DOF(dest, i)) + ' }')
        return res
    if op == 0x08: setvi(it, f'{VI(is_)} + {imm15}'); return res
    if op == 0x09: setvi(it, f'{VI(is_)} - {imm15}'); return res
    if op == 0x10: emit(f'VI[1] = (CLIP & 0xffffff) == 0x{imm24:x};'); return res
    if op == 0x11: emit(f'CLIP = 0x{imm24:x};'); return res
    if op == 0x12: emit(f'VI[1] = (CLIP & 0x{imm24:x}) != 0;'); return res
    if op == 0x13: emit(f'VI[1] = ((CLIP | 0x{imm24:x}) & 0xffffff) == 0xffffff;'); return res
    if op == 0x14: setvi(it, f'(ST & 0xfff) == 0x{imm12:x}'); return res
    if op == 0x15: emit(f'ST = (ST & 0x3f) | 0x{imm12 & 0xfc0:x};'); return res
    if op == 0x16: setvi(it, f'ST & 0x{imm12:x}'); return res
    if op == 0x17: setvi(it, f'((ST | 0x{imm12:x}) & 0xfff) == 0xfff'); return res
    if op == 0x18: setvi(it, f'(MAC & 0xffff) == {VI(is_)}'); return res
    if op == 0x1a: setvi(it, f'MAC & {VI(is_)}'); return res
    if op == 0x1b: setvi(it, f'((MAC | {VI(is_)}) & 0xffff) == 0xffff'); return res
    if op == 0x1c: setvi(it, 'CLIP & 0xfff'); return res
    if op == 0x20: res['kind'] = 'branch'; res['tgt'] = tgt_rel(); return res
    if op == 0x21:
        res['kind'] = 'branch'; res['tgt'] = tgt_rel(); setvi(it, str(((pc + 16) // 8) & 0xffff)); return res
    if op in (0x24, 0x25):
        emit(f'jt = ({VI(is_)} * 8u) & 0x{mask:x};')
        if op == 0x25: setvi(it, str(((pc + 16) // 8) & 0xffff))
        res['kind'] = 'jump'; return res
    conds = {0x28: f'{VI(it)} == {VI(is_)}', 0x29: f'{VI(it)} != {VI(is_)}', 0x2c: f'(int16_t){VI(is_)} < 0',
             0x2d: f'(int16_t){VI(is_)} > 0', 0x2e: f'(int16_t){VI(is_)} <= 0', 0x2f: f'(int16_t){VI(is_)} >= 0'}
    if op in conds:
        emit(f'bt = {conds[op]};'); res['kind'] = 'cbranch'; res['tgt'] = tgt_rel(); return res
    return res

# ---------------------------------------------------------------- per-program generation
class State:
    """Pipeline state relative to the current cycle (0 = now)."""
    def __init__(s):
        s.vr = {}          # (reg, field) -> cycle ready
        s.fq = []          # [at, kind, slot]  kind 0 = mac/status, 1 = clip
        s.q = None         # cycle Q pending is visible, or None
        s.p = None
        s.hist = []        # [(reg, rf, cyc, hslot)] newest first, max 4
        s.cycle = 0
    def copy(s):
        n = State(); n.vr = dict(s.vr); n.fq = [list(e) for e in s.fq]; n.q = s.q; n.p = s.p; n.hist = list(s.hist); n.cycle = s.cycle
        return n
    def key(s):
        c = s.cycle
        vr = tuple(sorted((k, v - c) for k, v in s.vr.items() if v - c > 1))
        fq = tuple((max(0, a - c), k, sl) for a, k, sl in s.fq)
        q = None if s.q is None else max(0, s.q - c)
        p = None if s.p is None else max(0, s.p - c)
        return (vr, fq, q, p, tuple(s.hist))
    @staticmethod
    def from_key(k):
        s = State(); vr, fq, q, p, hist = k
        s.vr = dict(vr); s.fq = [list(e) for e in fq]; s.q = q; s.p = p; s.hist = list(hist); s.cycle = 0
        return s

class Prog:
    def __init__(self, code, entry, name):
        self.code = code; self.entry = entry; self.name = name; self.mask = len(code) - 1
        self.variants = {}       # (pc, stop, statekey) -> label
        self.order = []
        self.work = []
        self.out = []
        self.per_pc = collections.Counter()
        self.bails = 0
        self.jr_targets = sorted({(p + 16) & self.mask for p in range(0, len(code), 8)
                                  if self.is_link(p)})
        self.unsupported = collections.Counter()
    def words(self, pc):
        lo, hi = struct.unpack_from('<II', self.code, pc & self.mask)
        return lo, hi
    def is_link(self, pc):
        lo, hi = self.words(pc)
        if hi & 0x80000000: return False
        return (lo >> 31) == 0 and ((lo >> 25) == 0x21 or (lo >> 25) == 0x25)
    def label(self, pc, stop, st):
        k = (pc & self.mask, stop, st.key())
        if k not in self.variants:
            self.per_pc[pc & self.mask] += 1
            if self.per_pc[pc & self.mask] > MAXVAR:
                return None
            lab = f'L{pc & self.mask:04x}_{len(self.variants)}'
            self.variants[k] = lab
            self.work.append(k)
        return self.variants[k]
    def goto(self, pc, stop, st, emit):
        lab = self.label(pc, stop, st)
        if lab is None:
            self.bail(pc, st, emit, 'too many variants'); return
        emit(f'goto {lab};')
    def commit_all(self, st, emit):
        for a, k, sl in st.fq: self.fq_commit(k, sl, emit)
        st.fq = []
        if st.q is not None: emit('Q = QP;'); st.q = None
        if st.p is not None: emit('P = PP;'); st.p = None
    def bail(self, pc, st, emit, why):
        self.bails += 1
        self.unsupported[why] += 1
        st = st.copy(); self.commit_all(st, emit)
        emit(f'BAIL({pc if isinstance(pc, str) else hex(pc & self.mask)}); /* {why} */')
    def fq_commit(self, kind, slot, emit):
        if kind == 0: emit(f'MAC = FM{slot}; ST = (ST & 0xff0) | FS{slot} | (FS{slot} << 6);')
        else: emit(f'CLIP = ((CLIP << 6) | FC{slot}) & 0xffffff;')
    def fq_push(self, st, kind, emit_fill):
        if len(st.fq) == 16: st.fq.pop(0)
        used = {sl for _, _, sl in st.fq}
        slot = next(i for i in range(17) if i not in used)
        st.fq.append([st.cycle + FMAC_LAT, kind, slot])
        emit_fill(slot)
    def gen_variant(self, k):
        pc, stop, skey = k
        st = State.from_key(skey)
        lab = self.variants[k]
        out = self.out
        out.append(f'{lab}:;')
        emit = lambda s: out.append('    ' + s)
        pending = None          # ('branch', tgt) | ('cbranch', tgt, fall) | ('jump',)
        for n in range(100000):
            lo, hi = self.words(pc)
            r = need(st.vr, hi, lo)
            c = st.cycle + 1
            stall = r - c if r > c else 0
            st.cycle = max(r, c)
            if st.q is not None and st.cycle >= st.q: emit('Q = QP;'); st.q = None
            if st.p is not None and st.cycle >= st.p: emit('P = PP;'); st.p = None
            while st.fq and st.fq[0][0] <= st.cycle:
                a, kk, sl = st.fq.pop(0); self.fq_commit(kk, sl, emit)
            u = upper(hi)
            emit(f'/* {pc:04x} */ {{')
            for line in u.code: emit('    ' + line)
            res = {'kind': 'none', 'wv': -1, 'q': None, 'p': None, 'waitq': False, 'waitp': False}
            body = []
            em2 = lambda s: body.append('    ' + s)
            w, rf = (-1, 0) if hi & 0x80000000 else vi_written(lo)
            hslot = -1
            if hi & 0x80000000:
                em2(f'I = {u2f_lit(lo)};')
            else:
                subst = {}
                op = lo >> 25
                if not (lo >> 31) and 0x28 <= op <= 0x2f and op not in (0x2a, 0x2b) and not stall and st.hist:
                    srcs = [(lo >> 11) & 15, ((lo >> 16) & 15) if op in (0x28, 0x29) else 0]
                    for R in srcs:
                        if not R: continue
                        j = -1; cyc = 0
                        for i in range(min(4, len(st.hist))):
                            if cyc >= 4: break
                            h = st.hist[i]
                            if h[0] == R:
                                if h[1]: break
                                j = i
                            elif i == 0: break
                            cyc += h[2]
                        if j >= 0: subst[R] = f'HV{st.hist[j][3]}'
                if w > 0:
                    used = {h[3] for h in st.hist[:3]}
                    hslot = next(i for i in range(5) if i not in used)
                    em2(f'HV{hslot} = VI[{w}];')
                res = lower(lo, pc, self.mask, em2, subst)
                # Q / P issue (may stall: the cycle moves before the results are queued)
                if res['q'] is not None:
                    if st.q is not None:
                        st.cycle = max(st.cycle, st.q); em2('Q = QP;')
                    em2('QP = qv;'); st.q = st.cycle + res['q']
                if res['p'] is not None:
                    if st.p is not None:
                        st.cycle = max(st.cycle, st.p); em2('P = PP;')
                    em2('PP = pv;'); st.p = st.cycle + res['p']
                if res['waitq'] and st.q is not None:
                    st.cycle = max(st.cycle, st.q); em2('Q = QP;'); st.q = None
                if res['waitp'] and st.p is not None:
                    st.cycle = max(st.cycle, st.p); em2('P = PP;'); st.p = None
            out.extend(body)
            st.hist.insert(0, (w, rf if w >= 0 else 0, stall + 1, hslot if w > 0 else -1))
            del st.hist[4:]
            # commit upper
            if u.has_clip:
                self.fq_push(st, 1, lambda sl: emit(f'    FC{sl} = uc;'))
            elif not u.nop and getattr(u, 'vec', False):
                d = u.dest; mk = ', '.join(str(int(bool(DOF(d, i)))) for i in range(4))
                if u.flags: emit('    VST(uq, uv);' + ''.join(f' u{i} = uq[{i}];' for i in range(4) if DOF(d, i)))
                if u.to_acc: emit(f'    VSTM(ACC.f, uv, {mk});')
                elif u.reg > 0:
                    emit(f'    VSTM(VF[{u.reg}].f, uv, {mk});')
                    for i in range(4):
                        if DOF(d, i): st.vr[(u.reg, i)] = st.cycle + FMAC_LAT
                if u.flags:
                    def fill(sl, d=u.dest):
                        emit(f'    {{ uint32_t m = 0;' + ''.join(f' m |= FLAGBITS(u{i}, {3 - i});' for i in range(4) if DOF(d, i))
                             + f' FM{sl} = m; FS{sl} = STBITS(m); }}')
                    self.fq_push(st, 0, fill)
            elif not u.nop:
                if u.to_acc:
                    for i in range(4):
                        if DOF(u.dest, i): emit(f'    ACC.f[{i}] = u{i};')
                elif u.reg > 0:
                    for i in range(4):
                        if DOF(u.dest, i):
                            emit(f'    VF[{u.reg}].f[{i}] = u{i};'); st.vr[(u.reg, i)] = st.cycle + FMAC_LAT
                if u.flags:
                    def fill(sl, d=u.dest):
                        emit(f'    {{ uint32_t m = 0;' + ''.join(f' m |= FLAGBITS(u{i}, {3 - i});' for i in range(4) if DOF(d, i))
                             + f' FM{sl} = m; FS{sl} = STBITS(m); }}')
                    self.fq_push(st, 0, fill)
            if res['wv'] > 0:
                for i in range(4):
                    if DOF((lo >> 21) & 15, i): st.vr[(res['wv'], i)] = st.cycle + FMAC_LAT
            emit('}')
            # control flow, as vu_run does it
            if stop:
                emit(f'V->pc = 0x{(pc + 8) & self.mask:x};')
                self.commit_all(st, emit)
                emit('goto done;')
                return
            if hi & 0x40000000: stop = 1
            kind = res['kind']
            if pending is not None:
                if kind != 'none':
                    self.bail(pc, st, emit, 'branch in delay slot'); return
                if pending[0] == 'branch':
                    self.goto(pending[1], stop, st, emit); return
                if pending[0] == 'cbranch':
                    st2 = st.copy()
                    t_lab = self.label(pending[1], stop, st)
                    f_lab = self.label((pc + 8) & self.mask, stop, st2)
                    if t_lab is None or f_lab is None:
                        emit('if (bt) {');
                        if t_lab: emit(f'goto {t_lab};')
                        else: self.bail(pending[1], st, emit, 'too many variants')
                        emit('}')
                        if f_lab: emit(f'goto {f_lab};')
                        else: self.bail((pc + 8) & self.mask, st2, emit, 'too many variants')
                        return
                    emit(f'if (bt) goto {t_lab}; goto {f_lab};')
                    return
                if pending[0] == 'jump':
                    emit('switch (jt) {')
                    for t in self.jr_targets:
                        lab2 = self.label(t, stop, st)
                        if lab2: emit(f'case 0x{t:x}: goto {lab2};')
                    emit('}')
                    self.bail('jt', st, emit, 'unknown jump target')
                    return
            if kind != 'none':
                pending = (kind, res['tgt']) if kind != 'jump' else ('jump',)
            pc = (pc + 8) & self.mask
        raise RuntimeError('runaway')

    def generate(self):
        st = State()
        self.label(self.entry, 0, st)
        while self.work:
            k = self.work.pop(0)
            self.gen_variant(k)
        return self.out


RE_LABEL = re.compile(r'^\s*(L\w+):;\s*$')
RE_GOTO = re.compile(r'goto (\w+);')
RE_FILL = re.compile(r'FM(\d+) = m; FS\1 = STBITS')
RE_COMMIT = re.compile(r'^\s*MAC = FM(\d+); ST = \(ST & 0xff0\) \| FS\1 \| \(FS\1 << 6\);\s*$')
RE_DIFLAG = re.compile(r'^\s*(ST &= ~0x30u;|ST \|= .*|if \(b < 0\) ST \|= 0x410;)\s*$')
MACB, STB = 1 << 34, 1 << 35
def is_divflags(l):
    """DIV / SQRT / RSQRT: set the D / I bits (and their sticky copies) and keep the rest of ST; reads no other flag"""
    if 'ST &= ~0x30u;' not in l or re.search(r'\bMAC\b', l): return False
    t = l.replace('ST &= ~0x30u;', '')
    t = re.sub(r'\bST \|= ', '', t)
    return not re.search(r'\bST\b', t)

def cfg(body):
    """Successors of each generated line (as in drop_dead_flags) and whether the line leaves the program."""
    n = len(body)
    labels = {m.group(1): i for i, l in enumerate(body) for m in [RE_LABEL.match(l)] if m}
    succ, exits = [], []
    for i, l in enumerate(body):
        t = l.strip()
        ss = [labels[g] for g in RE_GOTO.findall(t) if g in labels]
        ex = 'goto done;' in t or 'BAIL(' in t
        if not (t.startswith('goto ') or re.search(r';\s*goto \w+;\s*$', t) or 'BAIL(' in t) and i + 1 < n: ss.append(i + 1)
        if re.match(r'^if .*\{$', t):
            d = 0
            for j in range(i, n):
                d += body[j].count('{') - body[j].count('}')
                if d == 0: ss.append(j + 1) if j + 1 < n else None; break
        succ.append(ss); exits.append(ex)
    return succ, exits

RE_VFW = re.compile(r'VF\[(\d+)\]\.([fsu])\[(\d)\]\s*=\s*([^;]*);')
RE_VSTM = re.compile(r'VSTM\(VF\[(\d+)\]\.f, uv, (\d), (\d), (\d), (\d)\)')
RE_VSTL = re.compile(r'VST\(VF\[(\d+)\]\.f,')
RE_VLQM = re.compile(r'VLQM\(VF\[(\d+)\]\.f, [^;]*, (\d), (\d), (\d), (\d)\);')
RE_UASG = re.compile(r'\bu(\d) = ([^;]*);')
RE_MOVE = re.compile(r'float t\[4\] = \{VF\[(\d+)\]\.f\[(\d)\], VF\[\1\]\.f\[(\d)\], VF\[\1\]\.f\[(\d)\], VF\[\1\]\.f\[(\d)\]\};')

def finite_operands(body):
    """Drop the exponent-255 clamp (VLDI / VBC / CI) on operands proven finite. Forward analysis over the generated
    lines, one bit per register field: set when the field holds a result of an upper op (clamped, so never
    exponent 255), an int -> float conversion, ABS or RGET; cleared by memory loads, MFIR, FTOI, MFP and any write
    the patterns below do not know. Meet over paths is AND. VF0 is the constant (0, 0, 0, 1)."""
    n = len(body)
    succ, _ = cfg(body)
    ALL = (1 << 128) - 1
    bit = lambda r, i: 1 << (r * 4 + i)
    ufin = {}                              # per line: finiteness of u0..u3 after the line (scanned in order below)
    def transfer(l, st, uf):
        uf = list(uf)
        for m in RE_UASG.finditer(l):
            i = int(m.group(1)); e = m.group(2).strip()
            uf[i] = not e.startswith('FTOI(')
        if re.search(r'\buv = ', l): uf[4] = 'VFTOI(' not in l
        mv = RE_MOVE.search(l)
        for m in RE_VSTM.finditer(l):
            r = int(m.group(1))
            for i in range(4):
                if m.group(2 + i) == '1': st = (st | bit(r, i)) if uf[4] else (st & ~bit(r, i))
        for m in RE_VSTL.finditer(l):
            r = int(m.group(1))
            for i in range(4): st &= ~bit(r, i)          # LQ: raw memory
        for m in RE_VLQM.finditer(l):                     # partial LQ: raw memory in the masked fields
            r = int(m.group(1))
            for i in range(4):
                if m.group(2 + i) == '1': st &= ~bit(r, i)
        for m in RE_VFW.finditer(l):
            r, kind, i, rhs = int(m.group(1)), m.group(2), int(m.group(3)), m.group(4).strip()
            ok = False
            if kind == 'f' and re.fullmatch(r'u\d', rhs): ok = uf[int(rhs[1])]
            elif kind == 'u' and rhs == 'R': ok = True    # RGET: 1.0 .. 2.0
            elif kind == 'f' and re.fullmatch(r't\[\d\]', rhs) and mv:
                src = int(mv.group(1)); lane = int(mv.group(2 + int(rhs[2])))
                ok = bool(st & bit(src, lane))            # MOVE / MR32 keep the source field's state
            st = (st | bit(r, i)) if ok else (st & ~bit(r, i))
        if 'memcpy(VF' in l: st = 0
        return st, uf
    entry = sum(bit(0, i) for i in range(4))
    IN = [None] * n; IN[0] = (entry, (True,) * 5)
    work = [0]
    while work:
        i = work.pop()
        st, uf = IN[i]
        ost, ouf = transfer(body[i], st, uf)
        for j in succ[i]:
            if IN[j] is None: IN[j] = (ost, tuple(ouf)); work.append(j)
            else:
                nst = IN[j][0] & ost; nuf = tuple(a and b for a, b in zip(IN[j][1], ouf))
                if (nst, nuf) != IN[j]: IN[j] = (nst, nuf); work.append(j)
    res = []
    for i, l in enumerate(body):
        if IN[i] is None: res.append(l); continue
        st = IN[i][0]
        fin = lambda r, i: bool(st & bit(r, i))
        l = re.sub(r'VLDI\(VF\[(\d+)\]\.f\)', lambda m: f'VLD(VF[{m.group(1)}].f)' if all(fin(int(m.group(1)), k) for k in range(4)) else m.group(0), l)
        l = re.sub(r'VBC\(VF\[(\d+)\]\.f, (\d)\)', lambda m: f'VBCF(VF[{m.group(1)}].f, {m.group(2)})' if fin(int(m.group(1)), int(m.group(2))) else m.group(0), l)
        l = re.sub(r'CI\(VF\[(\d+)\]\.f\[(\d)\]\)', lambda m: f'VF[{m.group(1)}].f[{m.group(2)}]' if fin(int(m.group(1)), int(m.group(2))) else m.group(0), l)
        res.append(l)
    return res

# programs whose results the PS2's clamps reach on the game's own data (CON_VUCHECK found end-state differences
# without them: the clipper, with depth-scale and behind-camera values around 1e18 and 1e25): every clamp kept
KEEP_CLAMPS = ('_00b8', '_00c0')
TRUSTMEM = bool(os.environ.get('VU_TRUSTMEM'))   # memory loads taken as far from +-max (only Q / I / P taint)
RE_VOP = re.compile(r'\buv = V_(ADD|SUB|MADD|MSUB|MUL)\((.*)\);')
RE_QIP = re.compile(r'\b(Q|QP|I|P|PP|qv)\b')
def unclamp(body):
    """Drop the overflow clamp of vector ADD / SUB / MUL / MADD / MSUB whose operands cannot hold a value derived
    from Q, I or P. A division by zero gives +-max in Q, and products of it overflow; the game's other values
    (geometry, matrices, colours, from memory or int -> float) stay far from the float range, so only results
    computed from Q / I / P can reach +-Inf. Forward analysis over the generated lines, one bit per register (32:
    ACC, 33: uv, 34..37: u0..u3) set when it may hold such a value; meet over paths is OR. Registers are taken as
    clean at entry. CON_VUCHECK compares the result with the interpreter. VU_CLAMPALL=1: keep every clamp."""
    if os.environ.get('VU_CLAMPALL'): return body
    n = len(body)
    succ, _ = cfg(body)
    ALL = (1 << 38) - 1
    written = set()
    for l in body:
        for m in RE_VFWRITE.finditer(l): written.add(int(m.group(1) or m.group(2)))
    def tainted(e, st):
        if RE_QIP.search(e): return True
        if not TRUSTMEM:
            for m in re.finditer(r'\b(?:VLDI|VBC|CI)\(VF\[(\d+)\]', e):      # may be raw memory with exponent 255 (+-max) ...
                if int(m.group(1)) in written: return True                 # ... unless the register is a read-only entry value
        if 'ACC.' in e and st >> 32 & 1: return True
        return any(st >> int(r) & 1 for r in re.findall(r'VF\[(\d+)\]', e)) or any(st >> (34 + int(u)) & 1 for u in re.findall(r'\bu(\d)\b', e))
    def transfer(l, st):
        if 'memcpy(VF' in l or 'memcpy(&VF' in l or 'memcpy(ACC' in l: return ALL
        mv = RE_MOVE.search(l)
        m = re.search(r'\buv = (.*?);', l)
        if m: st = st | (1 << 33) if tainted(m.group(1), st) and 'VITOF(' not in m.group(1) and 'VFTOI(' not in m.group(1) else st & ~(1 << 33)
        for m in RE_UASG.finditer(l):
            i = int(m.group(1)); st = st | (1 << (34 + i)) if tainted(m.group(2), st) else st & ~(1 << (34 + i))
        for m in re.finditer(r'VSTM\((VF\[(\d+)\]|ACC)\.f, uv, (\d), (\d), (\d), (\d)\)', l):
            r = 32 if m.group(1) == 'ACC' else int(m.group(2)); full = m.group(3, 4, 5, 6) == ('1', '1', '1', '1')
            if st >> 33 & 1: st |= 1 << r
            elif full: st &= ~(1 << r)
        for m in re.finditer(r'VST\((VF\[(\d+)\]|ACC)\.f, (.*?)\);', l):
            r = 32 if m.group(1) == 'ACC' else int(m.group(2))
            if m.group(3).strip() == 'uv': st = st | (1 << r) if st >> 33 & 1 else st & ~(1 << r)
            elif 'MEM(' in m.group(3): st &= ~(1 << r)
            else: st |= 1 << r
        for m in re.finditer(r'\b(VF\[(\d+)\]|ACC)\.([fsu])\[(\d)\]\s*=\s*([^;=]*);', l):
            r = 32 if m.group(1) == 'ACC' else int(m.group(2)); rhs = m.group(5).strip()
            if re.fullmatch(r't\[\d\]', rhs) and mv: t = st >> int(mv.group(1)) & 1
            elif m.group(3) != 'f': t = 0                 # MFIR / RGET / FTOI bits
            else: t = tainted(rhs, st)
            if t: st |= 1 << r
        return st
    IN = [None] * n; IN[0] = 0
    work = [0]
    while work:
        i = work.pop()
        o = transfer(body[i], IN[i])
        for j in succ[i]:
            if IN[j] is None: IN[j] = o; work.append(j)
            elif IN[j] | o != IN[j]: IN[j] |= o; work.append(j)
    res = []
    if os.environ.get('VU_TAINTLOG') and CURNAME.endswith(os.environ['VU_TAINTLOG']):
        for i, l in enumerate(body):
            m = RE_VOP.search(l)
            if m and IN[i] is not None and tainted(m.group(2), IN[i]):
                st = IN[i]; regs = [r for r in range(38) if st >> r & 1]
                print('TAINT', i, l.strip()[:70], 'in:', ','.join('ACC' if r == 32 else 'uv' if r == 33 else ('u%d' % (r - 34)) if r > 33 else 'VF%d' % r for r in regs), file=sys.stderr)
    for i, l in enumerate(body):
        m = RE_VOP.search(l)
        if m and IN[i] is not None and not tainted(m.group(2), IN[i]):
            l = l.replace(f'V_{m.group(1)}(', f'V_{m.group(1)}N(', 1)
        res.append(l)
    return res

# ---------------------------------------------------------------- magnitude bounds: overflow clamps that cannot fire
BMEM = int(os.environ.get('VU_BMEM', '16'))   # assumed bound on values from memory and entry registers: |x| < 2^BMEM
BINF = 1000
# the programs the bound analysis runs on: the costliest ones (the skinned / lit model renderer), checked with CON_VUCHECK.
# Not everywhere: 0060 multiplies matrices whose memory w components hold exponent-255 patterns (+-max), so its
# results do overflow (end-state differences in ACC / VF24 / VF25 when it ran on all programs)
BOUNDS_PROGS = ('_0210', '_0220', '_0230', '_0240')
RE_ANYOP = re.compile(r'\buv = (V_(?:ADD|SUB|MADD|MSUB|MUL|MAX|MIN)N?|VITOF)\((.*)\);')
RE_OPND = re.compile(r'(VLDI|VLD)\((VF\[(\d+)\]|ACC)\.f\)|(VBCF|VBC)\(VF\[(\d+)\]\.f, (\d)\)|VDUP\((Q|CI\(I\)|I)\)')
def bound_unclamp(body):
    """Drop the overflow clamp of vector ops whose result provably stays below 2^127. Forward analysis over the
    generated lines: per register field an exponent e with |x| < 2^e. Memory loads and the entry registers are
    taken as below 2^BMEM (VU_BMEM, the game's geometry, matrices and colours are far smaller); I as its constant;
    Q / P, integer bit patterns (MFIR) and anything not understood as unbounded. ADD / SUB: max + 1, MUL: sum,
    MADD / MSUB: max(acc, product) + 1, MAX / MIN: max; a clamped result is below 2^128. Loops: a field that keeps
    growing at a join is widened to unbounded. Meet over paths is max. VU_NOBOUNDS=1 turns it off."""
    n = len(body)
    succ, _ = cfg(body)
    NR = 33 * 4 + 4 + 4 + 1          # VF 0..31 and ACC (32) per field, uv lanes, u0..u3, I
    UV, U, IB = 33 * 4, 33 * 4 + 4, 33 * 4 + 8
    def reg(s): return 32 if s == 'ACC' else int(s[3:-1])
    def opnd(m, st):
        if m.group(1): r = reg(m.group(2)); return [st[r * 4 + i] for i in range(4)]
        if m.group(4): r = int(m.group(5)); k = int(m.group(6)); return [st[r * 4 + k]] * 4
        g = m.group(7)
        return [st[IB]] * 4 if 'I' in g else [BINF] * 4
    def ev(op, args, st):
        ops = [opnd(m, st) for m in RE_OPND.finditer(args)]
        base = op.rstrip('N') if op != 'VITOF' else op
        if op == 'VITOF':
            m = re.search(r',\s*\(?1\.0f\s*/\s*(\d+)\)?\)?$', args)
            sc = int(m.group(1)).bit_length() - 1 if m else 0
            return [32 - sc] * 4
        if base in ('V_ADD', 'V_SUB') and len(ops) == 2: return [max(a, b) + 1 for a, b in zip(*ops)]
        if base == 'V_MUL' and len(ops) == 2: return [a + b for a, b in zip(*ops)]
        if base in ('V_MADD', 'V_MSUB') and len(ops) == 3: return [max(c, a + b) + 1 for c, a, b in zip(*ops)]
        if base in ('V_MAX', 'V_MIN') and len(ops) == 2: return [max(a, b) for a, b in zip(*ops)]
        return [BINF] * 4
    def sc_ev(e, st):                                   # scalar: CL(a op b) of fields / CI(I)
        e = e.strip()
        m = re.fullmatch(r'CL\((.*)\)', e)
        if not m: return BINF
        terms = re.split(r'\s*([+*-])\s*', m.group(1))
        vals = []
        for t in terms[0::2]:
            t = t.strip(); mm = re.fullmatch(r'(?:CI\()?VF\[(\d+)\]\.f\[(\d)\]\)?', t)
            if mm: vals.append(st[int(mm.group(1)) * 4 + int(mm.group(2))]); continue
            if t in ('CI(I)', 'I'): vals.append(st[IB]); continue
            return BINF
        ops_ = terms[1::2]
        if len(vals) == 2 and ops_[0] in '+-': return min(max(vals) + 1, 128)
        if len(vals) == 2 and ops_[0] == '*': return min(vals[0] + vals[1], 128)
        if len(vals) == 1: return min(vals[0], 128)
        return BINF
    def cap(e, clamped): return min(e, 128) if clamped else min(e, BINF)
    def transfer(l, st):
        st = list(st)
        if 'memcpy(VF' in l or 'memcpy(&VF' in l or 'memcpy(ACC' in l: return [BINF] * NR
        handled = set()
        m = RE_ANYOP.search(l)
        if m:
            e = ev(m.group(1), m.group(2), st)
            clamped = not m.group(1).endswith('N') and m.group(1) not in ('VITOF', 'V_MAX', 'V_MIN')
            st[UV:UV + 4] = [cap(x, clamped) for x in e]
        elif re.search(r'\buv = ', l): st[UV:UV + 4] = [BINF] * 4
        for mm in RE_UASG.finditer(l): st[U + int(mm.group(1))] = sc_ev(mm.group(2), st)
        mi = re.search(r'\bI = U2F\(0x([0-9a-f]{8})u\)', l)
        if mi:
            u = int(mi.group(1), 16); ex = (u >> 23) & 255
            st[IB] = BINF if ex == 255 else ex - 126
        elif re.search(r'\bI = ', l): st[IB] = BINF
        for mm in re.finditer(r'VSTM\((VF\[(\d+)\]|ACC)\.f, uv, (\d), (\d), (\d), (\d)\)', l):
            r = reg(mm.group(1)); handled.add(r)
            for i in range(4):
                if mm.group(3 + i) == '1': st[r * 4 + i] = st[UV + i]
        for mm in re.finditer(r'VST\((VF\[(\d+)\]|ACC)\.f, (.*?)\);', l):
            r = reg(mm.group(1)); handled.add(r); src = mm.group(3).strip()
            ms = re.fullmatch(r'VLDI?\((VF\[(\d+)\]|ACC)\.f\)', src)
            if src == 'uv': v = st[UV:UV + 4]
            elif 'MEM(' in src: v = [BMEM] * 4
            elif ms: s_ = reg(ms.group(1)); v = st[s_ * 4:s_ * 4 + 4]
            else: v = [BINF] * 4
            st[r * 4:r * 4 + 4] = v
        for mm in re.finditer(r'VLQM\((VF\[(\d+)\]|ACC)\.f, [^;]*, (\d), (\d), (\d), (\d)\);', l):
            r = reg(mm.group(1)); handled.add(r)
            for i in range(4):
                if mm.group(3 + i) == '1': st[r * 4 + i] = BMEM
        mv = RE_MOVE.search(l)
        for mm in re.finditer(r'\b(VF\[(\d+)\]|ACC)\.([fsu])\[(\d)\]\s*=(?!=)\s*([^;]*);', l):
            r = reg(mm.group(1)); i = int(mm.group(4)); rhs = mm.group(5).strip(); handled.add(r)
            if mm.group(3) == 'f' and re.fullmatch(r'u\d', rhs): v = st[U + int(rhs[1])]
            elif mm.group(3) == 'f' and re.fullmatch(r't\[\d\]', rhs) and mv: v = st[int(mv.group(1)) * 4 + int(mv.group(2 + int(rhs[2])))]
            elif mm.group(3) == 'u' and rhs == 'R': v = 2
            else: v = BINF
            st[r * 4 + i] = v
        for mm in RE_VFWRITE.finditer(l):                 # any other register write: unbounded
            r = int(mm.group(1) or mm.group(2))
            if r not in handled: st[r * 4:r * 4 + 4] = [BINF] * 4
        if RE_ACCWRITE.search(l) and 32 not in handled: st[128:132] = [BINF] * 4
        st[0:4] = [0, 0, 0, 1]                            # VF0
        return st
    entry = [BMEM] * NR; entry[0:4] = [0, 0, 0, 1]; entry[IB] = BMEM
    IN = [None] * n; IN[0] = entry; grow = {}
    work = [0]
    while work:
        i = work.pop()
        o = transfer(body[i], IN[i])
        for j in succ[i]:
            if IN[j] is None: IN[j] = o; work.append(j); continue
            nv = [max(a, b) for a, b in zip(IN[j], o)]
            if nv != IN[j]:
                for k in range(NR):                       # a field still growing after many raises: a loop accumulates it
                    if nv[k] > IN[j][k]:
                        g = grow[j, k] = grow.get((j, k), 0) + 1
                        if g > 24: nv[k] = BINF
                IN[j] = nv; work.append(j)
    res = []; dropped = 0
    if os.environ.get('VU_BNDTRACE') and CURNAME.endswith(os.environ['VU_BNDLOG']):
        rr = [int(x) for x in os.environ['VU_BNDTRACE'].split(',')]
        for i, l in enumerate(body):
            if IN[i] is None: continue
            o = transfer(l, IN[i])
            for r in rr:
                if o[r * 4:r * 4 + 4] != IN[i][r * 4:r * 4 + 4]: print('TR', i, 'VF%d' % r, IN[i][r * 4:r * 4 + 4], '->', o[r * 4:r * 4 + 4], l.strip()[:90], file=sys.stderr)
    for i, l in enumerate(body):
        m = RE_VOP.search(l)
        if m and IN[i] is not None and os.environ.get('VU_BNDLOG') and CURNAME.endswith(os.environ['VU_BNDLOG']):
            print('BND', i, l.strip()[:60], ev('V_' + m.group(1), m.group(2), IN[i]), [(mm.group(0), opnd(mm, IN[i])) for mm in RE_OPND.finditer(m.group(2))], file=sys.stderr)
        if m and IN[i] is not None and max(ev('V_' + m.group(1), m.group(2), IN[i])) <= 127:
            l = l.replace(f'V_{m.group(1)}(', f'V_{m.group(1)}N(', 1); dropped += 1
        res.append(l)
    return res

def drop_dead_flags(body):
    """Remove MAC/status flag computations no flag read (FMAND, FSAND, ...) or program exit can observe.
    Backward liveness over the generated lines; bits: FMk = k, FSk = 17 + k, MAC, ST. Sticky status bits are
    treated as unread (no program reads them); MAC and ST are live at every bail (VU_STORE_END keeps neither)."""
    n = len(body)
    labels = {m.group(1): i for i, l in enumerate(body) for m in [RE_LABEL.match(l)] if m}
    succ, exits = [], []
    for i, l in enumerate(body):
        t = l.strip()
        ss = [labels[g] for g in RE_GOTO.findall(t) if g in labels]
        ex = 'BAIL(' in t                      # VU_STORE_END (goto done) keeps neither MAC nor ST
        if not (t.startswith('goto ') or re.search(r';\s*goto \w+;\s*$', t) or 'BAIL(' in t) and i + 1 < n: ss.append(i + 1)
        if re.match(r'^if .*\{$', t):                # multi-line if: the false path continues after the matching brace
            d = 0
            for j in range(i, n):
                d += body[j].count('{') - body[j].count('}')
                if d == 0: ss.append(j + 1) if j + 1 < n else None; break
        succ.append(ss); exits.append(ex)
    def transfer(i, out):
        l = body[i]
        m = RE_FILL.search(l)
        if m: k = int(m.group(1)); return out & ~((1 << k) | (1 << (17 + k)))
        m = RE_COMMIT.match(l)
        if m:
            k = int(m.group(1)); use = ((1 << k) if out & MACB else 0) | ((1 << (17 + k)) if out & STB else 0)
            return (out & ~(MACB | STB)) | use
        if RE_DIFLAG.match(l) or is_divflags(l): return out
        use = (MACB if re.search(r'\bMAC\b', l) else 0) | (STB if re.search(r'\bST\b', l) else 0)
        return out | use
    pred = [[] for _ in range(n)]
    for i, ss in enumerate(succ):
        for j in ss: pred[j].append(i)
    live_in = [0] * n; live_out = [0] * n
    work = list(range(n - 1, -1, -1)); inq = [True] * n
    while work:
        i = work.pop(); inq[i] = False
        out = (MACB | STB) if exits[i] else 0
        for j in succ[i]: out |= live_in[j]
        live_out[i] = out
        new = transfer(i, out)
        if new != live_in[i]:
            live_in[i] = new
            for p in pred[i]:
                if not inq[p]: inq[p] = True; work.append(p)
    res = []
    for i, l in enumerate(body):
        m = RE_FILL.search(l)
        if m:
            k = int(m.group(1))
            if not live_out[i] & ((1 << k) | (1 << (17 + k))): continue
        if RE_COMMIT.match(l) and not live_out[i] & (MACB | STB): continue   # overwritten before any read (sticky bits are unread)
        res.append(l)
    return res

def strip_divflags(l):
    """the DIV / SQRT / RSQRT line without its status updates (D / I bits and their sticky copies)"""
    l = re.sub(r'if \(b < 0\) ST \|= 0x[0-9a-f]+; ?', '', l)
    l = re.sub(r'ST \|= [^;]*; ?', '', l)
    l = l.replace('ST &= ~0x30u; ', '')
    assert not re.search(r'\bST\b', l), l
    return l

def drop_dead_divflags(body):
    """Remove the D / I status updates of DIV / SQRT / RSQRT where no later read can see them. Flag commits keep
    bits 4-11, so they pass these bits through; the next DIV / SQRT / RSQRT replaces them; any other line that
    mentions ST, and every bail, reads them; the normal end does not keep ST."""
    n = len(body)
    succ, _ = cfg(body)
    kind = []
    for l in body:
        if is_divflags(l): kind.append('div')
        elif RE_COMMIT.match(l): kind.append('commit')
        elif 'BAIL(' in l or re.search(r'\bST\b', l): kind.append('read')
        else: kind.append('')
    pred = [[] for _ in range(n)]
    for i, ss in enumerate(succ):
        for j in ss: pred[j].append(i)
    live_in = [False] * n; live_out = [False] * n
    work = list(range(n - 1, -1, -1)); inq = [True] * n
    while work:
        i = work.pop(); inq[i] = False
        out = any(live_in[j] for j in succ[i])
        live_out[i] = out
        new = True if kind[i] == 'read' else False if kind[i] == 'div' else out
        if new != live_in[i]:
            live_in[i] = new
            for p in pred[i]:
                if not inq[p]: inq[p] = True; work.append(p)
    return [strip_divflags(l) if kind[i] == 'div' and not live_out[i] else l for i, l in enumerate(body)]

RE_USPILL = re.compile(r'^\s*VST\(uq, uv\);( u\d = uq\[\d\];)+\s*$')
def drop_dead_uspills(body):
    """Remove 'VST(uq, uv); u0 = uq[0]; ...' (the fields for a MAC flag computation) where no later line reads
    those u variables before they are assigned again: backward liveness of u0..u3 over the generated lines."""
    n = len(body)
    succ, _ = cfg(body)
    use, kill = [], []
    for l in body:
        if RE_USPILL.match(l):
            k = 0
            for m in re.finditer(r'\bu(\d) = uq', l): k |= 1 << int(m.group(1))
            use.append(0); kill.append(k); continue
        d = 0
        for m in re.finditer(r'\bu(\d) = ', l): d |= 1 << int(m.group(1))
        u = 0
        rhs = re.sub(r'\bu\d = ', '', l)
        for m in re.finditer(r'\bu(\d)\b', rhs): u |= 1 << int(m.group(1))
        use.append(u); kill.append(d & ~u)
    pred = [[] for _ in range(n)]
    for i, ss in enumerate(succ):
        for j in ss: pred[j].append(i)
    live_in = [0] * n; live_out = [0] * n
    work = list(range(n - 1, -1, -1)); inq = [True] * n
    while work:
        i = work.pop(); inq[i] = False
        out = 0
        for j in succ[i]: out |= live_in[j]
        live_out[i] = out
        new = use[i] | (out & ~kill[i])
        if new != live_in[i]:
            live_in[i] = new
            for p in pred[i]:
                if not inq[p]: inq[p] = True; work.append(p)
    return [l for i, l in enumerate(body) if not (RE_USPILL.match(l) and not live_out[i] & kill[i])]

RE_VFWRITE = re.compile(r'(?:VSTM|VST|VLQM)\(VF\[(\d+)\]\.f|VF\[(\d+)\]\.[fsu]\[\d\]\s*=(?!=)')
def hoist_readonly_clamps(body):
    """A register the program never writes holds its entry value throughout: clamp it (VLDI) once after VU_LOAD
    instead of at every use. Returns the new body and the declarations to put after VU_LOAD."""
    written = set()
    for l in body:
        for m in RE_VFWRITE.finditer(l): written.add(int(m.group(1) or m.group(2)))
    uses = collections.Counter()
    for l in body:
        for m in re.finditer(r'(?:VLDI\(VF\[(\d+)\]\.f\)|VBC\(VF\[(\d+)\]\.f, \d\))', l): uses[int(m.group(1) or m.group(2))] += 1
    regs = sorted(r for r, n in uses.items() if n >= 2 and r not in written and r != 0)
    if not regs: return body, ''
    rs = set(regs); out = []
    for l in body:
        l = re.sub(r'VLDI\(VF\[(\d+)\]\.f\)', lambda m: f'CV{m.group(1)}' if int(m.group(1)) in rs else m.group(0), l)
        l = re.sub(r'VBC\(VF\[(\d+)\]\.f, (\d)\)', lambda m: f'VBCV(CV{m.group(1)}, {m.group(2)})' if int(m.group(1)) in rs else m.group(0), l)
        out.append(l)
    return out, ' '.join(f'vq_t CV{r} = VLDI(VF[{r}].f);' for r in regs)

RE_FULLST = re.compile(r'^(\s*)VSTM\((VF\[(\d+)\]|ACC)\.f, uv, 1, 1, 1, 1\);\s*$')
RE_VSTX = re.compile(r'^(\s*)VST\(VF\[(\d+)\]\.f, (.*)\);\s*$')
RE_ACCWRITE = re.compile(r'(?:VSTM|VST|VLQM)\(ACC\.f|ACC\.[fsu]\[\d\]\s*=(?!=)|ACC\s*=(?!=)')
def forward_vf(body):
    """Within straight-line code, a register (or ACC) just stored whole is read back from a C variable instead of
    from memory (the store stays, so memory is always current). Returns the new body and the declarations."""
    bound = {}; used = set(); out = []
    def key(m): return m.group(1)
    for l in body:
        t = l.strip()
        if re.match(r'^L\w+:;', t) or t.startswith('done:') or t.startswith('bail:'): bound.clear()
        # reads, with the bindings before this line's own writes
        if bound:
            def rv(n): return 'RACC' if n == 'ACC' else f'R{n}'
            def sub(pat, fmt):
                nonlocal l
                def f(m):
                    n = m.group(1)
                    if n not in bound: return m.group(0)
                    used.add(n); return fmt(rv(n), m)
                l = re.sub(pat, f, l)
            sub(r'VLD\(VF\[(\d+)\]\.f\)', lambda r, m: r)
            sub(r'VLD\((ACC)\.f\)', lambda r, m: r)
            sub(r'VLDI\(VF\[(\d+)\]\.f\)', lambda r, m: f'VCLV({r})')
            sub(r'VBCF\(VF\[(\d+)\]\.f, (\d)\)', lambda r, m: f'VBCV({r}, {m.group(2)})')
            sub(r'VBC\(VF\[(\d+)\]\.f, (\d)\)', lambda r, m: f'VBCV(VCLV({r}), {m.group(2)})')
        m = RE_FULLST.match(l); mx = RE_VSTX.match(l)
        if m:
            n = 'ACC' if m.group(2) == 'ACC' else m.group(3)
            r = 'RACC' if n == 'ACC' else f'R{n}'
            l = f'{m.group(1)}{r} = uv; VST({m.group(2)}.f, {r});'; bound[n] = 1; used.add(n)
        elif mx and mx.group(2) != '0':
            n = mx.group(2); l = f'{mx.group(1)}R{n} = {mx.group(3)}; VST(VF[{n}].f, R{n});'; bound[n] = 1; used.add(n)
        else:
            for w in RE_VFWRITE.finditer(l): bound.pop(w.group(1) or w.group(2), None)
            if RE_ACCWRITE.search(l): bound.pop('ACC', None)
            if re.search(r'\bVF\s*[,)]|\bVF\s*\+|&VF\b|&ACC\b|\bACC\s*[,)]', l): bound.clear()
        if 'goto' in t or 'BAIL(' in t or 'return' in t: bound.clear()
        out.append(l)
    decl = ' '.join(f'vq_t {"RACC" if n == "ACC" else "R" + n};' for n in sorted(used, key=lambda x: (x == 'ACC', int(x) if x != 'ACC' else 0)))
    return out, decl

MERGE = bool(os.environ.get('VU_MERGE'))   # masked merges, lane forwarding, VF0 constants: exact, but NEON spills made them slower in Vita3K
NOLANE = bool(os.environ.get('VU_NOLANE')); MRGBOUND = bool(os.environ.get('VU_MRGBOUND'))
RE_MSTM = re.compile(r'^(\s*)VSTM\(VF\[(\d+)\]\.f, uv()?, (\d), (\d), (\d), (\d)\);\s*$')
RE_MLQM = re.compile(r'^(\s*)VLQM\(VF\[(\d+)\]\.f, (.*), (\d), (\d), (\d), (\d)\);\s*$')
def const_vf0(body):
    """VF0 is (0, 0, 0, 1) and nothing writes it: read it as constants, not from the VF array."""
    K = {'0': '0.0f', '1': '0.0f', '2': '0.0f', '3': '1.0f'}
    KI = {'0': '0', '1': '0', '2': '0', '3': '0x3f800000'}
    out = []
    for l in body:
        l = re.sub(r'VLDI?\(VF\[0\]\.f\)', 'VF0C', l)
        l = re.sub(r'VBCF?\(VF\[0\]\.f, (\d)\)', lambda m: f'VDUP({K[m.group(1)]})', l)
        l = re.sub(r'VF\[0\]\.f\[(\d)\](?!\s*=(?!=))', lambda m: f'({K[m.group(1)]})', l)
        l = re.sub(r'VF\[0\]\.([su])\[(\d)\](?!\s*=(?!=))', lambda m: f'(({"int32_t" if m.group(1) == "s" else "uint32_t"}){KI[m.group(2)]})', l)
        out.append(l)
    return out

def forward_vf_flow(body):
    """forward_vf across blocks: a register's variable stands for it where it holds the register's value on every
    path in (forward analysis over cfg, meet = intersection), so loops keep values in NEON registers instead of
    reloading them from the VF array each iteration. The stores stay; drop_dead_vst_flow removes the unread ones."""
    n = len(body)
    succ, _ = cfg(body)
    escape = re.compile(r'\bVF\s*[,)]|\bVF\s*\+|&VF\b|&ACC\b|\bACC\s*[,)]')
    def step(l, bound):
        """the line rewritten for the bindings in force, and the bindings after it"""
        bound = set(bound)
        if bound:
            def rv(x): return 'RACC' if x == 'ACC' else f'R{x}'
            def sub(pat, fmt):
                nonlocal l
                l = re.sub(pat, lambda m: fmt(rv(m.group(1)), m) if m.group(1) in bound else m.group(0), l)
            sub(r'VLD\(VF\[(\d+)\]\.f\)', lambda r, m: r)
            sub(r'VLD\((ACC)\.f\)', lambda r, m: r)
            sub(r'VLDI\(VF\[(\d+)\]\.f\)', lambda r, m: f'VCLV({r})')
            sub(r'VBCF\(VF\[(\d+)\]\.f, (\d)\)', lambda r, m: f'VBCV({r}, {m.group(2)})')
            sub(r'VBC\(VF\[(\d+)\]\.f, (\d)\)', lambda r, m: f'VBCV(VCLV({r}), {m.group(2)})')
            if MERGE and not NOLANE:
                sub(r'VITOF\(VF\[(\d+)\]\.f,', lambda r, m: f'VITOFV({r},')
                sub(r'VF\[(\d+)\]\.([fsu])\[(\d)\](?!\s*=(?!=))', lambda r, m: f'VGET{m.group(2).upper()}({r}, {m.group(3)})')
        m = RE_FULLST.match(l); mx = RE_VSTX.match(l)
        ws = list(RE_VFWRITE.finditer(l))
        if m:
            x = 'ACC' if m.group(2) == 'ACC' else m.group(3); r = 'RACC' if x == 'ACC' else f'R{x}'
            l = f'{m.group(1)}{r} = uv; VST({m.group(2)}.f, {r});'; bound.add(x)
        elif mx and mx.group(2) != '0':
            x = mx.group(2); l = f'{mx.group(1)}R{x} = {mx.group(3)}; VST(VF[{x}].f, R{x});'; bound.add(x)
        elif MERGE and (mm := RE_MSTM.match(l) or RE_MLQM.match(l)) and mm.group(2) != '0' and (not MRGBOUND or mm.group(2) in bound):
            # a masked write: merge into the register's variable (loaded first if not bound) and store it whole
            x = mm.group(2); src = mm.group(3); mask = mm.group(4, 5, 6, 7)
            new = 'uv' if not src else f'VLD({src})'
            if mask == ('1', '1', '1', '1'): val = new
            else: val = f'VMRG({"R" + x if x in bound else f"VLD(VF[{x}].f)"}, {new}, {", ".join(mask)})'
            l = f'{mm.group(1)}R{x} = {val}; VST(VF[{x}].f, R{x});'; bound.add(x)
        elif MERGE and not NOLANE and ws and all(w.group(2) and w.group(2) != '0' for w in ws) and not escape.search(l):
            # single-field writes: set the lane in the register's variable and store it whole
            def fw(mf):
                x, t, k, e = mf.group(1), mf.group(2), mf.group(3), mf.group(4)
                base = f'R{x}' if x in bound else f'VLD(VF[{x}].f)'
                bound.add(x)
                return f'R{x} = VSET{t.upper()}({base}, {e}, {k}); VST(VF[{x}].f, R{x});'
            l = RE_VFW.sub(fw, l)
            if RE_ACCWRITE.search(l): bound.discard('ACC')
        else:
            for w in RE_VFWRITE.finditer(l): bound.discard(w.group(1) or w.group(2))
            if RE_ACCWRITE.search(l): bound.discard('ACC')
            if escape.search(l): bound.clear()
        return l, frozenset(bound)
    IN = [None] * n; IN[0] = frozenset()
    work = [0]
    while work:
        i = work.pop()
        _, o = step(body[i], IN[i])
        for j in succ[i]:
            nj = o if IN[j] is None else IN[j] & o
            if nj != IN[j]: IN[j] = nj; work.append(j)
    out, used = [], set()
    def flush(b, ind='    '):
        # exits copy VF / ACC back to the VU state: store the variables there, so the loop bodies need not
        # (drop_dead_vst_flow then drops their stores; drop_clean_flushes the ones memory already matches)
        ks = sorted(b, key=lambda x: (x == 'ACC', int(x) if x != 'ACC' else 0))
        return ind + ' '.join(f'VST(ACC.f, RACC);' if x == 'ACC' else f'VST(VF[{x}].f, R{x});' for x in ks) + ' ' + FLUSH_TAG
    last = None
    for i, l in enumerate(body):
        if IN[i] is None: out.append(l); last = None; continue
        nl, o = step(l, IN[i])
        if SINK and 'goto done;' in l and IN[i]: out.append(flush(IN[i]))
        used.update(re.findall(r'\bR(\d+|ACC)\b', nl))
        out.append(nl); last = o
    if SINK and last and body and not re.match(r'^\s*goto \w+;\s*$', body[-1]) and not re.search(r';\s*goto \w+;\s*$', body[-1].strip()):
        out.append(flush(last))
    decl = ' '.join(f'vq_t {"RACC" if x == "ACC" else "R" + x};' for x in sorted(used, key=lambda x: (x == 'ACC', int(x) if x != 'ACC' else 0)))
    return out, decl

SINK = not os.environ.get('VU_NOSINK')
FLUSH_TAG = '/* flush */'
RE_RASG = re.compile(r'(?:^\s*|[;{]\s*)(R\d+|RACC) = ')
def drop_clean_flushes(body):
    """Of the stores at the exits, drop those whose register memory already holds on every path in (forward
    analysis: the last write of the variable was followed by its store)."""
    n = len(body); succ, _ = cfg(body)
    def gname(r): return 'ACC' if r == 'RACC' else 'VF[' + r[1:] + ']'
    def step(l, clean):
        clean = set(clean)
        ev = [(m.start(), 'a', gname(m.group(1))) for m in RE_RASG.finditer(l)] + \
             [(m.start(), 's', m.group(1)) for m in RE_FWVST.finditer(l)]
        for _, k, g in sorted(ev):
            if k == 'a': clean.discard(g)
            else: clean.add(g)
        return frozenset(clean)
    ALL = frozenset([f'VF[{k}]' for k in range(32)] + ['ACC'])
    IN = [None] * n; IN[0] = ALL; work = [0]
    while work:
        i = work.pop(); o = step(body[i], IN[i])
        for j in succ[i]:
            nj = o if IN[j] is None else IN[j] & o
            if nj != IN[j]: IN[j] = nj; work.append(j)
    res = list(body)
    for i, l in enumerate(body):
        if FLUSH_TAG not in l or IN[i] is None: continue
        c = IN[i]
        nl = RE_FWVST.sub(lambda m: '' if m.group(1) in c else m.group(0), l)
        res[i] = nl if RE_FWVST.search(nl) else ''
    return [l for l in res if l != '']

RE_FWVST = re.compile(r'VST\((VF\[\d+\]|ACC)\.f, (R\d+|RACC)\);')
def drop_dead_vst_flow(body):
    """A whole-register store as forward_vf writes it (VST(VF[n].f, Rn), anywhere in a line), whose memory copy
    no path reads before the register is stored whole again: keep only the variable. Backward liveness over cfg;
    the exits (done / bail, which copy VF and ACC back to the VU state) read every register, and any other mention
    of a register counts as a read. A register also read from memory in the same line keeps its store."""
    n = len(body)
    succ, exits = cfg(body)
    regs = [f'VF[{k}]' for k in range(32)] + ['ACC']
    pats = {g: re.compile(r'(?<![A-Za-z_])' + re.escape(g) + r'(?!\d)') for g in regs}
    esc = re.compile(r'\bVF\s*[,)+]|&VF\b|\bACC\s*[,)]|&ACC\b')
    ALL = frozenset(regs)
    def info(l):
        """(registers read, registers killed) by line l"""
        t = l.strip()
        if 'BAIL(' in t or 'goto done' in t or 'return' in t or esc.search(l): return set(ALL), set()
        rest = RE_FWVST.sub('', l)
        rd = {r for r in regs if pats[r].search(rest)}
        kill = {m.group(1) for m in RE_FWVST.finditer(l)} - rd
        return rd, kill
    inf = [info(l) for l in body]
    LIVE = [frozenset()] * n          # live at the start of each line
    changed = True
    while changed:
        changed = False
        for i in range(n - 1, -1, -1):
            out = set()
            if exits[i] or not succ[i]: out = set(ALL)     # an exit, or falling off the end into done
            for j in succ[i]: out |= LIVE[j]
            rd, kill = inf[i]
            live = frozenset((out - kill) | rd)
            if live != LIVE[i]: LIVE[i] = live; changed = True
    res = list(body)
    for i, l in enumerate(body):
        rd, kill = inf[i]
        if not kill or exits[i] or not succ[i]: continue
        out = set()
        for j in succ[i]: out |= LIVE[j]
        dead = kill - out
        if dead: res[i] = RE_FWVST.sub(lambda m: '' if m.group(1) in dead else m.group(0), l).rstrip()
    return res

RE_FWST = re.compile(r'^(\s*)(R\d+|RACC) = (.*); VST\((VF\[\d+\]|ACC)\.f, \2\);\s*$')
def drop_dead_vst(body):
    """A whole-register store (as forward_vf writes them) that straight-line code overwrites whole before anything
    can read that register from memory: keep only the variable. Anything that leaves the straight line (goto, BAIL,
    exit) or mentions the register otherwise counts as a read."""
    out = list(body)
    for i, l in enumerate(body):
        m = RE_FWST.match(l)
        if not m: continue
        reg = m.group(4); pat = r'(?<![A-Za-z_])' + re.escape(reg)
        dead = False
        for j in range(i + 1, len(body)):
            t = body[j]; tt = t.strip()
            m2 = RE_FWST.match(t)
            if m2 and m2.group(4) == reg:
                if not re.search(pat, m2.group(3)): dead = True
                break
            if 'goto' in tt or 'BAIL(' in tt or 'return' in tt or tt.startswith('done:') or tt.startswith('bail:') or 'VU_STORE' in tt: break
            if re.search(pat + r'(?!\d)', t) or re.search(r'\bVF\s*[,)+]|&VF\b|\bACC\s*[,)]|&ACC\b', t): break
        if dead: out[i] = f'{m.group(1)}{m.group(2)} = {m.group(3)};'
    return out

CURNAME = ''
def emit_program(f, name, prog):
    global CURNAME; CURNAME = name
    body = prog.generate()
    body = drop_dead_flags(body)   # unread MAC/status bits are the costliest part of each op on ARM
    body = drop_dead_divflags(body)   # DIV / SQRT / RSQRT status bits nothing reads
    body = drop_dead_uspills(body)    # result fields spilled for flag computations that were dropped
    body = finite_operands(body)   # no exponent-255 clamp on fields known to hold clamped results
    if os.environ.get('VU_DUMPBODY') and name.endswith(os.environ['VU_DUMPBODY']): open(os.environ['VU_DUMPBODY'] + '.body', 'w').write('\n'.join(body))
    if not any(name.endswith(k) for k in KEEP_CLAMPS): body = unclamp(body)   # no overflow clamp where no huge value can reach
    if not os.environ.get('VU_NOBOUNDS') and any(name.endswith(k) for k in BOUNDS_PROGS): body = bound_unclamp(body)   # nor where the result provably stays finite
    if MERGE and not os.environ.get('VU_NOVF0'): body = const_vf0(body)   # VF0 reads as constants
    body, cvdecl = hoist_readonly_clamps(body)   # registers the program only reads: clamped once on entry
    body, fwdecl = (forward_vf if os.environ.get('VU_FWDLOCAL') else forward_vf_flow)(body)   # values just stored to a register: read back from a variable, not memory
    cvdecl = (cvdecl + ' ' + fwdecl).strip()
    body = (drop_dead_vst if os.environ.get("VU_FWDLOCAL") else drop_dead_vst_flow)(body)   # of those stores, the ones overwritten before anything could read them
    if SINK and not os.environ.get('VU_FWDLOCAL'): body = drop_clean_flushes(body)   # exit stores of registers memory already holds
    # flag slot variables used
    used_fm = sorted({int(t[2:]) for line in body for t in line.replace(';', ' ').replace('(', ' ').replace(')', ' ').split() if t.startswith('FM') and t[2:].isdigit()})
    f.write(f'static void {name}(VU *V) {{\n')
    f.write('    VU_LOCALS\n')
    f.write('    ' + ''.join(f'uint32_t FM{i} = 0, FS{i} = 0, FC{i} = 0; ' for i in range(17)) + '\n')
    f.write('    uint16_t HV0 = 0, HV1 = 0, HV2 = 0, HV3 = 0, HV4 = 0; int bt = 0; uint32_t jt = 0; float qv = 0, pv = 0; uint32_t uc = 0;\n')
    f.write('    float u0 = 0, u1 = 0, u2 = 0, u3 = 0; VQ_LOCALS\n')
    f.write('    VU_LOAD\n')
    if cvdecl: f.write('    ' + cvdecl + '\n')
    for line in body: f.write(line + '\n')
    f.write('done:\n    VU_STORE_END\n    return;\n')
    f.write('bail:\n    VU_STORE\n    vu1_interp_from(V, bail_pc);\n}\n\n')

def main():
    entries = collections.defaultdict(set)
    for l in open(os.path.join(VUDIR, 'entries.txt')):
        p = l.split()
        if len(p) == 2: entries[p[0]].add(int(p[1], 16))
    progs = []
    stats = []
    with open(OUT, 'w') as f:
        f.write(f'/* Generated by tools/vu_translate.py from the recorded {UNIT.upper()} code images; do not edit. */\n')
        if UNIT == 'vu0': f.write('#define VU_MEMMASK 0xfffu\n')
        f.write('#include "vu_rt.h"\n\n')
        for h in sorted(entries):
            code = open(os.path.join(VUDIR, f'img_{h}.bin'), 'rb').read()
            for pc in sorted(entries[h]):
                name = f'{"vu0_" if UNIT == "vu0" else "vu_"}{h}_{pc:04x}'
                pr = Prog(code, pc, name)
                emit_program(f, name, pr)
                progs.append((h, pc, name))
                stats.append((name, len(pr.variants), pr.bails, dict(pr.unsupported)))
        f.write(f'const VuProg {UNIT}_progs[] = {{\n')
        for h, pc, name in progs: f.write(f'    {{0x{h}ull, 0x{pc:x}, {name}}},\n')
        if not progs: f.write('    {0, 0, 0},\n')
        f.write('};\n')
        f.write(f'const int {UNIT}_nprogs = {len(progs)};\n')
    for name, nv, nb, un in stats:
        print(f'{name}: {nv} blocks, {nb} bail points {un if un else ""}')

main()
