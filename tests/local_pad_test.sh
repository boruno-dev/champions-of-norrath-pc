#!/usr/bin/env bash
# MinGW, after build.sh. Link the game input routine and the real IOP stubs.
set -eu
B=${B:-build}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
objcopy --redefine-sym main=game_main "$B/rt_ee.o" "$tmp/ee.o"
objects=()
for file in "$B"/*.o; do
    case "$file" in */rt_ee.o|*/rt_win_input.o) continue;; esac
    objects+=("$file")
done
gcc -O2 -std=gnu99 -Iruntime -Iout tests/local_pad_test.c "$tmp/ee.o" "${objects[@]}" \
    -lm -lpthread -lwinmm -lkernel32 -lgdi32 -luser32 -lopengl32 -lws2_32 -liphlpapi -lbcrypt \
    -static -o "$tmp/test.exe"
"$tmp/test.exe"
gcc -O2 tests/ds4_test.c -o "$tmp/ds4.exe"
"$tmp/ds4.exe"
