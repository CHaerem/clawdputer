# Pi Zero 2 W — setup runbook

Reproducible bring-up for the standalone-AI probe device:
**Pi Zero 2 W + PiSugar 3 (power) + Whisplay HAT (audio/display)**.
Captures the gotchas hit during first bring-up (2026-06-28) so the next
flash is a 20-minute job, not a day.

The whole thing runs headless — no monitor/keyboard on the Pi. You drive
it over SSH from a Mac/laptop on the same WiFi.

---

## 1. Flash the SD card (on the Mac)

Use an 8 GB+ card. **Beware:** a microSD→SD adapter reads the card's own
ID (capacity, mfr date, serial) via `system_profiler SPCardReaderDataType`
— if it reports the wrong size/date, you have the wrong physical card, not
a "corrupt" one. Capacity and card class (SDSC/SDHC/SDXC) are burned in and
cannot be reformatted bigger.

```sh
# get the latest Raspberry Pi OS Lite 64-bit
curl -L -o rpios.img.xz https://downloads.raspberrypi.com/raspios_lite_arm64_latest
xz -t rpios.img.xz                       # verify integrity

diskutil list                            # find the card (e.g. /dev/disk4 — CONFIRM size!)
diskutil unmountDisk /dev/diskN
sudo sh -c 'xz -dc rpios.img.xz | dd of=/dev/rdiskN bs=4m'   # ~45 s; Ctrl-T for progress
```

### GOTCHA: a raw `dd` flash does NOT run `custom.toml`

`custom.toml` (user/WiFi/SSH) is only processed if `cmdline.txt` has the
**firstboot hook that Raspberry Pi Imager adds** — a raw `dd` image lacks
it. The rootfs-resize hook *is* in the stock image (and self-removes after
running), so you'll see the partition grow but **no user/WiFi/SSH**. The
Pi boots and then hangs with no account and no network.

Two fixes:
- **Easiest:** flash with Raspberry Pi Imager instead of `dd` and set
  hostname/user/WiFi/SSH/country in its OS-customisation (gear icon).
- **What we did (raw dd + manual provisioning):** write a `firstrun.sh` to
  the FAT `bootfs` partition and add the hook to `cmdline.txt`. The script
  delegates to the OS's own helpers, so it's robust:

```sh
# on the mounted /Volumes/bootfs after dd:
touch /Volumes/bootfs/ssh                 # belt-and-suspenders; firstrun also enables it

# append the hook to cmdline.txt (must stay ONE line):
#   systemd.run=/boot/firmware/firstrun.sh systemd.run_success_action=reboot systemd.unit=kernel-command-line.target
```

`firstrun.sh` content (sets hostname `aipi`, user `chris` with an
`openssl passwd -6` hash, an SSH authorized_key, and WiFi via
`imager_custom set_wlan '<ssid>' '<psk>' '<country>'`) — see the git
history of this session, or just use Imager and skip all of it.

Also pre-enable the buses the HATs need so they're on from first boot:

```sh
# in /Volumes/bootfs/config.txt
dtparam=i2c_arm=on        # PiSugar (I2C) — required
dtparam=spi=on            # Whisplay display (SPI)
```

`diskutil eject /dev/diskN`, move the card to the Pi.

---

## 2. Power on

Power comes from **PiSugar's** USB-C (it auto-boots) or its side button
(single press on battery). The Pi Zero has only one LED (green ACT):

- **Blinking** = reading SD / booting normally
- **Solid green, no blink** = hung early (usually marginal power) — see below
- **Hidden under the Whisplay HAT** = normal; judge by network presence

### GOTCHA: PiSugar pogo-pin power

The PiSugar feeds the Pi through spring pogo pins onto the Pi's power pads.
If contact is marginal the Pi gets no/intermittent power and never boots
(no LED, never appears on the network). Reinforcing the **pogo pads with a
dab of solder** fixed this on our unit. First-boot test tip: power the bare
Pi (no HAT) via its own **PWR IN** micro-USB to isolate power from HAT
issues.

### Find it on the network (mDNS may lag)

```sh
ssh chris@aipi.local            # once it's up
# if aipi.local doesn't resolve, scan for a new SSH host:
#   ping-sweep the subnet, then: nc -z <ip> 22
```

First boot expands the filesystem and provisions, with one auto-reboot —
allow 2–4 minutes. Reading the **router's device list** is the surest way
to confirm it joined WiFi. Note the Pi Zero 2 W is **2.4 GHz only**.

---

## 3. Verify the hardware

```sh
sudo apt update && sudo apt install -y i2c-tools
# GOTCHA: dtparam=i2c_arm=on enables the bus, but /dev/i2c-1 needs the module:
sudo modprobe i2c-dev && echo i2c-dev | sudo tee -a /etc/modules
sudo i2cdetect -y 1
```

Expected I2C addresses with the full stack mounted:

| Addr | Device |
|------|--------|
| `0x57` | PiSugar 3 MCU (battery/power) |
| `0x68` | PiSugar 3 RTC |
| `0x1a` (or `UU`) | WM8960 codec on the Whisplay HAT (`UU` = kernel driver bound) |

`/dev/spidev0.0` present = display bus ready. Or run the bundled probe:
`bash /boot/firmware/hardware_check.sh` (also copied to `~/pi-harness/`).

### Whisplay HAT driver (display + audio)

```sh
sudo apt install -y git
git clone https://github.com/PiSugar/Whisplay.git --depth 1
cd Whisplay && yes | sudo bash install_driver.sh && sudo reboot
# verify after reboot:
aplay -l | grep -i whisplay        # -> card 0: whisplaysound (WM8960)
```

The installer adds `dtparam=i2s=on` + `dtoverlay=whisplay-soundcard` to
`config.txt`, builds the WM8960 kernel module, sets ALSA card
`whisplaysound`. It does **not** touch PiSugar's I2C.

### GOTCHA: ST7789 display tearing at 100 MHz SPI

The Whisplay Python driver (`runtime/whisplay.py`) hardcodes
`_spi_speed = 100_000_000` on Raspberry Pi. That's above the ST7789 spec
(~62 MHz) and causes tearing/corruption over HAT wiring. Lower it
(40 MHz is reliable):

```python
# runtime/whisplay.py, rpi branch:
self._spi_speed = 40_000_000
```

(Our first unit's "tearing" was ultimately a **physically cracked LCD**
that arrived broken — the SPI fix is still correct and worth keeping. If
the panel shows a curved crack line + vertical dead-column stripes, it's
the glass, not software: RMA it.)

---

## 4. Claude Code as the local "brain"

The probe's answer: **a 512 MB Zero 2 W runs Claude Code fine** because the
model runs in Anthropic's cloud — it's a thin client billed against your
**Claude subscription, not the API**. See [results.md](results.md) for
numbers (~200 MB RSS, 310 MB peak, ~6 s response, no OOM).

```sh
# tools + zram swap (compressed RAM; beats SD swap on a Zero 2 W)
sh ~/pi-harness/setup_base.sh

# Node + Claude Code
sudo apt install -y nodejs npm        # Debian trixie ships Node 20
sudo npm install -g @anthropic-ai/claude-code

# launch inside the ai-main tmux session (drivable later by the device UI)
sh ~/pi-harness/tmux_ai_test.sh claude
```

Login is **subscription OAuth** (paste-code flow): pick *"Claude account
with subscription"*, open the printed URL on your laptop, authenticate,
paste the code back. Confirm the header reads `Claude Team` (not API).

Keep a resource logger running during tests:
`INTERVAL=10 nohup sh ~/pi-harness/log_resources.sh >/dev/null 2>&1 &`
— peaks + any OOM land in `~/logs/`.

---

## Target architecture: local brain, cloud muscle

```
Whisplay UI (mic / screen / button)
   │  drives the local agent via tmux send-keys / capture-pane
   ▼
LOCAL BRAIN  — Claude Code on the Pi (subscription, no API cost)
   • light local tasks itself (read/edit files, run commands)
   • orchestrates and decides what to offload
   │
   ▼  delegate HEAVY tool-execution (builds, big repos, long jobs)
SERVER / CLOUD  — SSH to a capable host, or a Claude Code web session
```

The model already runs in the cloud, so "heavy" for the device is heavy
**tool execution**, not inference — that's what you offload, while the
always-on, low-power brain stays on the device.
