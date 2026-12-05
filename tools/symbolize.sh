#!/usr/bin/env bash
# WSL: symbolize halo3_probe offsets (as logged by biglog: "halo3_probe+<hex>") for the ARM64 build.
#   tools/symbolize.sh 1f05d0 327cb4 ...
B=${HALO3_BINARY:-$HOME/h700/halo3/tmp/probe64-a64/halo3_probe}
L=/usr/lib/llvm-22/bin
"$L/llvm-readelf" -l "$B" | grep -m2 LOAD
base=$((${HALO3_BASE:-0x200000}))
for o in "$@"; do
    printf '%s ' "$o"
    "$L/llvm-addr2line" -f -C -i -e "$B" $(printf 0x%x $((0x$o + base))) | paste -sd' '
done
