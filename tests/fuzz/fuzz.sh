#!/bin/sh
# SPDX-License-Identifier: LGPL-2.1-or-later
# Copyright (C) 2026 defcom5-rockchip
# Fuzz the header writers and slice-header readers under AddressSanitizer and UBSan.  No board, MPP or GPU needed: any
# PC with clang, its compiler-rt and libva-dev.
#   usage: [FUZZ_OUT=<dir>] tests/fuzz/fuzz.sh [seconds per target and mode, default 60]
# Binaries, corpora and logs go to FUZZ_OUT, or to a new temporary directory, named at the end.
# "valid" keeps the VA-API parameters inside what a conforming parser hands over (slice bytes stay arbitrary) and must
# be silent.  "raw" is arbitrary bytes and must not crash; UBSan still reports signed overflow of picture order counts
# near the int32 limits in hevc.c (known, no memory access depends on it).  Any other report fails the run.
set -eu
cd "$(dirname "$0")/../.."
SECS=${1:-60}; OUT=${FUZZ_OUT:-$(mktemp -d)}; mkdir -p "$OUT"
F="-g -O1 -fsanitize=fuzzer,address,undefined -Isrc -Isrc/av1 -DGST_USE_UNSTABLE_API -w"
rc=0
for t in av1 hevc h264; do
  case $t in
    av1)  SRC="src/av1.c src/av1/gstav1bitwriter.c src/av1/gstcompat.c" ;;
    hevc) SRC="src/hevc.c src/h264.c" ;;
    h264) SRC="src/h264.c" ;;
  esac
  for m in valid raw; do
    D=; [ $m = valid ] && D=-DVALID
    clang $F $D tests/fuzz/fz_$t.c $SRC -o "$OUT/${t}_$m"
    mkdir -p "$OUT/corpus_${t}_$m"
    log="$OUT/${t}_$m.log"
    if "$OUT/${t}_$m" -max_total_time="$SECS" -max_len=4096 -artifact_prefix="$OUT/crash_${t}_${m}_" "$OUT/corpus_${t}_$m" >"$log" 2>&1
    then n=$(grep -c 'runtime error' "$log" || true); k=0
         [ $m = valid ] || k=$(grep -c 'src/hevc\.c:[0-9:]* runtime error: signed integer overflow' "$log" || true)
         echo "$t $m: no crash, $n UBSan reports ($k known)"; [ "$n" = "$k" ] || rc=1
    else echo "$t $m: CRASH, see $log"; rc=1; fi
  done
done
echo "output in $OUT"
exit $rc
