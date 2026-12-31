#!/bin/bash
# Builds the game for the system it runs on: Windows (Git Bash, MinGW-w64), Linux or macOS. Usage: ./build.sh [compilers at once]
# The game code in out/ and out_abi/ comes first, from your own SLUS_205.65: python tools/generate.py path/to/SLUS_205.65
# CC=clang ./build.sh: another compiler; B=folder: where the result goes (build)
set -e
cd "$(dirname "$0")"
J=${1:-8} B=${B:-build}
GEN=${GEN:-out_abi}     # the game code: out_abi, the fast form (online play needs the same on both sides); GEN=out: the plain form
[ -f out/table.c ] && ls $GEN/gen_*.c > /dev/null 2>&1 || { echo "No game code yet. First: python3 tools/generate.py path/to/SLUS_205.65"; exit 1; }
mkdir -p "$B"
CF="-std=gnu99 -w -fno-strict-aliasing -Iruntime -Iout" RF="" SYS=$(uname -s)
case "$SYS" in
MINGW*|MSYS*|CYGWIN*) SYS=Windows CC=${CC:-gcc};;
Linux|Darwin)
    CC=${CC:-cc}
    # the same results on every processor (online play compares them): no fused multiply-add, char with a sign
    CF="$CF -ffp-contract=off -fsigned-char -include runtime/unix.h"
    if ! SDL=$(sdl2-config --cflags 2>/dev/null) || ! SDLL=$(sdl2-config --libs 2>/dev/null); then echo "SDL2 is missing: see docs/BUILDING.md"; exit 1; fi
    if "$CC" --version 2>/dev/null | grep -qi clang; then CF="$CF -Wno-everything -fbracket-depth=4096"; fi
    if [ $SYS = Darwin ]; then CF="$CF -Iruntime/mac"; fi
    RF="$SDL";;
*) echo "This script knows Windows, Linux and macOS, not $SYS"; exit 1;;
esac
export CC CF RF B SYS
# one compiler per file, "$J" at once. Game code only again when it or ee.h changed
ls $GEN/gen_*.c out/table.c out/vub_gen.c | xargs -P "$J" -n 1 sh -c 'o="$B/$(basename "$1" .c).o"; [ "$o" -nt "$1" ] && [ "$o" -nt runtime/ee.h ] || $CC -O1 $CF -c "$1" -o "$o" || exit 255' _
$CC -O2 $CF -c out/vu1_gen.c -o "$B/vugen.o" & $CC -O2 $CF -c out/vu0_gen.c -o "$B/vu0gen.o"; wait $!
if [ $SYS = Windows ]; then
    ls runtime/*.c runtime/net/*.c | xargs -P "$J" -n 1 sh -c '$CC -O3 $CF -include malloc.h "-Dmemalign(a,n)=_aligned_malloc(n,a)" -c "$1" -o "$B/rt_$(basename "$1" .c).o" || exit 255' _
    windres icon/conr.rc "$B/icon.o" || exit 1
    $CC -o "$B/conr.exe" "$B"/*.o -lm -lpthread -lwinmm -lkernel32 -lgdi32 -luser32 -lopengl32 -lws2_32 -liphlpapi -lbcrypt -Wl,--stack,67108864 -mwindows -static
    echo "built $B/conr.exe"; exit
fi
ls runtime/*.c runtime/net/*.c | xargs -P "$J" -n 1 sh -c '$CC -O3 $CF $RF -c "$1" -o "$B/rt_$(basename "$1" .c).o" || exit 255' _
if [ $SYS = Linux ]; then
    $CC -o "$B/conr" "$B"/*.o $SDLL -lGL -lm -lpthread; echo "built $B/conr"; exit
fi
$CC -o "$B/conr" "$B"/*.o $SDLL -framework OpenGL -lm -lpthread
A="$B/Champions of Norrath.app"; mkdir -p "$A/Contents/MacOS" "$A/Contents/Resources"; cp icon/conr.icns "$A/Contents/Resources/"; cp "$B/conr" "$A/Contents/MacOS/conr"
cat > "$A/Contents/Info.plist" <<'P'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleName</key><string>Champions of Norrath</string>
<key>CFBundleIdentifier</key><string>local.champions-of-norrath</string>
<key>CFBundleExecutable</key><string>conr</string>
<key>CFBundleIconFile</key><string>conr</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleVersion</key><string>1</string>
<key>CFBundleShortVersionString</key><string>1</string>
<key>NSHighResolutionCapable</key><true/>
<key>NSMicrophoneUsageDescription</key><string>Voice chat with the other players of an online session.</string>
<key>NSLocalNetworkUsageDescription</key><string>Finds online sessions of other players on the same network.</string>
</dict></plist>
P
codesign --force -s - "$A"      # signed for this Mac only
echo "built $A"
