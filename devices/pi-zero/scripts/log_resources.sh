#!/bin/sh
# Background logger: memory + load every INTERVAL seconds, plus a kernel-log
# watcher that catches OOM kills the periodic sample would miss.
#
#   ./log_resources.sh            # 30 s interval, logs under ./logs/
#   INTERVAL=10 ./log_resources.sh
#
# Stop with Ctrl-C (foreground) or `kill` the PID (backgrounded with &).
set -eu

INTERVAL="${INTERVAL:-30}"
LOGDIR="${LOGDIR:-$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)/logs}"
mkdir -p "$LOGDIR"

MEM_LOG="$LOGDIR/resources.log"
OOM_LOG="$LOGDIR/oom.log"

echo "logging to $MEM_LOG (interval ${INTERVAL}s) + $OOM_LOG (oom watch)"

# OOM watcher: the periodic free(1) sample almost never catches the moment
# of death, so tail the kernel ring buffer for kill markers in parallel.
( dmesg -w 2>/dev/null \
    | grep --line-buffered -iE 'out of memory|oom-kill|killed process' \
    | while IFS= read -r ev; do
        printf '%s %s\n' "$(date '+%Y-%m-%dT%H:%M:%S')" "$ev"
      done >>"$OOM_LOG"
) &
OOM_PID=$!
trap 'kill "$OOM_PID" 2>/dev/null || true' EXIT INT TERM

while :; do
  {
    date '+%Y-%m-%dT%H:%M:%S'
    free -m | awk 'NR==1||/^Mem:|^Swap:/'
    uptime
    echo '---'
  } >>"$MEM_LOG"
  sleep "$INTERVAL"
done
