#!/bin/bash
# On the handheld: GLES runs one after another (detached from adb), each NAME:SECONDS:VAR=value,VAR=value ...
#   setsid nohup /userdata/h3/h3batch.sh "base:200:" "d24:200:HALO3_GLES_DEPTH24=1" >/dev/null 2>&1 &
# Common settings: the shader pack, no compute, a 256 texture cap, 16 MB rings, frame stats every 10 frames (H3_COMMON
# overrides). No HALO3_GLES_PROFILE: its level 1 glFinishes at every pass, which serializes the CPU and the GPU (frame
# time = recording + GPU): measure frame rates without it, and ask for a level per run where it is wanted.
# As a launcher would (and the Halo CE port's does): EmulationStation stopped, the CPU governor on performance and
# the GPU's lowest frequency pinned to its highest for the batch; all three restored at the end.
common=${H3_COMMON:-"HALO3_SHADER_PACK=/userdata/h3/h3_glsl.pack HALO3_GLES_NO_COMPUTE=1 HALO3_GLES_TEXTURE_MAX=256 HALO3_RING_MB=16 HALO3_FRAME_STATS=10"}
cpu=/sys/devices/system/cpu/cpufreq/policy0/scaling_governor
gpu=/sys/class/devfreq/gpu
saved_cpu=$(cat $cpu 2>/dev/null)
saved_gpu=$(cat $gpu/min_freq 2>/dev/null)
es_was_running=0
if pidof emulationstation >/dev/null; then
    es_was_running=1
    /etc/init.d/S31emulationstation stop >/dev/null 2>&1
fi
echo performance > $cpu 2>/dev/null
tr ' ' '\n' < $gpu/available_frequencies 2>/dev/null | sort -n | tail -n 1 > $gpu/min_freq 2>/dev/null
for run in "$@"; do
    name=${run%%:*}
    rest=${run#*:}
    seconds=${rest%%:*}
    vars=${rest#*:}
    while pidof halo3_probe >/dev/null; do sleep 2; done
    /userdata/h3/h3gles.sh "$name" "$seconds" $common ${vars//,/ } >/dev/null
    sleep 5
    while [ ! -f /userdata/h3/runs/$name.done ]; do sleep 3; done
done
[ -n "$saved_cpu" ] && echo "$saved_cpu" > $cpu 2>/dev/null
[ -n "$saved_gpu" ] && echo "$saved_gpu" > $gpu/min_freq 2>/dev/null
[ "$es_was_running" = 1 ] && [ ! -f /userdata/h3/runs/keep_es_stopped ] && /etc/init.d/S31emulationstation start >/dev/null 2>&1
echo done > /userdata/h3/runs/batch.done
