"""Builds the code-generation benchmark for the Vita / Vita3K (mock.c with NARROW_BENCH): the given generated files in several
variants (as emitted / tools/narrow.py, compiler flags), plus stubs for everything else they call. Title CONB00001 (installs
next to the game). Every variant runs the same functions from the same start states; the app checks that all end with the
same calls, stores and RAM, and writes the times to ux0:data/conr/bench.txt.

usage: python bench.py <build dir> <narrow_abi.py output dir> [--old <another one>] <gen files...>; then in <build dir>: cmake -G Ninja . && ninja"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.dirname(HERE))
import hle_patch  # noqa: E402
import narrow  # noqa: E402

DEF = re.compile(r"^void (f_[0-9a-f]{8})\(R5900 \*c\) \{", re.M)
REF = re.compile(r"\b((?:f_[0-9a-f]{8})|(?:hle_\w+))\(c\)")

# prefix, source, compiler flags, name
VARIANTS = [
    ("o", "emit", "-O3", "as emitted, -O3 (the game until 22 Dec)"),
    ("b", "old", "-O2", "calling convention, every access checked, -O2"),
    ("c", "abi", "-O2", "calling convention, host pointers, -O2"),
    ("d", "abi", "-O2 -fno-tree-vectorize", "the same, -O2 without vectorizing"),
    ("s", "abi", "-Os", "the same, -Os"),
    ("a", "abi", "-O3", "the same, -O3"),
]       # (also: "narrow", tools/narrow.py)


def main():
    out, abi, files = sys.argv[1], sys.argv[2], sys.argv[3:]
    old = abi
    if files[0] == "--old":
        old, files = files[1], files[2:]
    kinds = {v[1] for v in VARIANTS}
    os.makedirs(out, exist_ok=True)
    defined, refs, srcs = [], set(), {v[0]: [] for v in VARIANTS}
    narrow.FPR = True
    for p in files:
        src = hle_patch.unpatch(open(p, encoding="utf-8", errors="surrogateescape").read())
        defined += DEF.findall(src)
        refs |= set(REF.findall(src))
        text = {"emit": src}
        if "narrow" in kinds:
            nar = os.path.join(out, os.path.basename(p)[:-2] + "_narrow.c")
            open(nar, "w", encoding="utf-8", errors="surrogateescape").write(src)
            print(os.path.basename(p), "narrowed %d, kept %d" % narrow.narrow_file(nar))
            text["narrow"] = open(nar, encoding="utf-8", errors="surrogateescape").read()
        for kind, d in (("abi", abi), ("old", old)):
            text[kind] = hle_patch.unpatch(open(os.path.join(d, os.path.basename(p)), encoding="utf-8", errors="surrogateescape").read())
        for pre, kind, _, _ in VARIANTS:             # one copy per variant: CMake takes flags per source file
            q = os.path.join(out, os.path.basename(p)[:-2] + f"_{pre}.c")
            open(q, "w", encoding="utf-8", errors="surrogateescape").write(text[kind])
            srcs[pre].append(q)
    ds = set(defined)
    for pre, _, _, _ in VARIANTS:
        open(os.path.join(out, f"rename_{pre}.h"), "w").write("".join(f"#define {n} {pre}_{n[2:]}\n#define {n}_s {pre}_{n[2:]}_s\n" for n in defined))
    stubs = [f"void {s}(R5900 *c) {{ stub_call(c, 0x{k:x}u); }}" for k, s in enumerate(sorted(refs - ds))]
    pres = [v[0] for v in VARIANTS]
    open(os.path.join(out, "tab.c"), "w").write(
        '#include "ee.h"\nvoid stub_call(R5900 *c, uint32_t id);\n' + "\n".join(stubs) + "\n"
        + "".join(" ".join(f"void {p}_{n[2:]}(R5900 *c);" for p in pres) + "\n" for n in defined)
        + f"const int nvar = {len(VARIANTS)};\nconst char *const vnames[] = {{"
        + ", ".join(f'"{v[3]}"' for v in VARIANTS) + "};\n"
        + "typedef struct { const char *name; EEFn v[8]; } Test;\nconst Test tests[] = {\n"
        + "".join(f'  {{"{n}", {{' + ", ".join(f"{p}_{n[2:]}" for p in pres) + "}},\n" for n in defined)
        + f"}};\nconst int ntests = {len(defined)};\n")
    fw = lambda p: p.replace("\\", "/")
    props = "".join(
        f'set_source_files_properties({" ".join(fw(q) for q in srcs[pre])} PROPERTIES COMPILE_FLAGS '
        f'"{flags} -include {fw(os.path.abspath(out))}/rename_{pre}.h")\n' for pre, _, flags, _ in VARIANTS)
    allsrc = " ".join(fw(q) for pre in pres for q in srcs[pre])
    open(os.path.join(out, "CMakeLists.txt"), "w").write(f"""cmake_minimum_required(VERSION 3.16)
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  set(CMAKE_TOOLCHAIN_FILE "$ENV{{VITASDK}}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
endif()
project(conbench C)
include("$ENV{{VITASDK}}/share/vita.cmake" REQUIRED)
set(CMAKE_BUILD_TYPE "")
set(CMAKE_C_FLAGS "${{CMAKE_C_FLAGS}} -std=gnu99 -w -fno-strict-aliasing -mcpu=cortex-a9 -mfpu=neon -DNDEBUG -DCON_NARROW_TEST")
include_directories({fw(ROOT)}/runtime {fw(ROOT)}/out)
{props}set_source_files_properties({fw(HERE)}/mock.c tab.c PROPERTIES COMPILE_FLAGS "-O2")
set_source_files_properties({fw(HERE)}/mock.c PROPERTIES COMPILE_DEFINITIONS NARROW_BENCH=1)
add_executable(conbench {allsrc} tab.c {fw(HERE)}/mock.c)
target_link_libraries(conbench SceLibKernel_stub m c)
vita_create_self(eboot.bin conbench UNSAFE)
vita_create_vpk(conbench.vpk CONB00001 eboot.bin VERSION 01.00 NAME "codegen bench")
""")


if __name__ == "__main__":
    main()
