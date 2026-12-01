#!/bin/sh
# One-shot baseline snapshot of the Pi. Run before any AI CLI is installed,
# then again while one is active, and paste both into docs/results.md.
set -eu

line() { printf '\n=== %s ===\n' "$1"; }

line "OS"
uname -a
[ -r /etc/os-release ] && . /etc/os-release && printf '%s\n' "${PRETTY_NAME:-unknown}"

line "Architecture"
printf 'LONG_BIT: %s\n' "$(getconf LONG_BIT)"
printf 'arch:     %s\n' "$(uname -m)"

line "Memory"
free -h

line "Swap detail"
if command -v swapon >/dev/null 2>&1; then
  swapon --show 2>/dev/null || echo "(no swap configured)"
else
  echo "(swapon unavailable)"
fi

line "Disk"
df -h /

line "Temperature"
if command -v vcgencmd >/dev/null 2>&1; then
  vcgencmd measure_temp 2>/dev/null || echo "(vcgencmd failed)"
elif [ -r /sys/class/thermal/thermal_zone0/temp ]; then
  awk '{ printf "temp=%.1f'\''C\n", $1/1000 }' /sys/class/thermal/thermal_zone0/temp
else
  echo "(no temperature source)"
fi

line "Load / uptime"
uptime

line "Top memory consumers"
ps -eo pid,ppid,%mem,%cpu,rss,comm --sort=-%mem 2>/dev/null | head -16 \
  || ps aux | sort -rk4 | head -16
