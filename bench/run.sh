#!/bin/sh
# Benchmark one touchscreen UI on the printer. Prints one JSON object.
#
#   sh run.sh NAME "START_COMMAND" X1 Y1 X2 Y2
#
# START_COMMAND must start the UI in the background and write /var/run/gui.pid.
# (X1,Y1) opens another screen and (X2,Y2) returns, for the tap-latency test.
NAME=$1; START=$2; X1=$3; Y1=$4; X2=$5; Y2=$6
UB="$(dirname "$0")/uibench"
PIDFILE=/var/run/gui.pid

stop_ui() { start-stop-daemon -K -p $PIDFILE -R 10 >/dev/null 2>&1; rm -f $PIDFILE; sleep 1; }

starts=""
for i in 1 2 3 4 5; do
    stop_ui
    t=$($UB startup 20 "$START >/dev/null 2>&1")
    starts="$starts${starts:+, }$t"
    sleep 6
done
sleep 15                                   # let it settle on its home screen
PID=$(cat $PIDFILE)
BIN=$(readlink /proc/$PID/exe)
usage=$($UB usage "$PID" 60)               # idle: resident memory + CPU
lat=$($UB latency "$X1" "$Y1" "$X2" "$Y2" 15)
size=$(stat -c %s "$BIN")
echo "{\"name\": \"$NAME\", \"binary\": \"$BIN\", \"binary_bytes\": $size, \"startup_ms\": [$starts], \"idle\": $usage, \"latency_ms\": $lat}"
