"""Makes all generated sources from your own copy of the game's executable (SLUS_205.65, USA). Nothing of the game is in this repository.

usage: python tools/generate.py <SLUS_205.65>
Writes vu/*.bin, vu0/*.bin, out/ and out_abi/ (about 270 MB of C). Then build vita/ with CMake: docs/BUILDING.md."""
import glob
import hashlib
import os
import subprocess
import sys
import time

MD5 = "720e3f4892e0e77eecedf5a922829265"


def main():
    if len(sys.argv) != 2 or not os.path.isfile(sys.argv[1]):
        sys.exit(__doc__)
    elf = os.path.abspath(sys.argv[1])
    os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
    if hashlib.md5(open(elf, "rb").read()).hexdigest() != MD5:
        sys.exit("This is not SLUS_205.65 of the USA disc (md5 " + MD5 + "). Other versions have other addresses and cannot work.")

    def run(tool, *a):
        t = time.time()
        subprocess.run([sys.executable, "-I", "tools/" + tool, *a], check=True)
        print(f"-- {tool}: {time.time() - t:.0f} s", flush=True)

    def gen(d):
        return sorted(glob.glob(d + "/gen_*.c"))

    for d in ("out", "out_abi"):
        os.makedirs(d, exist_ok=True)
        for f in gen(d):
            os.remove(f)
    run("vu_images.py", elf)
    run("emit_c.py", "data", "out", elf, "200")
    run("open_jumps.py", "data", elf)
    run("narrow_abi.py", "-o", "out_abi", *gen("out"))
    run("hle_patch.py", "--native-only", *gen("out"))   # the text patches fit only the form that narrow_abi.py writes
    run("hle_patch.py", *gen("out_abi"))
    run("vu_translate.py", "vu", "out/vu1_gen.c", "vu1")
    run("vu_selregs.py", "out/vu1_gen.c")
    os.environ["VU_CLAMPALL"] = "1"   # VU0 keeps every clamp, as in the released builds: online play needs the same results everywhere
    run("vu_translate.py", "vu0", "out/vu0_gen.c", "vu0")
    run("bench/vub_make.py", "out/vub_gen.c", "copy=out/vu1_gen.c")
    print("done:", len(gen("out")), "files in out,", len(gen("out_abi")), "in out_abi")


if __name__ == "__main__":
    main()
