#!/bin/sh
# Base system prep for the AI-CLI probe. Installs dev tools and configures
# zram swap (compressed RAM), which beats an SD swapfile on a Zero 2 W:
# no card wear, far faster than SD random I/O under thrash.
#
# Idempotent: safe to re-run. Needs sudo for apt + zram config.
set -eu

PKGS="git curl wget tmux htop jq ripgrep python3 python3-pip python3-venv build-essential zram-tools"

echo "==> apt update + install: $PKGS"
sudo apt-get update
sudo apt-get install -y $PKGS

# zram-tools ships /etc/default/zramswap. Size it to ~1x RAM with lz4.
# On 512 MB that yields a few hundred MB of effective extra headroom once
# compressed, without touching the SD card.
ZCONF=/etc/default/zramswap
if [ -f "$ZCONF" ]; then
  echo "==> configuring zram ($ZCONF)"
  sudo sed -i \
    -e 's/^#\?ALGO=.*/ALGO=lz4/' \
    -e 's/^#\?PERCENT=.*/PERCENT=100/' \
    "$ZCONF"
  grep -q '^ALGO='    "$ZCONF" || echo 'ALGO=lz4'    | sudo tee -a "$ZCONF" >/dev/null
  grep -q '^PERCENT=' "$ZCONF" || echo 'PERCENT=100' | sudo tee -a "$ZCONF" >/dev/null
  sudo systemctl restart zramswap.service 2>/dev/null \
    || sudo service zramswap restart 2>/dev/null || true
else
  echo "!! $ZCONF missing — zram-tools layout changed; configure zram manually"
fi

echo
echo "==> swap after setup:"
swapon --show || echo "(no swap active yet — check 'systemctl status zramswap')"
echo
echo "==> memory:"
free -h

cat <<'NOTE'

Last-resort SD swapfile (OFF by default — only if zram is not enough and
you accept SD wear for the duration of a test):

  sudo fallocate -l 2G /swapfile
  sudo chmod 600 /swapfile
  sudo mkswap /swapfile && sudo swapon /swapfile
  # add to /etc/fstab only if you really want it to persist:
  # echo '/swapfile none swap sw 0 0' | sudo tee -a /etc/fstab
NOTE
