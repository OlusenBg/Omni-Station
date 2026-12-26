#!/bin/sh
# Host build of the vic-fast test (agent AW). Needs the CPM cache (fmt, boost headers) of the eden
# tree and the system ffmpeg headers/libavutil. -march=btver2 = the PS4's Jaguar ISA.
set -e
cd "$(dirname "$0")"
EDEN=../../eden
C=$EDEN/.cache/cpm
BI=""
for d in $C/boost/boost-*/libs/*/include $C/boost/boost-*/libs/numeric/*/include; do BI="$BI -isystem $d"; done
python3 gen_reference.py
${CXX:-clang++} -std=c++20 -O2 -march=btver2 -DARCHITECTURE_x86_64 -I$EDEN/src -isystem $C/fmt/*/include $BI \
    -isystem $(echo $C/vulkanheaders/*/include) -Wall -Wextra -Wshadow -Wconversion -Wno-sign-conversion \
    -Wno-unused-parameter -Wno-ignored-attributes -Wno-unused-private-field \
    vic_fast_test.cpp -o vic_fast_test -lavutil -lpthread
echo built ./vic_fast_test
