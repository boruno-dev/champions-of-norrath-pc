# Building

The repository has no game code. One script makes it from your own `SLUS_205.65` (USA), then another builds the program.

## You need

- Windows 10 or 11, 64 bit
- **Your `SLUS_205.65`**, MD5 `720e3f4892e0e77eecedf5a922829265` ([how to get it](SETUP.md#2-read-your-disc))
- **Python 3.10 or newer**, nothing to install besides
- **GCC for Windows (MinGW-w64)**, for example [WinLibs](https://winlibs.com) (UCRT, POSIX threads), its `bin` folder in `PATH`
- **Git Bash** (comes with [Git for Windows](https://git-scm.com))
- About 2 GB of free space

## 1. Make the game code

In Git Bash, in this folder:

```bash
python tools/generate.py C:/path/to/SLUS_205.65
```

It checks the file, takes the vector-unit programs out of it, and writes about 270 MB of C to `out/` and `out_abi/`: about 12 minutes.

## 2. Build

```bash
./build.sh 8
```

8 is the number of compilers at once; take your number of processor threads. The result is `build/con.exe`, one file that needs nothing else but
[the two files of the game](SETUP.md#3-put-the-files-together). After a change in `runtime/`, the same command compiles only that part again.

From a console it also takes the two files as arguments: `build/con.exe path/to/SLUS_205.65 path/to/con.iso`.

## What the first script does

1. `vu_images.py`: the VU0 and VU1 microprograms, found by their place in the executable and checked by their hash
2. `emit_c.py`: every PS2 function to one C function (14,869)
3. `open_jumps.py`: which functions reach into others through jump tables
4. `narrow_abi.py`: the same code with registers as C variables and direct memory access
5. `hle_patch.py`: puts the native versions of hot functions in front of the translated ones. **Never skip this:** random maps, wide screens and the frame rate limit need it
6. `vu_translate.py`, `vu_selregs.py`: the microprograms to C

`data/functions.tsv` and `data/jumps.tsv` (where functions begin and end, where jump tables lead) come from Ghidra; `tools/ExportForRecomp.java` is the export script.

## After changing something

**Anything that changes how the game computes:** raise `CN_BUILD` in `runtime/net/conet.h`, so that different builds do not play together online.

## Tests

- `python tests/net_test.py` and `tests/upnp_test.py`: network code
- `tools/narrowcheck/run.py --abi out_abi`: runs each game function in both forms and compares the results
- Environment variables starting with `CON_` switch on logs, pictures and scripted input. They are described where they are read, in `runtime/`.
  `CON_INPUT=<file>` plays a script, `CON_SHOT=<n>` writes every n-th picture, `CON_FPSLOG=1` logs the frame rate.
