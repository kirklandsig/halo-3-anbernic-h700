#!/bin/bash
# On the handheld: one headless (null GPU) run of the native ARM64 build, with a memory sampler.
#   h3run.sh NAME SECONDS [game args...]      e.g. h3run.sh jungle1 300 --map 010_jungle --frame-stats 30
# Start it detached from adb (it outlives the adb shell):
#   setsid nohup /userdata/h3/h3run.sh jungle1 300 --map 010_jungle --frame-stats 30 >/dev/null 2>&1 &
# Writes /userdata/h3/runs/NAME.{log,mem,done}. Extra environment: H3_ENV="VAR=value ..." (e.g. PORT_WATCHDOG=120).
name=$1 seconds=$2; shift 2
H=/userdata/h3
R=$H/runs; mkdir -p "$R" "$H/data"
rm -f "$R/$name.log" "$R/$name.mem" "$R/$name.done"
cd "$H" || exit 1
export HALO3_DISC=$H/h3disc HALO3_DATA=$H/data HALO3_VULKAN=0 HALO3_HEADLESS=1 HALO3_NO_AUDIO=1
for kv in ${H3_ENV:-}; do export "$kv"; done
{ echo "run $name: $(date) seconds=$seconds args=$*"; echo "env: H3_ENV=${H3_ENV:-}"; uname -r
  cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq
  cat /sys/class/thermal/thermal_zone0/temp; free -m; } > "$R/$name.log" 2>&1
start=$(date +%s)
./halo3_probe "$@" >> "$R/$name.log" 2>&1 &
pid=$!
# memory and temperature every 2 s: uptime, the game's VmRSS (kB), MemAvailable (kB), SoC temperature (m°C)
( while kill -0 "$pid" 2>/dev/null; do
    printf '%s %s %s %s\n' "$(cut -d' ' -f1 /proc/uptime)" \
      "$(awk '/^VmRSS/ {print $2}' /proc/$pid/status 2>/dev/null)" \
      "$(awk '/^MemAvailable/ {print $2}' /proc/meminfo)" "$(cat /sys/class/thermal/thermal_zone0/temp)"
    sleep 2
  done ) > "$R/$name.mem" &
( sleep "$seconds"; kill -INT "$pid" 2>/dev/null; sleep 5; kill -KILL "$pid" 2>/dev/null ) &
killer=$!
wait "$pid"; code=$?
kill "$killer" 2>/dev/null
echo "exit=$code after $(( $(date +%s) - start )) s" >> "$R/$name.log"
dmesg | tail -20 | grep -i -E "oom|killed|segfault|mali" >> "$R/$name.log"
echo done > "$R/$name.done"
