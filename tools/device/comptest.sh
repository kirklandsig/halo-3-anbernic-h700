#!/bin/bash
# On the handheld: compiles one compute shader with linktest and reports its peak resident memory.
#   comptest.sh FILE.comp
cd /userdata/h3
./linktest "$1" x 1 &
pid=$!
peak=0
while kill -0 "$pid" 2>/dev/null; do
    r=$(awk '/^VmRSS/ {print $2}' /proc/$pid/status 2>/dev/null)
    [ -n "$r" ] && [ "$r" -gt "$peak" ] && peak=$r
    sleep 0.5
done
echo "peak rss $peak KB"
