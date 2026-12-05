#!/bin/bash
# On the handheld: every 3 s while halo3_probe runs, its resident memory summed by mapping name (kB: Rss, Anonymous,
# mapping count; names over 4 MB), the eight largest anonymous mappings (kB resident / size), the Mali driver's own GPU
# memory counter (pages), MemAvailable. -> /userdata/h3/runs/NAME.smaps
#   setsid nohup /userdata/h3/smaps_watch.sh NAME >/dev/null 2>&1 &
out=/userdata/h3/runs/$1.smaps
: > "$out"
for i in $(seq 1 100); do
    pid=$(pidof halo3_probe)
    [ -n "$pid" ] && break
    sleep 1
done
[ -z "$pid" ] && exit 0
while kill -0 "$pid" 2>/dev/null; do
    {
        echo "== $(cut -d' ' -f1 /proc/uptime) MemAvailable $(awk '/^MemAvailable/ {print $2}' /proc/meminfo) VmRSS $(awk '/^VmRSS/ {print $2}' /proc/$pid/status) threads $(ls /proc/$pid/task | wc -l)"
        awk '/^[0-9a-f]+-[0-9a-f]+ / { path = $6 == "" ? "[anon]" : $6; count[path]++ }
             /^Rss:/ { rss[path] += $2 } /^Anonymous:/ { anon[path] += $2 }
             END { for (p in rss) if (rss[p] > 4096) printf "%8d %8d %5d %s\n", rss[p], anon[p], count[p], p }' \
            /proc/$pid/smaps | sort -rn
        awk '/^[0-9a-f]+-[0-9a-f]+ / { range = $1; path = $6 } /^Size:/ { size = $2 }
             /^Rss:/ { if (path == "") printf "  anon %8d of %8d %s\n", $2, size, range }' /proc/$pid/smaps | sort -k2 -rn | head -8
        cat /sys/kernel/debug/mali0/gpu_memory 2>/dev/null | head -1
    } >> "$out"
    sleep 3
done
