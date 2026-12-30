"""narrowcheck: checks tools/narrow.py against the code as emitted, file by file (see mock.c).

usage: python run.py [-j N] [-k seeds] [--abi DIR] [gen files...]   (default: every out/gen_*.c)
--abi DIR: checks what tools/narrow_abi.py -o DIR wrote, by what the calling convention keeps alive (mock.c, NARROW_ABI).
Work files go to $NARROWCHECK_WORK (default: tools/narrowcheck/work)."""
import concurrent.futures as cf
import glob
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.dirname(HERE))
import abicheck as A  # noqa: E402
import hle_patch  # noqa: E402
import narrow  # noqa: E402

WORK = os.environ.get("NARROWCHECK_WORK", os.path.join(HERE, "work"))
CC = ["gcc", "-O1", "-fwrapv", "-w", "-fno-strict-aliasing", "-DCON_NARROW_TEST", "-DCON_SPSLOW",
      "-I" + os.path.join(ROOT, "runtime"), "-I" + os.path.join(ROOT, "out")]
DEF = re.compile(r"^void (f_[0-9a-f]{8})\(R5900 \*c\) \{", re.M)


ABI = None      # (directory, its abi.json)
TAIL = re.compile(r"ee_call\(c, ([^;{}\n]*)\);((?: [^;{}\n]*;)*?) return;")        # a jump through a register: ends the run (it may leave a frame open)


def tail_mark(m):
    """a jump through a register: a tail call, or (a switch in the same block before it) a case that is not in the table, which
    never happens: tools/open_jumps.py has compared the tables with the program's data"""
    b = m.string[max(m.string.rfind("uint32_t t = ", 0, m.start()), m.string.rfind("\nvoid f_", 0, m.start()), 0):m.start()]
    return f"{'ee_call_none' if 'switch (' in b else 'ee_call_tail'}(c, {m.group(1)});{m.group(2)} return;"

POISON = re.compile(r"\b(f_[0-9a-f]{8})\(c\);")


# (with its slow copy, tools/narrow_abi.py, if it has one)
FUNC = re.compile(r"^void (f_[0-9a-f]{8})\(R5900 \*c\) \{\n.*?^\}(?:\n/\* the rest of f_[0-9a-f]{8} .*?^\})?", re.M | re.S)


def call_marks(m):
    live = ABI[1]["in"].get(m.group(1), (2, 3, 32, 33))
    return "{ ee_premark(c, %d); %s(c); ee_poison(c); }" % (sum(1 << i for i, r in enumerate((2, 3, 32, 33)) if r in live), m.group(1))


def written(new):
    """the kept registers each rewritten function does write in c->r[] (a 128-bit helper used one): there it saves and restores"""
    return {m.group(1): sum(1 << r for r in {int(x) for x in re.findall(r"(?:c->r\[|ee_lq\(c, |mmi_\w+\(c, )(\d+)(?:\] = |,)", m.group(0))})
            for m in FUNC.finditer(new)}


def blank_left(t, new, wr):
    """Both texts: the saves that were left in get 0 as the value (the callee sees the caller's live register in the emitted code
    and an old one in the rewrite; only a read of someone else's save slot can tell). Not where c->r[] itself is changed."""
    if LOOSE:
        wr = dict.fromkeys(wr, 0)
    left = {m.group(1): [tuple(map(int, x.split(":"))) for x in d.group(1).split()]
            for m in FUNC.finditer(new) for d in [re.search(r"/\* abi-dropped: .*?; left: ?(.*?) \*/", m.group(0))] if d}

    if LOOSE:
        for m in FUNC.finditer(new):
            if m.group(1) not in left and m.group(1) not in ABI[1]["loses"]:
                left[m.group(1)] = A.saves_of(FUNC_O[m.group(1)])

    def one(m):
        b = m.group(0)
        for k, r in left.get(m.group(1), ()):
            if r < 32 and (wr[m.group(1)] >> r) & 1:
                continue
            a = r"\(uint32_t\)\(?" + r"[^;]*?\b(?:c->r\[29\]|r29)\)*" + (rf" \+ {k}\)" if k else "")
            v = rf"[^;]*?(?:c->r\[{r}\]|\br{r}\)*)" if r < 32 else rf"(?:c->fpr\[{r - 32}\]\.u|f{r - 32})"
            b, n = re.subn(rf"(ee_wr(?:64|32|f)s?\(c, {a}, ){v}\);", r"\g<1>0);", b, count=1)
            b, n1 = re.subn(rf"(EE_S(?:64|32|F)\(p29{f' [+] {k}' if k else ''}, ){v}\);", r"\g<1>0);", b, count=1)       # host pointers
            b, n2 = re.subn(rf"(ee_wr(?:64|32)_o\(c, {a}, )(?:{v}|ee_f2u\(f{r - 32}\))\);", r"\g<1>0);", b, count=1)       # the slow copy
            if not n + n1 + n2:
                NOBLANK.append((m.group(1), k, r))
        return b
    return FUNC.sub(one, t)


NOBLANK = []
FUNC_O = {}                                # the emitted functions
LOOSE = bool(os.environ.get("NCLOOSE"))    # every save slot blank, every function's kept registers kept by the harness: what still
#                                            differs then is not about save slots (without it: the restores themselves are checked)


def keep_exact(t, drops):
    """Exact functions that keep the caller's registers (both texts): as if nothing could write over their save slots."""
    def one(m):
        if m.group(1) in drops or m.group(1) in ABI[1]["loses"]:
            return m.group(0)
        e = m.group(0).index("\n}") + 2                    # (not its slow copy: that one returns through it)
        b = re.sub(r"\breturn;", "{ ee_kept(c, kr_, kf_, 1, 0); return; }", m.group(0)[:e])
        return b.replace("{\n", "{\n  uint64_t kr_[9]; uint32_t kf_[12]; ee_kept(c, kr_, kf_, 0, 0);\n", 1)[:-1] + "  ee_kept(c, kr_, kf_, 1, 0);\n}" + m.group(0)[e:]
    return FUNC.sub(one, t)


def put_back(src, new):
    """The emitted code with the saves that the rewrite drops in two forms (mock.c, ee_noslot): 1 = into a C variable, which is
    what the rewrite amounts to: it must do exactly the same; 0 = to the stack as emitted, with what the slot held before put
    back when the function returns: where this differs from 1, something read a save slot or wrote over it."""
    drops = {m.group(1): dict(tuple(map(int, x.split(":"))) for x in d.group(1).split())
             for m in FUNC.finditer(new) for d in [re.search(r"/\* abi-dropped: frame \d+; (.*?); left:", m.group(0))] if d}

    wr = written(new)

    def one(m):
        t, dec, back = m.group(0), "", ""
        for k, z in drops.get(m.group(1), {}).items():
            a = "(uint32_t)c->r[29]" if k == 0 else f"(uint32_t)(c->r[29] + {k})"
            e = re.escape(a)
            keep = f"at_{k} = {a}; ee_rd128(c, at_{k} & ~15u, &old_{k});"
            t, n = re.subn(rf"(ee_wr64s?\(c, {e}, (c->r\[\d+\])\);)", rf"if (ee_noslot) sv_{k}.d[0] = \2; else {{ {keep} \1 }}", t)
            t, n1 = re.subn(rf"(ee_wr32s?\(c, {e}, (c->fpr\[\d+\]\.u)\);)", rf"if (ee_noslot) sv_{k}.w[0] = \2; else {{ {keep} \1 }}", t)
            t, n2 = re.subn(rf"(ee_sqs?\(c, (\d+), {e}\);)", rf"if (ee_noslot) {{ sv_{k}.d[0] = c->r[\2]; sv_{k}.d[1] = c->rh[\2]; }} else {{ {keep} \1 }}", t)
            assert n + n1 + n2, (m.group(1), k)
            t = re.sub(rf"(c->r\[\d+\]) = (ee_rd64\(c, {e}\));", rf"\1 = ee_noslot ? sv_{k}.d[0] : \2;", t)
            t = re.sub(rf"(c->fpr\[\d+\]\.u) = (ee_rd32\(c, {e}\));", rf"\1 = ee_noslot ? sv_{k}.w[0] : \2;", t)
            t = re.sub(rf"(ee_lq\(c, (\d+), {e}\);)", rf"{{ if (ee_noslot) {{ c->r[\2] = sv_{k}.d[0]; c->rh[\2] = sv_{k}.d[1]; }} else \1 }}", t)
            dec += f"  q128 old_{k}, sv_{k}; uint32_t at_{k} = 0;\n"
            w = {4: f"ee_wr32s(c, at_{k}, old_{k}.w[(at_{k} & 15) / 4])", 8: f"ee_wr64s(c, at_{k}, old_{k}.d[(at_{k} & 15) / 8])", 16: f"ee_wr128(c, at_{k}, &old_{k})"}[z]
            back += f"if (at_{k}) {w}; "
        if m.group(1) in drops:         # (a save that was not dropped: the caller's register is still never touched)
            dec += "  uint64_t kr_[9]; uint32_t kf_[12]; ee_kept(c, kr_, kf_, 0, 0);\n"
            back += f"if (ee_noslot) ee_kept(c, kr_, kf_, 1, 0x{0 if LOOSE else wr[m.group(1)]:x}u); "
        if back:
            t = re.sub(r"\breturn;", lambda _: "{ " + back + "return; }", t)
            t = t.replace("{\n", "{\n" + dec, 1)[:-1] + "  " + back + "\n}"
        return t
    return FUNC.sub(one, src)


def sh(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError(" ".join(cmd)[-200:] + "\n" + (r.stdout + r.stderr)[-1500:])
    return r.stdout


def check(path, k):
    base = os.path.splitext(os.path.basename(path))[0]
    w = os.path.join(WORK, base)
    os.makedirs(w, exist_ok=True)
    src = hle_patch.unpatch(open(path, encoding="utf-8", errors="surrogateescape").read())
    path = os.path.join(w, base + "_o.c")
    open(path, "w", encoding="utf-8", errors="surrogateescape").write(src)
    nar = os.path.join(w, base + "_n.c")
    open(nar, "w", encoding="utf-8", errors="surrogateescape").write(src)
    names = DEF.findall(src)
    cc = CC
    if ABI:
        cc = CC + ["-DNARROW_ABI"]
        new = open(os.path.join(ABI[0], base + ".c"), encoding="utf-8", errors="surrogateescape").read()
        done, kept = new.count("abi-dropped"), 0
        abi = {m.group(1) for m in FUNC.finditer(new) if "/* abi-dropped" in m.group(0)}
        wr = written(new)
        FUNC_O.update((m.group(1), m.group(0)) for m in FUNC.finditer(src))
        for p, t in ((path, put_back(TAIL.sub(tail_mark, blank_left(src, new, wr)), new)), (nar, blank_left(new, new, wr))):
            t = TAIL.sub(tail_mark, t)
            t = keep_exact(t, () if LOOSE and p == nar else abi)
            t = POISON.sub(call_marks, t).replace('#include "funcs.h"', '#include "funcs.h"\nextern int ee_noslot; void ee_kept(R5900 *c, uint64_t *r, uint32_t *f, int back, uint32_t not); void ee_poison(R5900 *c); void ee_premark(R5900 *c, uint32_t through); void ee_call_tail(R5900 *c, uint32_t a); void ee_call_none(R5900 *c, uint32_t a);', 1)
            assert "void ee_poison" in t
            if os.environ.get("NCLAB"):         # NCLAB=functions, with NCTRACE=function under test (mock.c): the labels passed, and the registers there
                def lab(m, new=p == nar):
                    fn = t[t.rfind("\nvoid f_", 0, m.start()) + 1:m.start()]
                    if fn[5:15] not in os.environ["NCLAB"]:
                        return m.group(0)
                    if new:
                        ns = [x for x in range(1, 31) if re.search(rf"\br{x} = ", fn.split("\n", 2)[1])]
                        fs = [x for x in range(32) if re.search(rf"\bf{x} = ", fn[:6000].split("EE_PROF")[0])]
                        v = [f"r{x}" for x in ns] + [f"ee_f2u(f{x})" for x in fs]
                    else:
                        o = FUNC.search(t, t.rfind("\nvoid f_", 0, m.start()) + 1).group(0)
                        ns = sorted({int(x) for x in re.findall(r"c->r\[(\d+)\]", o)} - {0, 31})
                        fs = sorted({int(x) for x in re.findall(r"c->fpr\[(\d+)\]", o)})
                        v = [f"c->r[{x}]" for x in ns] + [f"c->fpr[{x}].u" for x in fs]
                    a = "".join(", (unsigned)" + x for x in v)
                    return m.group(0) + f' ee_lab("{m.group(1)}' + "".join(f" r{x}=%x" for x in ns) + "".join(f" f{x}=%x" for x in fs) + f'\\n"{a});'
                t = re.sub(r"\b(L_[0-9a-f]{8}):;", lab, t).replace("extern int ee_noslot; void ee_kept(R5900 *c, uint64_t *r, uint32_t *f, int back, uint32_t not);", "extern int ee_noslot; void ee_kept(R5900 *c, uint64_t *r, uint32_t *f, int back, uint32_t not); void ee_lab(const char *f, ...);", 1)
            open(p, "w", encoding="utf-8", errors="surrogateescape").write(t)
    else:
        done, kept = narrow.narrow_file(nar)
    open(os.path.join(w, "rename.h"), "w").write("".join(f"#define {n} n_{n[2:]}\n" for n in names))
    oo, no = os.path.join(w, "o.o"), os.path.join(w, "n.o")
    sh(cc + ["-c", path, "-o", oo])
    sh(cc + ["-include", os.path.join(w, "rename.h"), "-c", nar, "-o", no])
    und = set()
    for o in (oo, no):
        for l in sh(["nm", "-u", o]).split("\n"):
            if l.strip():
                und.add(l.split()[-1])
    stubs = []
    for s in sorted(und):
        if s.startswith("f_") or s.startswith("hle_"):
            i = f"0x{abs(hash(s)) & 0xffffffff:x}u"
            if ABI and s in ABI[1]["in"]:
                live = ABI[1]["in"][s]
                g = sum(1 << r for r in live if r < 31)
                fm = sum(1 << (r - 32) for r in live if 32 <= r < 64)
                stubs.append(f"void {s}(R5900 *c) {{ stub_abi(c, {i}, 0x{g:x}u, 0x{fm:x}u); }}")
                continue
            stubs.append(f"void {s}(R5900 *c) {{ stub_call(c, {i}); }}")
    tab = os.path.join(w, "tab.c")
    open(tab, "w").write('#include "ee.h"\nvoid stub_call(R5900 *c, uint32_t id); void stub_abi(R5900 *c, uint32_t id, uint32_t gm, uint32_t fm);\n' + "\n".join(stubs) + "\n"
                         + "".join(f"void {n}(R5900 *c); void n_{n[2:]}(R5900 *c);\n" for n in names)
                         + "typedef struct { const char *name; EEFn o, n; } Test;\nconst Test tests[] = {\n"
                         + "".join(f'  {{"{n}", {n}, n_{n[2:]}}},\n' for n in names)
                         + f"}};\nconst int ntests = {len(names)};\n")
    exe = os.path.join(w, "t.exe")
    sh(cc + ["-o", exe, os.path.join(HERE, "mock.c"), oo, no, tab, "-Wl,--stack,268435456"])
    r = subprocess.run([exe, str(k)], capture_output=True, text=True)
    return base, done, kept, r.returncode, r.stdout.strip()


def main():
    args = sys.argv[1:]
    j, k = os.cpu_count() or 4, 20
    global ABI
    while args and args[0] in ("-j", "-k", "--abi"):
        if args[0] == "--abi":
            ABI = (args[1], json.load(open(os.path.join(args[1], "abi.json"))))
            args = args[2:]
            continue
        if args[0] == "-j":
            j = int(args[1])
        else:
            k = int(args[1])
        args = args[2:]
    files = args or sorted(glob.glob(os.path.join(ROOT, "out", "gen_*.c")))
    bad = 0
    with cf.ThreadPoolExecutor(j) as ex:
        for f in cf.as_completed([ex.submit(check, p, k) for p in files]):
            try:
                base, done, kept, rc, out = f.result()
            except Exception as e:  # noqa: BLE001
                print("ERROR", e)
                bad += 1
                continue
            bad += rc != 0
            print(f"{base}: narrowed {done}, kept {kept}: {out}", flush=True)
    if NOBLANK:
        print("left saves not found:", len(NOBLANK), NOBLANK[:6])
    print("files with mismatches or errors:", bad)
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
