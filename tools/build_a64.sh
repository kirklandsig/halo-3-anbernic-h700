#!/usr/bin/env bash
# WSL: configure (once) and compile the ARM64 objects. Usage: build_a64.sh [ninja options] [targets]
# With no target names it builds the object libraries only; `halo3` (the ALL target) also runs the stage-1 link, which
# needs the retail image (HALO3_TRIAL_ONLY=1 stops it after the trial link).
set -euo pipefail
. "$(dirname "$0")/env.sh"
if [ ! -f "$H3B/build.ninja" ]; then
  cmake -S "$H3/port/build" -B "$H3B" -G Ninja --toolchain "$H3/port/build/toolchains/aarch64-linux-gnu.cmake" \
    -DHALO3_FREETYPE_INCLUDE_DIR="$H3_FREETYPE_INCLUDE" ${HALO3_RETAIL_PE:+-DHALO3_RETAIL_PE="$HALO3_RETAIL_PE"}
fi
targets=0
for a in "$@"; do
  case $a in -*|[0-9]*) ;; *) targets=1 ;; esac
done
[ "$targets" = 1 ] || set -- "$@" halo3_game halo3_sdk halo3_runtime halo3_data halo3_gpu
ninja -C "$H3B" -j "${JOBS:-14}" "$@"
