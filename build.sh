#!/bin/bash
# Builds the game for Windows. Usage: ./build.sh [compilers at once]
# The game code in out/ and out_abi/ comes first, from your own SLUS_205.65: python tools/generate.py C:/path/to/SLUS_205.65
set -e
J=${1:-8}
mkdir -p build
GEN=${GEN:-out_abi}     # the game code: out_abi, the fast form (online play needs the same on both sides); GEN=out: the plain form
CF="-O1 -std=gnu99 -w -fno-strict-aliasing -Iruntime -Iout"
ls $GEN/gen_*.c out/table.c out/vub_gen.c | xargs -P "$J" -I{} sh -c 'o=build/$(basename {} .c).o; [ "$o" -nt {} ] && [ "$o" -nt runtime/ee.h ] || gcc '"$CF"' -c {} -o "$o" || exit 255'
gcc ${CF/-O1/-O2} -c out/vu1_gen.c -o build/vugen.o
gcc ${CF/-O1/-O2} -c out/vu0_gen.c -o build/vu0gen.o
ls runtime/*.c runtime/net/*.c | xargs -P "$J" -I{} sh -c 'gcc '"${CF/-O1/-O3}"' -include malloc.h "-Dmemalign(a,n)=_aligned_malloc(n,a)" -c {} -o build/rt_$(basename {} .c).o || exit 255'
gcc -o build/con.exe build/*.o -lm -lpthread -lwinmm -lkernel32 -lgdi32 -luser32 -lopengl32 -lws2_32 -liphlpapi -lbcrypt -Wl,--stack,67108864 -mwindows -static
echo "built build/con.exe"
