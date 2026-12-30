"""Takes the VU0 / VU1 microprograms out of the game's own executable: vu/img_<hash>.bin and vu0/img_<hash>.bin for tools/vu_translate.py.

The game keeps its microcode as VIF packets in SLUS_205.65; the pieces below (place in VU code memory, place in the file, length) are what
is in code memory once the game has uploaded them: the main program and one of the overlays it swaps above 0x3cd0. The name of an image is the
hash the runtime looks it up by (runtime/vu.c vu1_code_hash), so a wrong executable is noticed here.
usage: python -I tools/vu_images.py <SLUS_205.65>"""
import os
import struct
import sys

MAIN = [(i * 0x800, 0x21c7a0 + i * 0x808, 0x800) for i in range(7)] + [(0x3800, 0x21ffd8, 0x260)]
IMAGES = [  # folder, hash, size of code memory, pieces
    ("vu", "f3ad07d166293e02", 0x4000, MAIN),
    ("vu", "3b36956f7ca2136b", 0x4000, MAIN + [(0x3cd0, 0x234df0, 0x330)]),
    ("vu", "768edc5a61221fd9", 0x4000, MAIN + [(0x3cf0, 0x235450, 0x308)]),
    ("vu", "ca19e25b518d5afa", 0x4000, MAIN + [(0x3cd0, 0x235120, 0x328)]),
    ("vu0", "d4c5a60a5051a3cb", 0x1000, [(0, 0x21c520, 0x268)]),
]


def main():
    elf = open(sys.argv[1], "rb").read()
    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
    for d, name, size, pieces in IMAGES:
        b = bytearray(size)
        for at, src, n in pieces:
            b[at:at + n] = elf[src:src + n]
        h = 0xcbf29ce484222325
        for w in struct.unpack("<%dI" % (size // 4), b):
            h = (h ^ w) * 0x100000001b3 & 0xffffffffffffffff
        if len(b) != size or "%016x" % h != name:
            sys.exit(f"{d}/{name}: got {h:016x}: this is not the USA version's SLUS_205.65")
        with open(os.path.join(root, d, f"img_{name}.bin"), "wb") as f:
            f.write(b)
    print(len(IMAGES), "VU images")


if __name__ == "__main__":
    main()
