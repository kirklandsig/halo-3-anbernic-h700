#!/bin/bash
# On the handheld: every 0.5 s while halo3_probe runs: uptime, RssAnon, RssFile, RssShmem (kB, /proc/PID/status),
# the Mali driver's GPU pages, MemAvailable (kB). -> /userdata/h3/runs/NAME.rss
#   setsid nohup /userdata/h3/rss_watch.sh NAME >/dev/null 2>&1 &
out=/userdata/h3/runs/$1.rss
: > "$out"
for i in $(seq 1 200); do
    pid=$(pidof halo3_probe)
    [ -n "$pid" ] && break
    sleep 0.5
done
[ -z "$pid" ] && exit 0
while kill -0 "$pid" 2>/dev/null; do
    echo "$(cut -d' ' -f1 /proc/uptime) $(awk '/^RssAnon|^RssFile|^RssShmem/ {printf "%s ", $2}' /proc/$pid/status)$(head -1 /sys/kernel/debug/mali0/gpu_memory 2>/dev/null | awk '{print $2}') $(awk '/^MemAvailable/ {print $2}' /proc/meminfo)" >> "$out"
    sleep 0.5
done
