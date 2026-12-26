#!/bin/sh
# Host tests for 1.1.0 emutls-fast and memcpy-128 (agent AY). Run from anywhere: sh run.sh
set -e
D=$(cd "$(dirname "$0")" && pwd)
P="$D/../../eden/externals/ps4sup"
T=$(mktemp -d)
# emutls-fast: emutls.c built native-TLS (as on the PS4), the test with emulated TLS so every
# thread_local goes through it. 9600 threads in waves (TCB reuse), thread_local destructors and
# pthread key destructors touching TLS at thread exit, array growth; on and off; ASan and TSan.
clang -O2 -fno-emulated-tls -c "$P/emutls.c" -o "$T/e.o"
clang++ -O2 -std=c++20 -femulated-tls "$D/emutls_test.cpp" "$T/e.o" -o "$T/emutls_test" -lpthread
"$T/emutls_test" 300 32
EDEN_EMUTLS_FAST_OFF=1 "$T/emutls_test" 300 32
clang -O1 -g -fsanitize=address -fno-emulated-tls -c "$P/emutls.c" -o "$T/ea.o"
clang++ -O1 -g -fsanitize=address -std=c++20 -femulated-tls "$D/emutls_test.cpp" "$T/ea.o" -o "$T/emutls_asan" -lpthread
ASAN_OPTIONS=detect_leaks=0 "$T/emutls_asan" 30 32
clang -O1 -g -fsanitize=thread -fno-emulated-tls -c "$P/emutls.c" -o "$T/et.o"
clang++ -O1 -g -fsanitize=thread -std=c++20 -femulated-tls "$D/emutls_test.cpp" "$T/et.o" -o "$T/emutls_tsan" -lpthread
"$T/emutls_tsan" 20 16
# memcpy-128: every size 0..4096 x source/destination offsets, memmove overlaps both ways.
R="-Dmemcpy=t_memcpy -Dmemmove=t_memmove -Dmemset=t_memset -Dmemcmp=t_memcmp -Dbcmp=t_bcmp"
clang -O2 -march=btver2 -mtune=btver2 -fno-builtin $R -c "$P/dps4/ps4_string.c" -o "$T/s.o"
clang -O2 -fno-builtin "$D/memcpy_test.c" "$T/s.o" -o "$T/memcpy_test"
"$T/memcpy_test"
EDEN_MEMCPY_128_OFF=1 "$T/memcpy_test"
clang -O1 -g -fsanitize=address -march=btver2 -fno-builtin $R -c "$P/dps4/ps4_string.c" -o "$T/sa.o"
clang -O1 -g -fsanitize=address -fno-builtin "$D/memcpy_test.c" "$T/sa.o" -o "$T/memcpy_asan"
"$T/memcpy_asan"
rm -rf "$T"
echo "all passed"
