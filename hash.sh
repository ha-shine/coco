#!/bin/bash
set -euo pipefail
for spec in sse:SSE2 avx2:AVX2 avx512:AVX512; do
  clang-18 -march=native -O3 -I/usr/lib/llvm-18/include -c hash.c -o "${spec%:*}.o" -DVARIANT="${spec%:*}" -DXXH_VECTOR=XXH_"${spec#*:}"
done
clang-18 -O3 -march=native -I/usr/lib/llvm-18/include hash.c sse.o avx2.o avx512.o -o hash -L/usr/lib/llvm-18/lib -lLLVM-18
taskset -c "${CORE:-6}" ./hash
