"""Histogram of samples.bin (from CON_SAMPLE) by function. Usage: python -I tools/samples.py build/conr.exe samples.bin"""
import sys, struct, subprocess, bisect, collections
exe, sb = sys.argv[1], sys.argv[2]
syms = []
for l in subprocess.run(['nm', '-n', '-C', exe], capture_output=True, text=True).stdout.splitlines():
    p = l.split(None, 2)
    if len(p) == 3 and p[1] in 'tT': syms.append((int(p[0], 16), p[2]))
base = 0x140000000
addrs = [a for a, _ in syms]
d = open(sb, 'rb').read(); pcs = struct.unpack('<%dI' % (len(d) // 4), d)
h = collections.Counter()
for pc in pcs:
    i = bisect.bisect_right(addrs, base + pc) - 1
    h[syms[i][1] if i >= 0 else '?'] += 1
for name, n in h.most_common(30): print('%6.2f%%  %s' % (100.0 * n / len(pcs), name))
print(len(pcs), 'samples')
