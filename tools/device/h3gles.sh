#!/bin/bash
# On the handheld: h3run.sh with the GLES renderer in 010_jungle (headless, walk script), detached from adb.
#   h3gles.sh NAME SECONDS [VAR=value ...]    e.g. h3gles.sh glesmali1 240 HALO3_GLES_SPIRV=1
name=$1 seconds=$2; shift 2
# the handheld's settings: 640x360 (the 720x720 screen shows 720x405 of 16:9), textures stored at 512 at most, 16 MB
# upload rings (later VAR=value arguments override them)
export H3_ENV="HALO3_VULKAN=1 HALO3_RENDERER=gles HALO3_RENDERER_FALLBACK=0 HALO3_NO_UTILITY_DRIVE=1
 HALO3_RESOLUTION=640x360 HALO3_GLES_TEXTURE_MAX=512 HALO3_RING_MB=16
 HALO3_PROBE_MAP=010_jungle HALO3_SKIP_INTRO=1 HALO3_FRAME_STATS=60 HALO3_INPUT_SCRIPT=/userdata/h3/walk_script.txt
 HALO3_INPUT_SCRIPT_WAIT_FOR_PLAY=1 $*"
setsid nohup /userdata/h3/h3run.sh "$name" "$seconds" >/dev/null 2>&1 < /dev/null &
sleep 2 # adb ends the session when this returns: let the run get going first
echo "started $name"
