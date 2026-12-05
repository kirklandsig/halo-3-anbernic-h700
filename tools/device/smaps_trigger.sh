#!/bin/bash
# On the handheld: every 0.1 s while halo3_probe runs, its RssAnon; each time it first exceeds the next threshold
# (kB, default 150000 220000 290000 360000), a full /proc/PID/smaps copy -> /userdata/h3/runs/NAME.anon<kB>.smaps
#   setsid nohup /userdata/h3/smaps_trigger.sh NAME [kB ...] >/dev/null 2>&1 &
name=$1
shift
thresholds=${*:-150000 220000 290000 360000}
for i in $(seq 1 200); do
    pid=$(pidof halo3_probe)
    [ -n "$pid" ] && break
    sleep 0.5
done
[ -z "$pid" ] && exit 0
for t in $thresholds; do
    while kill -0 "$pid" 2>/dev/null; do
        anon=$(awk '/^RssAnon/ {print $2}' /proc/$pid/status)
        if [ "${anon:-0}" -gt "$t" ]; then
            cat /proc/$pid/smaps > /userdata/h3/runs/$name.anon$t.smaps 2>/dev/null
            break
        fi
        sleep 0.1
    done
done
