#!/bin/bash
# On the handheld: after the running batch ends (runs/batch.done), install halo3_probe.new if there is one and start
# h3batch.sh with these arguments (detached; so a new binary is never copied over a running one).
#   setsid nohup /userdata/h3/h3next.sh "name:secs:VAR=v,..." ... > /userdata/h3/runs/next.out 2>&1 < /dev/null &
while [ ! -f /userdata/h3/runs/batch.done ] || pidof halo3_probe >/dev/null; do sleep 5; done
if [ -f /userdata/h3/halo3_probe.new ]; then
    mv /userdata/h3/halo3_probe /userdata/h3/halo3_probe.prev
    mv /userdata/h3/halo3_probe.new /userdata/h3/halo3_probe
    chmod +x /userdata/h3/halo3_probe
fi
rm -f /userdata/h3/runs/batch.done
exec /userdata/h3/h3batch.sh "$@"
