#!/usr/bin/env bash
# WSL: the playable binary. Compiles what changed, runs the stage-1 link (needs local/reference/default.pe), then
# probe64.sh's final link. Usage: link_a64.sh [a64|x64ref] [ninja options]
#   a64     (default) the H700 build  -> $H3/tmp/probe64-a64/halo3_probe
#   x64ref  the x86_64 reference build (PC tests with Mesa) -> $H3/tmp/probe64/halo3_probe
set -euo pipefail
. "$(dirname "$0")/env.sh"
build="$H3B"
if [ "${1:-}" = x64ref ]; then build="$H3/build-pc/x64ref"; shift; elif [ "${1:-}" = a64 ]; then shift; fi
ninja -C "$build" -j "${JOBS:-14}" "$@" halo3
cd "$H3"
PROBE64_BUILD="$build" bash port/probe/probe64.sh
