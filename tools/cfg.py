"""Control-flow discovery over the ELF's executable segments.

Starts from known function entries (Ghidra's, plus every jal target), follows branches and jumps by
recursive descent, resolves GCC jump tables itself, then adds code that only data points to (callbacks,
vtables...) as new entries, until nothing new is found.
"""
import struct
from r5900 import decode, BRANCHES, LIKELY


class Elf:
    def __init__(self, path):
        d = open(path, "rb").read()
        self.entry = struct.unpack_from("<I", d, 24)[0]
        phoff = struct.unpack_from("<I", d, 28)[0]
        phent, phnum = struct.unpack_from("<HH", d, 42)
        self.segs = []          # (vaddr, bytes, exec)
        for i in range(phnum):
            t, off, va, _pa, fsz, msz, flags = struct.unpack_from("<7I", d, phoff + i * phent)
            if t == 1:
                self.segs.append((va, d[off:off + fsz], bool(flags & 1)))

    def word(self, a):
        for va, b, _x in self.segs:
            if va <= a < va + len(b) - 3:
                return struct.unpack_from("<I", b, a - va)[0]
        return None

    def is_code(self, a):
        return a % 4 == 0 and any(x and va <= a < va + len(b) for va, b, x in self.segs)

    def data_words(self):
        for va, b, x in self.segs:
            for o in range(0, len(b) - 3, 4):
                yield va + o, struct.unpack_from("<I", b, o)[0], x


def resolve_jump_table(elf, jr_addr, reg):
    """GCC pattern: [sltiu at,idx,N] ... sll t,idx,2; lui b,%hi(T); addu t,t,b; lw reg,%lo(T)(t); jr reg"""
    lw_base = lw_off = None
    lui_val = {}
    count = None
    a = jr_addr - 4
    for _ in range(16):
        w = elf.word(a)
        if w is None:
            break
        i = decode(w)
        if lw_base is None and i.op == "lw" and i.rt == reg:
            lw_base, lw_off = i.rs, i.imm
        elif lw_base is not None:
            if i.op == "lui" and i.rt not in lui_val:
                lui_val[i.rt] = i.uimm << 16
            if i.op == "sltiu" and count is None:
                count = i.uimm
        a -= 4
    if lw_base is None or not lui_val:
        return None
    hi = list(lui_val.values())[0]
    table = (hi + lw_off) & 0xffffffff
    n = count if count and count <= 1024 else 0
    targets = []
    k = 0
    while True:
        if n and k >= n:
            break
        t = elf.word(table + 4 * k)
        if t is None or not elf.is_code(t) or (not n and k >= 256):
            break
        targets.append(t)
        k += 1
    return targets or None


def discover(elf, entries, ghidra_jumps):
    """Returns ({entry: sorted body addresses}, stats). entries: iterable of addresses."""
    entries = set(e for e in entries if elf.is_code(e))
    bodies = {}
    stats = {"tables_resolved": 0, "tables_unresolved": 0, "data_entries": 0, "bad_decode": 0}
    unresolved = set()

    def walk(e):
        body = set()
        work = [e]
        while work:
            a = work.pop()
            if a in body or not elf.is_code(a):
                continue
            if a != e and a in entries:
                continue                          # another function: reached by tail call
            w = elf.word(a)
            if w is None:
                continue
            i = decode(w)
            if i.op == "unknown":
                stats["bad_decode"] += 1
                continue
            body.add(a)
            op = i.op
            if op in BRANCHES:
                body.add(a + 4)
                t = (a + 4 + (i.imm << 2)) & 0xffffffff
                work.append(t)
                if not (op == "beq" and i.rs == 0 and i.rt == 0):
                    work.append(a + 8)
            elif op == "j":
                body.add(a + 4)
                work.append((a & 0xf0000000) | (i.target << 2))
            elif op in ("jal", "jalr"):
                body.add(a + 4)
                work.append(a + 8)
                if op == "jal":
                    entries_new.add((a & 0xf0000000) | (i.target << 2))
            elif op == "jr":
                body.add(a + 4)
                if i.rs != 31:
                    ts = ghidra_jumps.get(a) or resolve_jump_table(elf, a, i.rs)
                    if ts:
                        stats["tables_resolved"] += 1
                        tables[a] = ts
                        work.extend(ts)
                    else:
                        unresolved.add(a)
            elif op == "eret":
                pass
            else:
                work.append(a + 4)
        return body

    tables = {}
    claimed = set()
    while True:
        entries_new = set()
        for e in sorted(entries - set(bodies)):
            bodies[e] = sorted(walk(e))
            claimed.update(bodies[e])
        entries_new = {x for x in entries_new if elf.is_code(x)} - entries
        # code that data points to and no function has claimed: new entries
        if not entries_new:
            for va, v, x in elf.data_words():
                if x:
                    continue                      # only pointers stored in data segments
                if elf.is_code(v) and v not in claimed and v not in entries:
                    w = elf.word(v)
                    if w is not None and decode(w).op != "unknown" and w != 0:
                        entries_new.add(v)
            stats["data_entries"] += len(entries_new)
        if not entries_new:
            break
        entries |= entries_new
        # bodies that ran into the new entries must be recomputed (they now tail-call them)
        for e in list(bodies):
            if any(n in bodies[e] for n in entries_new):
                del bodies[e]
        claimed = set().union(*bodies.values()) if bodies else set()
    stats["tables_unresolved"] = len(unresolved)
    return bodies, tables, stats
