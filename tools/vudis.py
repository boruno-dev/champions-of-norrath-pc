"""VU microcode disassembler. Usage: python -I tools/vudis.py code.bin [start_hex [end_hex]]  (byte addresses)"""
import struct, sys
D = lambda d: '.' + ''.join(c for c, b in zip('xyzw', (8, 4, 2, 1)) if d & b) if d else ''
BC = 'xyzw'
def upper(w):
    dest, ft, fs, fd, bc, op = (w >> 21) & 15, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, w & 3, w & 63
    d = D(dest)
    names = {0x1c: 'mulq', 0x1d: 'maxi', 0x1e: 'muli', 0x1f: 'minii', 0x20: 'addq', 0x21: 'maddq', 0x22: 'addi', 0x23: 'maddi',
             0x24: 'subq', 0x25: 'msubq', 0x26: 'subi', 0x27: 'msubi', 0x28: 'add', 0x29: 'madd', 0x2a: 'mul', 0x2b: 'max',
             0x2c: 'sub', 0x2d: 'msub', 0x2e: 'opmsub', 0x2f: 'mini'}
    if op < 0x1c:
        n = ['add', 'sub', 'madd', 'msub', 'max', 'mini', 'mul'][op >> 2] + BC[bc]
        return f'{n}{d} vf{fd}, vf{fs}, vf{ft}{BC[bc]}'
    if op < 0x3c:
        n = names.get(op, f'?u{op:x}')
        if n.endswith('q') or n.endswith('i') and n != 'mini': return f'{n}{d} vf{fd}, vf{fs}'
        return f'{n}{d} vf{fd}, vf{fs}, vf{ft}'
    x = ((w >> 4) & 0x7c) | (w & 3)
    if x < 0x10: return f"{['adda', 'suba', 'madda', 'msuba'][x >> 2]}{BC[x & 3]}{d} ACC, vf{fs}, vf{ft}{BC[x & 3]}"
    if x < 0x14: return f'itof{[0, 4, 12, 15][x & 3]}{d} vf{ft}, vf{fs}'
    if x < 0x18: return f'ftoi{[0, 4, 12, 15][x & 3]}{d} vf{ft}, vf{fs}'
    if x < 0x1c: return f'mula{BC[x & 3]}{d} ACC, vf{fs}, vf{ft}{BC[x & 3]}'
    m = {0x1c: 'mulaq', 0x1d: 'abs', 0x1e: 'mulai', 0x1f: 'clip', 0x20: 'addaq', 0x21: 'maddaq', 0x22: 'addai', 0x23: 'maddai',
         0x24: 'subaq', 0x25: 'msubaq', 0x26: 'subai', 0x27: 'msubai', 0x28: 'adda', 0x29: 'madda', 0x2a: 'mula', 0x2c: 'suba',
         0x2d: 'msuba', 0x2e: 'opmula', 0x2f: 'nop'}
    n = m.get(x, f'?ux{x:x}')
    if n == 'nop': return 'nop'
    if n == 'abs': return f'abs{d} vf{ft}, vf{fs}'
    if n == 'clip': return f'clip vf{fs}, vf{ft}w'
    return f'{n}{d} ACC, vf{fs}, vf{ft}'
def lower(w, pc):
    dest, it, is_, id_ = (w >> 21) & 15, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31
    fsf, ftf = BC[(w >> 21) & 3], BC[(w >> 23) & 3]
    imm11 = (w & 0x7ff) - (0x800 if w & 0x400 else 0)
    d = D(dest)
    br = lambda: f'{(pc + 8 + imm11 * 8) & 0x3fff:04x}'
    if w >> 31:
        op = w & 63
        if op == 0x30: return f'iadd vi{id_}, vi{is_}, vi{it}'
        if op == 0x31: return f'isub vi{id_}, vi{is_}, vi{it}'
        if op == 0x32: return f'iaddi vi{it}, vi{is_}, {(id_ & 31) - (32 if id_ & 16 else 0)}'
        if op == 0x34: return f'iand vi{id_}, vi{is_}, vi{it}'
        if op == 0x35: return f'ior vi{id_}, vi{is_}, vi{it}'
        if op < 0x3c: return f'?l{op:x}'
        x = ((w >> 4) & 0x7c) | (w & 3)
        m = {0x30: f'move{d} vf{it}, vf{is_}', 0x31: f'mr32{d} vf{it}, vf{is_}', 0x34: f'lqi{d} vf{it}, (vi{is_}++)',
             0x35: f'sqi{d} vf{is_}, (vi{it}++)', 0x36: f'lqd{d} vf{it}, (--vi{is_})', 0x37: f'sqd{d} vf{is_}, (--vi{it})',
             0x38: f'div Q, vf{is_}{fsf}, vf{it}{ftf}', 0x39: f'sqrt Q, vf{it}{ftf}', 0x3a: f'rsqrt Q, vf{is_}{fsf}, vf{it}{ftf}',
             0x3b: 'waitq', 0x3c: f'mtir vi{it}, vf{is_}{fsf}', 0x3d: f'mfir{d} vf{it}, vi{is_}', 0x3e: f'ilwr{d} vi{it}, (vi{is_})',
             0x3f: f'iswr{d} vi{it}, (vi{is_})', 0x40: f'rnext{d} vf{it}, R', 0x41: f'rget{d} vf{it}, R', 0x42: f'rinit R, vf{is_}{fsf}',
             0x43: f'rxor R, vf{is_}{fsf}', 0x64: f'mfp{d} vf{it}, P', 0x68: f'xtop vi{it}', 0x69: f'xitop vi{it}', 0x6c: f'xgkick vi{is_}',
             0x70: f'esadd P, vf{is_}', 0x71: f'ersadd P, vf{is_}', 0x72: f'eleng P, vf{is_}', 0x73: f'erleng P, vf{is_}',
             0x74: f'eatanxy P, vf{is_}', 0x75: f'eatanxz P, vf{is_}', 0x76: f'esum P, vf{is_}', 0x78: f'esqrt P, vf{is_}{fsf}',
             0x79: f'ersqrt P, vf{is_}{fsf}', 0x7a: f'ercpr P, vf{is_}{fsf}', 0x7b: 'waitp', 0x7c: f'esin P, vf{is_}{fsf}',
             0x7d: f'eatan P, vf{is_}{fsf}', 0x7e: f'eexp P, vf{is_}{fsf}'}
        return m.get(x, f'?lx{x:x}')
    op = w >> 25
    imm15 = (w & 0x7ff) | (((w >> 21) & 15) << 11)
    imm12 = ((w >> 10) & 0x800) | (w & 0x7ff)
    m = {0x00: f'lq{d} vf{it}, {imm11}(vi{is_})', 0x01: f'sq{d} vf{is_}, {imm11}(vi{it})', 0x04: f'ilw{d} vi{it}, {imm11}(vi{is_})',
         0x05: f'isw{d} vi{it}, {imm11}(vi{is_})', 0x08: f'iaddiu vi{it}, vi{is_}, {imm15:#x}', 0x09: f'isubiu vi{it}, vi{is_}, {imm15:#x}',
         0x10: f'fceq vi1, {w & 0xffffff:#x}', 0x11: f'fcset {w & 0xffffff:#x}', 0x12: f'fcand vi1, {w & 0xffffff:#x}',
         0x13: f'fcor vi1, {w & 0xffffff:#x}', 0x14: f'fseq vi{it}, {imm12:#x}', 0x15: f'fsset {imm12:#x}', 0x16: f'fsand vi{it}, {imm12:#x}',
         0x17: f'fsor vi{it}, {imm12:#x}', 0x18: f'fmeq vi{it}, vi{is_}', 0x1a: f'fmand vi{it}, vi{is_}', 0x1b: f'fmor vi{it}, vi{is_}',
         0x1c: f'fcget vi{it}', 0x20: f'b {br()}', 0x21: f'bal vi{it}, {br()}', 0x24: f'jr vi{is_}', 0x25: f'jalr vi{it}, vi{is_}',
         0x28: f'ibeq vi{it}, vi{is_}, {br()}', 0x29: f'ibne vi{it}, vi{is_}, {br()}', 0x2c: f'ibltz vi{is_}, {br()}',
         0x2d: f'ibgtz vi{is_}, {br()}', 0x2e: f'iblez vi{is_}, {br()}', 0x2f: f'ibgez vi{is_}, {br()}'}
    if w == 0x8000033c: return 'nop'
    return m.get(op, f'?op{op:x}')
def dis(code, a, b):
    for pc in range(a, b, 8):
        lo, hi = struct.unpack_from('<II', code, pc)
        flags = ''.join(f for f, bit in zip('IEMDT', (31, 30, 29, 28, 27)) if hi >> bit & 1)
        u = upper(hi)
        l = f'loi {struct.unpack("<f", struct.pack("<I", lo))[0]}' if hi >> 31 else lower(lo, pc)
        print(f'{pc:04x} {flags:3} {u:36} {l}')
if __name__ == '__main__':
    code = open(sys.argv[1], 'rb').read()
    a = int(sys.argv[2], 16) if len(sys.argv) > 2 else 0
    b = int(sys.argv[3], 16) if len(sys.argv) > 3 else len(code)
    dis(code, a, b)
