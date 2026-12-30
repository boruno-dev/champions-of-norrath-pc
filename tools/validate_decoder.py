"""Decode every instruction Ghidra found and compare with Ghidra's mnemonic."""
import sys, collections
sys.path.insert(0, sys.argv[1])
from r5900 import decode

PSEUDO = {"move": {"addu", "daddu", "or"}, "li": {"addiu", "ori", "daddiu"}, "nop": {"sll"},
          "b": {"beq"}, "clear": {"addu", "daddu", "or"}, "bal": {"bgezal"}, "beqz": {"beq"},
          "bnez": {"bne"}, "negu": {"subu"}, "not": {"nor"}, "vnop": {"vnop"}}
bad = collections.Counter(); ex = {}
n = 0
for line in open(sys.argv[2]):
    a, w, m = line.rstrip("\n").split("\t")
    g = m.lstrip("_").lower()
    g_base = g.split(".")[0] if g.startswith("v") else g     # vadd.xyzw -> vadd
    g_base = g_base.replace("qmfc2.i", "qmfc2").replace("qmtc2.i", "qmtc2")
    d = decode(int(w, 16)).op
    ok = d == g or d == g_base or d in PSEUDO.get(g, ()) or d in PSEUDO.get(g_base, ())
    if not ok and d.endswith("bc") and g_base[:-1] == d[:-2]:   # vaddx -> vaddbc
        ok = True
    if not ok and g_base.startswith("qmfc2") and d == "qmfc2":
        ok = True
    n += 1
    if not ok:
        bad[(g, d)] += 1
        ex.setdefault((g, d), (a, w))
print(f"{n} instructions, {sum(bad.values())} disagreements")
for k, v in bad.most_common(40):
    print(f"  ghidra={k[0]:14} mine={k[1]:10} x{v}  e.g. {ex[k]}")
