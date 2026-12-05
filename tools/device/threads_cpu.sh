#!/bin/bash
# On the handheld: CPU time per thread of halo3_probe over N seconds (default 5), busiest first, and the GPU's load.
#   /userdata/h3/threads_cpu.sh [seconds]
pid=$(pidof halo3_probe)
[ -z "$pid" ] && { echo "not running"; exit 1; }
secs=${1:-5}
snap() { for t in /proc/$pid/task/*; do echo "$(basename $t) $(cut -d' ' -f14,15 $t/stat) $(cat $t/comm)"; done; }
snap > /tmp/threads_a
gpu_a=$(cat /sys/class/devfreq/*gpu*/load 2>/dev/null || cat /sys/devices/platform/*gpu*/devfreq/*/load 2>/dev/null)
sleep "$secs"
snap > /tmp/threads_b
join /tmp/threads_a /tmp/threads_b 2>/dev/null | awk -v s="$secs" '{ d = ($5 + $6) - ($2 + $3); if (d > 0) printf "%6.1f%% %s %s\n", d / s, $1, $4 }' | sort -rn | head -12
echo "gpu load: $gpu_a / $(cat /sys/class/devfreq/*gpu*/load 2>/dev/null || cat /sys/devices/platform/*gpu*/devfreq/*/load 2>/dev/null)"
cat /sys/class/devfreq/*/cur_freq 2>/dev/null | head -3
