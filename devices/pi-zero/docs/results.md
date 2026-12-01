# Pi Zero 2 W — AI CLI probe results

Raw `system_report.sh` output and `logs/` live on the device under
`~/logs/`. Numbers below are from the 2026-06-28 session.

## Box under test

| Field | Value |
|-------|-------|
| OS (`PRETTY_NAME`) | Debian GNU/Linux 13 (trixie) |
| Kernel (`uname -r`) | 6.18.34+rpt-rpi-v8 |
| Arch (`uname -m` / `LONG_BIT`) | aarch64 / 64 |
| Total RAM (`free -h`) | 415 MiB usable (512 MB nominal) |
| Swap type (zram / SD) + size | zram0 (lz4), ~415 MB @ priority 100 |
| SD card class | SanDisk SDSE32G, 32 GB (mfr 2025-12) |
| Date tested | 2026-06-28 |

Stack: Pi Zero 2 W + PiSugar 3 (power) + Whisplay HAT (audio/display).
Probe run fully headless over SSH (`aipi.local`). Whisplay LCD arrived
cracked (RMA filed) — irrelevant to this CLI probe.

## Baseline (no AI CLI running)

| Metric | Value |
|--------|-------|
| Idle RAM used | ~138 MB |
| Idle swap used | ~11–24 MB |
| Load avg (1/5/15) | 0.11 / 0.05 / 0.09 |
| Temp idle | 45.6 °C |
| Feels responsive over SSH? | Yes, snappy |

## Claude Code (tried first — Team Premium seat)

> Expectation going in: high risk on 512 MB (Anthropic floor ~4 GB).
> **Result: it works.** The floor assumes *local model inference* —
> Claude Code is a thin client; the model (Opus 4.8) runs in Anthropic's
> cloud. The Pi only runs the Node TUI, HTTPS, and tool execution.

| Test point | Result |
|------------|--------|
| Installs on ARM64 | PASS — `npm i -g @anthropic-ai/claude-code`, "added 3 packages in 56s" |
| Node/npm version | Node v20.19.2 / npm 9.2.0 (apt, Debian trixie) |
| Subscription login (no API key) | PASS — OAuth paste-code flow; `cher@computas.com`, Computas Premium (Team) |
| Subscription shown in header | PASS — "Opus 4.8 (1M context) · Claude Team · Computas Premium" |
| Interactive TUI launches | PASS (cold start ~30 s to render) |
| Usable inside tmux | PASS — driven via `send-keys` / `capture-pane` |
| RAM idle (TUI open) | ~200 MB RSS (claude/node); ~190 MB system available |
| RAM peak (during prompt) | 310 MB used |
| Swap peak | 161 MB (zram) |
| Min RAM available during session | 104 MB (never exhausted) |
| Completed smoke prompt | PASS — read file via tool, correct answer |
| OOM kill seen (`logs/oom.log`) | NO |
| Perceived speed | Response in ~6 s ("Churned for 6s"); startup slow, interaction fine |
| Temp under load | 50.5 °C |
| Verdict | **usable** (thin client) |

**Smoke prompt used:** `Read hello.py and tell me in one sentence what the
greet function does.` → Claude used the Read tool and answered correctly in 6 s.
(Differs from the template's create-README prompt; file-read + reasoning
exercises the same path.)

## Codex CLI (fallback if Claude Code is unusable)

Not tested — Claude Code (first choice) passed, so the fallback was not
needed to answer the charter question. Still the lighter option (Rust, no
Node) if a future requirement rules out Node or the subscription path.

## Decision

- [x] Claude Code is practical on Zero 2 W → primary local agent
- [ ] Codex CLI is practical on Zero 2 W → primary local agent
- [ ] Neither is practical locally → keep Zero 2 W as thin client / Linux
      node; run the agent on a capable host over Tailscale + tmux
- [ ] 512 MB is the wall → revisit with a larger Pi formfactor

**Conclusion:**

A Pi Zero 2 W (512 MB) runs Claude Code on a Claude subscription seat
comfortably — ~200 MB RSS, 310 MB peak system + 161 MB zram, no OOM,
correct tool-using answer in ~6 s. The README's "don't run heavy AI on
tiny silicon" assumption doesn't bite here because the *model never runs
locally*: Claude Code is a thin client billed against the subscription
(no API cost). The viable device shape is therefore a **local "brain"**:
Claude Code on-device as the orchestrator, handling light local tasks
itself and delegating heavy work to cloud/server (e.g. Claude Code web)
from the same session. Startup is slow and headroom is thin, so keep the
local footprint small (zram on, avoid extra resident services). Codex CLI
remains an untested lighter fallback.
