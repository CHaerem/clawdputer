# pi-zero — standalone AI-first device probe

This repo started as Cardputer-only (`firmware/`, `host/`, `web/`). The
charter is broader than one board: **explore the crossing of hardware and
AI on small devices.** `devices/pi-zero/` is the second target.

## The question this answers

> Can a Raspberry Pi Zero 2 W (512 MB RAM, ARM64) run a modern
> subscription-logged AI CLI well enough to be a *standalone* AI device —
> no companion Mac, no API key?

Everything here is a measurement harness, not the final device. We answer
the question empirically before designing a case, wiring buttons, or
mounting the Whisplay HAT / PiSugar 3.

This is the **opposite** architecture to clawdputer's Cardputer, where the
device is a thin BLE remote for a `claude` CLI running on a capable Mac.
Here the agent must run *on the device*. The Cardputer lesson — don't run
heavy AI on tiny silicon — is exactly the assumption we're stress-testing.

## Status (2026-06-28): answered — yes

Hardware is assembled (Pi Zero 2 W + PiSugar 3 + Whisplay HAT) and the
charter question is answered: **Claude Code runs fine on the 512 MB Zero
2 W** — ~200 MB RSS, 310 MB peak + zram, correct tool-using answer in
~6 s, no OOM. It works because the model runs in Anthropic's cloud:
Claude Code is a thin client billed against the **Claude subscription, not
the API**. The "~4 GB floor" is for *local inference*, which never happens
here.

So the device shape is a **local "brain"**: Claude Code on-device as the
always-on orchestrator that does light local tasks itself and delegates
heavy tool-execution (builds, big repos, long jobs) to a server / Claude
Code web. The Whisplay HAT (mic/screen/button) becomes the UI, driving the
local agent via a tmux `ai-main` session.

- Full numbers + verdict: [docs/results.md](docs/results.md)
- Reproducible bring-up + every gotcha we hit: [docs/SETUP.md](docs/SETUP.md)
- Codex CLI (the lighter fallback below) was not needed and is untested.

## Test order

The owner has a Claude Team Premium seat (includes Claude Code), so we
try Claude Code first and fall back to Codex CLI.

1. **Claude Code** — Node.js TUI. Anthropic's recommended floor is ~4 GB
   RAM; this box has 512 MB. **Assume it fails or is unusably slow.** A
   working result is a bonus, not something the plan depends on.
2. **Codex CLI** — Rust, no Node runtime, much lower baseline. The
   realistic bet for a local agent. Still tight on 512 MB; expect heavy
   swap pressure during an active request.

## Run order (over SSH, on the Pi, before mounting any HAT)

```sh
cd devices/pi-zero
./scripts/setup_base.sh        # apt tools + zram (NOT an SD swapfile)
./scripts/system_report.sh     # one-shot baseline snapshot
./scripts/log_resources.sh &   # background mem/load/OOM logger
./scripts/tmux_ai_test.sh      # creates/attaches the ai-main tmux session
```

Then install Claude Code (or Codex) inside the `ai-main` session and run
the smoke prompts. Record everything in `docs/results.md`.

## Why zram, not a swapfile

The PoC plan reached for `fallocate` swap on the SD card. On a Zero 2 W
that means both SD wear and slow random I/O right when the agent is
thrashing. `setup_base.sh` configures **zram** (compressed RAM swap)
instead — no card wear, far faster. An SD swapfile stays available as a
last-resort escape hatch but is off by default.

## Why an OOM watcher

`free -h` is too coarse to catch a kill: the kernel OOM-killer usually
reaps the process before the peak shows up in a 30 s sample. `tail -f` of
the kernel log for `Out of memory` / `oom-kill` is the only reliable
"why did it die" signal — `log_resources.sh` watches for it.

## Driving the agent later (Whisplay UI → tmux)

Neither Claude Code nor Codex exposes a public SDK that reuses
subscription auth, so the device UI will likely drive the agent through
the same tmux session these scripts create:

```sh
tmux send-keys -t ai-main 'your prompt here' C-m
tmux capture-pane -t ai-main -p | tail -40
```

`tmux_ai_test.sh` is the seed of that control path.

## Hardware (assembled & verified 2026-06-28)

```
Whisplay HAT      ST7789P3 display + WM8960 (dual mic + speaker) + RGB LED + button
  ↓
Pi Zero 2 W       512 MB RAM, ARM64
  ↓
PiSugar 3         1200 mAh battery + charge + power mgmt
```

Verified over I2C: `0x57` (PiSugar MCU) + `0x68` (RTC) + `0x1a` (WM8960).
Speaker + mic confirmed working. The Whisplay LCD on the first unit arrived
**cracked** (RMA filed); everything else on the HAT is functional. See
[docs/SETUP.md](docs/SETUP.md) for the pogo-pin solder fix, the i2c-dev
module gotcha, and the ST7789 100→40 MHz SPI fix.

External push-to-talk / nav buttons wired GPIO → button → GND with
internal pull-ups. Proposed first mapping (verify against Whisplay's used
pins before wiring): action GPIO17, up GPIO27, down GPIO22, back GPIO23.
