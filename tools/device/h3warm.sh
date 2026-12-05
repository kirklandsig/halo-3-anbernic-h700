#!/bin/bash
# On the handheld: warms the GLES program binary cache (<data>/gles_programs) by loading 010_jungle again and again
# (each run compiles the programs the previous one did not reach before the 1 GB filled up) until a run links no new
# program or MAX runs are done. Detached from adb:  setsid nohup /userdata/h3/h3warm.sh [MAX] [SECONDS] >/dev/null 2>&1 &
# Progress: /userdata/h3/runs/warm.log
max=${1:-8} seconds=${2:-240}
log=/userdata/h3/runs/warm.log
echo "warm: $(date) max $max runs of $seconds s" >> "$log"
for i in $(seq 1 "$max"); do
    name=warm$i
    rm -f /userdata/h3/runs/$name.done
    /userdata/h3/h3gles.sh "$name" "$seconds" HALO3_SHADER_PACK=/userdata/h3/h3_glsl.pack HALO3_GLES_LOG_LINKS=1 \
        HALO3_GLES_NO_COMPUTE=1 > /dev/null
    until [ -f /userdata/h3/runs/$name.done ]; do sleep 5; done
    linked=$(grep -c 'linked program' /userdata/h3/runs/$name.log)
    loaded=$(grep -c 'loaded program' /userdata/h3/runs/$name.log)
    end=$(grep 'exit=' /userdata/h3/runs/$name.log)
    fps=$(grep 'FPS' /userdata/h3/runs/$name.log | tail -1 | cut -c1-160)
    echo "run $i: loaded $loaded, linked $linked, $end; cache $(ls /userdata/h3/data/gles_programs | wc -l); $fps" >> "$log"
    [ "$linked" = 0 ] && break
    sleep 5
done
echo "warm: done $(date)" >> "$log"
