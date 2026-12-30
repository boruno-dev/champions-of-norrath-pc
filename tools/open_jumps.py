"""Which functions does the emitted code hold in several pieces? (22 Dec; for tools/abicheck.py)

Some jump-table targets are functions of their own in out/ (Ghidra or a data pointer made them one, or Ghidra's list of the table lacks them): emit_c.py's switch leaves
them out and reaches them with ee_call, with live values in every register. Such a function and its pieces must keep exact
register semantics. Also listed: jumps through a register with no known table (abicheck tells tail calls among them by the frame).
usage: python -I tools/open_jumps.py data ../ghidra-projects/SLUS_205.65   -> data/open_jumps.txt: function, piece piece ..."""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import cfg  # noqa: E402
from emit_c import load_data  # noqa: E402
from r5900 import decode  # noqa: E402


def main():
    data, elf_path = sys.argv[1:3]
    gfuncs, _w, gjumps = load_data(data)
    elf = cfg.Elf(elf_path)
    bodies, tables, _ = cfg.discover(elf, [e for e, _n, _b in gfuncs] + [elf.entry], gjumps)
    n = 0
    with open(os.path.join(data, "open_jumps.txt"), "w") as o:
        for e in sorted(bodies):
            body, out, unknown, unsure = set(bodies[e]), set(), False, False
            for a in body:
                i = decode(elf.word(a))
                if i.op == "jr" and i.rs != 31:
                    g, r = set(tables.get(a) or ()), set(cfg.resolve_jump_table(elf, a, i.rs) or ())     # (Ghidra's lists are not all complete)
                    ts, unsure = g | r, unsure or bool(g and not g <= r)
                    if ts:
                        out |= {t for t in ts if t not in body}
                    else:
                        unknown = True
            if out:
                n += 1
                o.write(f"f_{e:08x} " + " ".join(f"f_{t:08x}" for t in sorted(out)) + "\n")
            elif unsure:                     # only Ghidra's list, which the program's data does not confirm: counts as open
                o.write(f"f_{e:08x}\n")
            elif unknown:
                o.write(f"? f_{e:08x}\n")
    print(n, "functions with pieces outside")


if __name__ == "__main__":
    main()
