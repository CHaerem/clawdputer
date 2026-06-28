#!/usr/bin/env bash
# First-light hardware probe for the Pi Zero 2 W + PiSugar 3 + Whisplay HAT.
# Read-only: detects what's wired and reports what still needs a driver/overlay.
# Run over SSH once the Pi is up:  ./hardware_check.sh
set -u

ok()   { printf '  \033[32m✓\033[0m %s\n' "$*"; }
warn() { printf '  \033[33m!\033[0m %s\n' "$*"; }
bad()  { printf '  \033[31m✗\033[0m %s\n' "$*"; }
hdr()  { printf '\n\033[1m== %s ==\033[0m\n' "$*"; }

hdr "Board & OS"
ok "$(tr -d '\0' </proc/device-tree/model 2>/dev/null)"
ok "$(. /etc/os-release; echo "$PRETTY_NAME")"
ok "kernel $(uname -r)  mem $(awk '/MemTotal/{printf "%d MB", $2/1024}' /proc/meminfo)"

hdr "I2C bus (PiSugar 3 lives here)"
if ! command -v i2cdetect >/dev/null; then
  warn "i2cdetect missing — run: sudo apt install -y i2c-tools"
else
  scan=$(i2cdetect -y 1 2>/dev/null)
  echo "$scan" | sed 's/^/    /'
  if echo "$scan" | grep -qiE '(^.0:.* 57| 57 )'; then
    ok "0x57 present — PiSugar 3 MCU is talking"
  else
    bad "0x57 NOT found — PiSugar not detected on I2C-1 (check pogo pins / ribbon seating)"
  fi
  echo "$scan" | grep -qiE ' 68 ' && ok "0x68 present — RTC visible"
fi

hdr "PiSugar power server"
if systemctl is-active --quiet pisugar-server 2>/dev/null; then
  ok "pisugar-server running — battery via: echo 'get battery' | nc -q0 127.0.0.1 8423"
  echo -e 'get battery\nget model' | nc -q1 127.0.0.1 8423 2>/dev/null | sed 's/^/    /'
else
  warn "pisugar-server not installed/running (optional). I2C detection above is enough to confirm the HAT."
fi

hdr "SPI (Whisplay display)"
if ls /dev/spidev* >/dev/null 2>&1; then
  ok "spidev nodes: $(ls /dev/spidev* | tr '\n' ' ')"
else
  bad "no /dev/spidev* — SPI not enabled (config.txt should have dtparam=spi=on)"
fi

hdr "Audio (Whisplay speaker + mic, I2S)"
play=$(aplay -l 2>/dev/null | grep -c '^card')
cap=$(arecord -l 2>/dev/null | grep -c '^card')
[ "$play" -gt 0 ] && { ok "$play playback card(s):"; aplay -l 2>/dev/null | grep '^card' | sed 's/^/    /'; } \
                   || warn "no playback card — Whisplay I2S codec likely needs its dtoverlay"
[ "$cap" -gt 0 ]  && { ok "$cap capture card(s):";  arecord -l 2>/dev/null | grep '^card' | sed 's/^/    /'; } \
                   || warn "no capture card — mic needs the codec overlay too"

hdr "Network"
ok "host $(hostname)  ip $(hostname -I | awk '{print $1}')"

echo
echo "Done. PiSugar OK = 0x57 on I2C. Whisplay display OK = spidev present."
echo "Whisplay audio usually needs its overlay/driver — that's the next setup step, not a wiring fault."
