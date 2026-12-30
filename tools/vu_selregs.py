# vu_selregs.py <gen.c>: in each translated VU program, load and store only the VF registers its body names
# (VU_LOAD / VU_STORE copied all 32, 1 KB a call; the small setup programs 0010/0080/0120/00f0 run ~170 times a
# frame each and do ~40 instructions). Registers the body never names keep their value in V->vf untouched.
# Run after tools/vu_translate.py (idempotent). 22 Dec.
import re, sys
p = sys.argv[1]; src = open(p, encoding='utf-8').read()
out = []; pos = 0
for m in re.finditer(r'^static void (\w+)\(VU \*V\) \{\n(.*?)^\}\n', src, re.S | re.M):
    body = m.group(2)
    if 'VU_LOAD\n' not in body: continue
    regs = sorted({int(x) for x in re.findall(r'\bVF\[(\d+)\]', body)})
    ld = ' '.join(f'VF[{r}] = V->vf[{r}];' for r in regs); st = ' '.join(f'V->vf[{r}] = VF[{r}];' for r in regs)
    b2 = body.replace('    VU_LOAD\n', f'    VU_LOAD_R {ld}\n', 1).replace('    VU_STORE_END\n', f'    {st} VU_STORE_END_R\n').replace('    VU_STORE\n', f'    {st} VU_STORE_R\n')
    out.append(src[pos:m.start(2)]); out.append(b2); pos = m.end(2)
out.append(src[pos:]); open(p, 'w', encoding='utf-8', newline='').write(''.join(out))
