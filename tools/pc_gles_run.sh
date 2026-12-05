#!/usr/bin/env bash
# WSL: the x86_64 build ($H3/tmp/probe64/halo3_probe) with the GLES renderer on Mesa's software rasteriser (llvmpipe,
# EGL surfaceless: never the PC's GPU), headless in 010_jungle with the walk script.
# Usage: pc_gles_run.sh NAME SECONDS [VAR=value ...]  -> ~/h700/h3logs/NAME.log
set -uo pipefail
name=$1 secs=$2
shift 2
walk_script=$(cd "$(dirname "$0")" && pwd)/device/walk_script.txt
dir=~/h700/h3run-x64
cp -f ~/h700/halo3/tmp/probe64/halo3_probe "$dir/halo3_probe"
cd "$dir"
env LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe EGL_PLATFORM=surfaceless \
    HALO3_DISC=~/h700/h3disc HALO3_DATA="$dir/data-nud" HALO3_NO_UTILITY_DRIVE=1 \
    HALO3_VULKAN=1 HALO3_RENDERER=gles HALO3_RENDERER_FALLBACK=0 HALO3_HEADLESS=1 HALO3_NO_AUDIO=1 \
    HALO3_PROBE_MAP=010_jungle HALO3_SKIP_INTRO=1 HALO3_FRAME_STATS=60 \
    HALO3_INPUT_SCRIPT="$walk_script" \
    HALO3_INPUT_SCRIPT_WAIT_FOR_PLAY=1 "$@" \
    timeout -s INT "$secs" ./halo3_probe > ~/h700/h3logs/"$name".log 2>&1
echo "exit $?"
