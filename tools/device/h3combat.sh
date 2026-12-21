#!/bin/bash
# On the handheld: one on-screen run with the player's settings (launch_play.sh), a scripted firefight and the
# frame-aware profiler, detached from adb. EmulationStation is stopped for the run and started again after.
#   setsid nohup /userdata/h3/h3combat.sh NAME SECONDS MAP SCRIPT_FILE [VAR=value ...] > /dev/null 2>&1 < /dev/null &
# Writes /userdata/h3/runs/NAME.{log,bin,mem,done}. Without SCRIPT_FILE ("-") the game takes the real controller.
name=$1 seconds=$2 map=$3 script=$4
shift 4
H=/userdata/h3
R=$H/runs
mkdir -p "$R"
rm -f "$R/$name.log" "$R/$name.bin" "$R/$name.mem" "$R/$name.done"
# an EmulationStation start still in progress (a previous run's restart) must settle first
for i in 1 2 3 4 5 6 7 8 9 10; do pidof -x S31emulationstation >/dev/null || break; sleep 2; done
es_was_running=0
# KEEP_ES=1: EmulationStation stays up (the memory a run from the menu has: ~80 MB less). Do not use it while anyone
# watches: ES keeps playing its music and drawing over the game (a real launch from ES goes quiet), and its GPU use
# skews the numbers. For a batch, `touch $R/keep_es_stopped` instead (session_tools/2026-12-10/batch70.sh).
[ -n "${KEEP_ES:-}" ] && export HALO3_KEEP_ES=1 # launch_play.sh closes a running ES otherwise
if [ -z "${KEEP_ES:-}" ] && pidof emulationstation >/dev/null; then
    es_was_running=1
    /etc/init.d/S31emulationstation stop >/dev/null 2>&1
    sleep 2
fi
# the launcher, logging to this run's file instead of play.log
sed -e "s|\"\$H/play.log\"|\"$R/$name.log\"|g" \
    -e "s|^trap 'kill -TERM|trap 'echo \"launcher: signalled\"; kill -TERM|" "$H/launch_play.sh" > "$R/launch_$name.sh"
# without a profile: NOPROF=1
[ -n "${NOPROF:-}" ] && PRELOAD= || PRELOAD=$H/slowprof.so
chmod +x "$R/launch_$name.sh"
export LD_PRELOAD=$PRELOAD SLOWPROF_FILE=$R/$name.bin HALO3_FRAME_TRACE=${FRAME_TRACE_MS:-45}
if [ "$script" != "-" ]; then
    export HALO3_INPUT_SCRIPT=$(cat "$script") HALO3_INPUT_SCRIPT_WAIT_FOR_PLAY=1
fi
for kv in "$@"; do export "$kv"; done
"$R/launch_$name.sh" "$map" &
launcher=$!
sleep 3
pid=$(pidof halo3_probe)
( while kill -0 "$launcher" 2>/dev/null; do
    printf '%s %s %s %s\n' "$(cut -d' ' -f1 /proc/uptime)" \
      "$(awk '/^VmRSS/ {print $2}' /proc/$pid/status 2>/dev/null)" \
      "$(awk '/^MemAvailable/ {print $2}' /proc/meminfo)" "$(cat /sys/class/thermal/thermal_zone0/temp)"
    sleep 2
  done ) > "$R/$name.mem" &
( sleep "$seconds"; kill -TERM "$launcher" 2>/dev/null; sleep 8; kill -KILL $(pidof halo3_probe) 2>/dev/null ) &
killer=$!
wait "$launcher"
kill "$killer" 2>/dev/null
while pidof halo3_probe >/dev/null; do sleep 1; done
unset LD_PRELOAD SLOWPROF_FILE HALO3_FRAME_TRACE HALO3_INPUT_SCRIPT HALO3_INPUT_SCRIPT_WAIT_FOR_PLAY
dmesg | tail -20 | grep -i -E "oom|killed|segfault|mali" >> "$R/$name.log"
if [ "$es_was_running" = 1 ] && [ ! -f "$R/keep_es_stopped" ]; then
    env -i PATH=/usr/sbin:/usr/bin:/sbin:/bin HOME=/userdata/system \
        start-stop-daemon -S -b -m -p /tmp/es_start.pid --startas /bin/sh -- -c \
        "/etc/init.d/S31emulationstation start > /tmp/es_start.log 2>&1"
fi
echo done > "$R/$name.done"
