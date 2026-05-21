# clawdputer

Firmware and Mac-side bridge that turn the [M5Stack Cardputer ADV](https://docs.m5stack.com/en/core/Cardputer-Adv)
into a hardware companion for Claude. Multi-app launcher with passive
status (buddy), active remote (chat over the bridge), live usage
metrics, an SSH client with sealed host presets, OTA + GitOps
self-updates, and more — all on a 240×135 IPS display.

## Try it in your browser

**[chaerem.github.io/clawdputer](https://chaerem.github.io/clawdputer/)** —
a JavaScript simulator of the device with the real 240×135 pixel buffer,
the on-screen keyboard wired to your physical keys, and all of the apps
running. The simulated `claude` CLI answers any prompt you type, and
everything you do — chat history, SSH hosts you add, Buddy approve/deny
counts, your last-selected card — persists in your browser's
`localStorage` and survives a page reload. Wipe state any time from
*Settings → reset demo memory*. No backend, no account, no install.

## What it is, in one paragraph

The Cardputer pairs with your Mac over BLE. Claude Desktop talks the
Anthropic-defined buddy protocol so the device can show session status
and approve/deny tool prompts. A second BLE service runs in parallel
where a custom `clawd-bridge` daemon on the Mac spawns `claude` CLI
sessions on demand, streams output back to the device, and reads
`~/.claude/stats-cache.json` for usage figures. Apps on the device are
laid out as a declarative registry; adding a new one is one directory
and one `REGISTER_APP(...)` call.

## Apps shipped today

| App      | Description |
|----------|-------------|
| Home     | Coverflow launcher — `,`/`/` to rotate, Enter to launch, `G0`/`Tab` from anywhere |
| Buddy    | Claude Desktop companion — session counts, tokens, approve/deny prompts; `u` → Usage |
| Chat     | Type prompts on the Cardputer; bridge spawns `claude --print` and streams text back |
| SSH      | WiFi SSH client with Ed25519 key auth, sealed-secrets host presets, ad-hoc add + NVS save |
| Snake    | Classic snake — tilt the device (IMU) or type with `;./,` to steer |
| Tetris   | Stack falling tetrominoes; `,`/`/` move, `;` rotate, `.` soft-drop |
| Bruce    | Reboots into pr3y/Bruce pentest firmware via SD (`/bruce.bin`). Power-cycle to come back |
| Settings | Sections: Device info (sysinfo), Battery graph, Identity, Network, Preferences, Updates, System |

Hidden apps (reached from Settings or context, not the home grid): WiFi
setup, Sysinfo, Battery graph, Usage, Report-a-problem.

## Repo layout

```
firmware/                  ESP32 firmware (PlatformIO)
  src/main.cpp             entrypoint — boots services, runs active app
  src/core/                App struct, registry, event bus, key codes
  src/services/            ble, bridge (BLE+TCP transport), wifi, ota,
                           updater, identity, sealed
  src/ui/                  canvas (backbuffer sprite), statusbar, chrome,
                           list, toast — shared primitives
  src/apps/<name>/         one directory per app, REGISTER_APP() inside
  src/secrets/             sealed blobs (auto-generated at build, gitignored)
  src/wifi_secrets.h       optional compile-time WiFi creds (gitignored)
  scripts/                 PlatformIO pre-build hooks (version, secrets)
  platformio.ini           envs: cardputer (USB) and cardputer-ota
host/                      Mac-side bridge daemon (Swift)
  Sources/clawd-bridge/    CoreBluetooth central, TCP listener, claude
                           CLI runner, stats-cache watcher
  install/                 launchd plist installer + online.sh one-liner
protocol/WIRE.md           authoritative wire-protocol spec
tools/                     seal-hosts.py + plaintext hosts.json (gitignored)
.github/workflows/         CI: firmware (OTA) + host (release binary)
```

## Hardware

M5Stack Cardputer-Adv: ESP32-S3, 240×135 IPS, 56-key keyboard with
arrow glyphs on `;,./`, G0 side button, BLE, WiFi, IR LED, microphone,
speaker, microSD, 1750 mAh battery.

## Quick start

```bash
# Firmware
cd firmware
pio run -e cardputer -t upload      # USB flash (one time)

# Bridge (this machine — uses your local source)
cd host
swift build
host/install/install.sh             # install as launchd agent

# Bridge (any other Mac — pulls latest pre-built binary from GitHub)
curl -fsSL https://github.com/CHaerem/clawdputer/raw/main/host/install/online.sh | bash
```

The one-line installer is the same one the Cardputer shows under
**Settings → "bridge install cmd"** — so when you pick up a new Mac, you
can read the command off the device screen.


After first flash:

1. Pair Claude Desktop → Developer → Open Hardware Buddy → pick the
   `Claude-Cardputer-<mac>` entry. Enter the 6-digit passkey when prompted.
2. On the device: open the **WiFi** app from Settings → "configure WiFi",
   scan, select, enter password. Credentials persist to NVS.
3. (Optional) Settings → "show SSH pubkey" → copy the `ssh-ed25519 …`
   line into `~/.ssh/authorized_keys` on each target host.
4. (Optional) Settings → "show seal key", then on the Mac:
   ```bash
   export CLAWD_SEAL_KEY=<the base64 line>
   echo '[{"name":"mac","host":"…","user":"…","port":22}]' > tools/hosts.json
   python3 tools/seal-hosts.py
   git add firmware/secrets/ssh_hosts.sealed && git commit && git push
   ```
   CI builds, devices self-update over OTA, presets show up in the SSH app.

## Two BLE links

Both services live on the same peripheral simultaneously, so Claude
Desktop and `clawd-bridge` can be connected at the same time.

| Service        | UUID                                       | Speaks                 |
|----------------|--------------------------------------------|------------------------|
| Buddy (NUS)    | `6e400001-b5a3-f393-e0a9-e50e24dcca9e`     | Anthropic buddy spec   |
| clawd-bridge   | `c1aedb01-1d0c-4adc-9b1a-c1aedb010000`     | Our extended protocol  |

Advertising only carries the NUS UUID so Claude Desktop's filter
matches; the bridge service is discovered after connect.

## Wireless flashing (OTA)

Two flows are supported.

### Push from your laptop (espota)

```bash
cd firmware && pio run -e cardputer-ota -t upload
```

The device advertises as `clawdputer.local`. Needs `wifi_secrets.h` on
the *first* USB flash so credentials reach NVS; afterwards the credentials
survive across OTA updates.

### GitOps — push to main, devices update themselves

Every push touching `firmware/**` triggers `.github/workflows/firmware.yml`,
which builds `firmware.bin` and uploads it alongside a declarative
`manifest.json` (`sha`, `date`, `size`, `sha256`, `url`, `notes`) to the
`latest` GitHub release. On-device, a background FreeRTOS task in
`services/updater` polls the manifest 30 s after boot, then every 15
min. When it sees a newer SHA, the statusbar shows a yellow ↑.

The full HTTPS handshake + download streams `firmware.bin` straight into
the inactive OTA partition while computing SHA-256 inline, then
verifies the hash against the manifest **before** flipping the boot
partition pointer — a corrupted download can never brick the device.

By default the flash is gated on a user tap: **Settings → UPDATES →
check & install →**. Flip **auto-install** in the same section to let
the bg check apply new releases the moment it sees them (closes the
GitOps reconciliation loop end-to-end; expect one reboot per release).

**Rollback safety:** the new partition is marked "pending" in NVS before
flashing. If three consecutive boots fail to confirm health within 30 s,
`updater::begin()` points the bootloader back at the previous slot.

## Dual-firmware boot (clawdputer + Bruce)

The device dual-boots clawdputer alongside [pr3y/Bruce](https://github.com/pr3y/Bruce),
the pentest sweis-army-knife firmware for ESP32 devices. clawdputer is
always-default (lives in factory) and Bruce loads on demand from microSD
into the ota_0 slot. A power-cycle from inside Bruce automatically
rolls back to clawdputer — no manual return path needed.

**One-time setup** (download a Bruce build, copy to microSD):

```bash
# Download the latest Bruce build from our fork's GitHub release.
curl -L -o bruce.bin \
  https://github.com/CHaerem/Bruce/releases/latest/download/firmware.bin

# Or build from source against clawdputer's partition layout:
git clone https://github.com/CHaerem/Bruce.git
cd Bruce
pio run -e m5stack-cardputer
cp .pio/build/m5stack-cardputer/firmware.bin bruce.bin

# Either way: copy bruce.bin to the SD card root via USB card reader.
cp bruce.bin /Volumes/<your-SD-volume>/bruce.bin
```

Then insert the SD card and open the **Bruce** tile on clawdputer
Home. On first visit it will say "Bruce not installed, latest:
<sha>" — press **y** to confirm you've copied the matching build,
and the tile flips to "Bruce <sha> ready". From there:

**Daily use:**
- Bruce tile → Enter → ~15-30 s flash write → Bruce runs from ota_0.
- To return: power-cycle, or hold side button (G0) ≥1.5 s.

**Update detection (automatic) + install (manual):**

clawdputer fetches a manifest from the Bruce fork's `latest` release
when you open the tile and compares against the sha you last
confirmed installed (stored in NVS). When CI publishes a newer build,
the tile shows "Bruce update available: abc1234 → def5678" and tells
you to refresh the SD card.

Why manual: the binary itself (4 MB+) goes through GitHub's signed
release-asset CDN, which trips an mbedtls bug in our build on every
large-body HTTPS read. The manifest is small enough to slip through
the one path that works. We may revisit if the underlying bug is
fixed upstream; for now, the card-reader copy is the price of
in-device update visibility.

**clawdputer's own self-update:**
Same code path as Bruce download under the hood, so it likely hits
the same mbedtls issue against the asset CDN. Treat self-update as
"manifest detection works, manual reflash via `pio run -t upload`
or web flasher" until the TLS dead-end is resolved.

**Partition layout** (`firmware/partitions_dualboot.csv`):

| Partition | Offset    | Size     | Holds                       |
|-----------|-----------|----------|------------------------------|
| nvs       | 0x9000    | 20 KB    | Settings, WiFi, BLE bonds   |
| otadata   | 0xE000    | 8 KB     | Boot pointer                |
| factory   | 0x10000   | 2.5 MB   | clawdputer                  |
| ota_0     | 0x290000  | 5 MB     | Bruce / guest slot          |
| littlefs  | 0x790000  | 384 KB   | Shared filesystem           |
| coredump  | 0x7F0000  | 64 KB    | Crash dumps                 |

The 384 KB LittleFS is shared between firmwares; both store data on
microSD when they need persistence. Bruce's heavier features
(WebUI assets, karma portal templates) won't fit but core
functionality (WiFi/BLE/IR scanning, mifare, etc.) works fine.

## Sealed secrets

Sensitive connection data (SSH hosts, credentials) is encrypted with a
per-device AES-256-GCM seal key before it enters the repo. The seal key
is generated alongside the device's Ed25519 SSH keypair on first boot
and persisted in NVS. Plaintext `tools/hosts.json` stays gitignored on
the workstation; only the sealed `firmware/secrets/*.sealed` blobs
travel through git.

See [`protocol/WIRE.md`](protocol/WIRE.md) for the on-the-wire format
and [`tools/seal-hosts.py`](tools/seal-hosts.py) for the encrypt script.

## Status

Working end to end:

- Coverflow launcher with persistent status bar (BLE / WiFi / battery %)
- Buddy approve/deny against Claude Desktop
- Chat over bridge with streaming `claude --print --output-format stream-json`
- Usage snapshot pulling from stats-cache + `/cost`, with **live push** —
  bridge watches `~/.claude/stats-cache.json` and the device updates as
  Claude Code finishes turns, no manual refresh
- **Dual-transport bridge:** BLE within the room, automatic mDNS-discovered
  TCP fallback when only WiFi is reachable. Status bar dot is green for
  BLE, amber for TCP, grey for offline
- **One-line bridge install** on any Mac via the
  `online.sh` script — CI publishes the pre-built `clawd-bridge` binary
  to the GitHub `latest` release
- SSH key auth against Mac, sealed + saved + ad-hoc host management
- WiFi scan/connect from device
- OTA + GitOps + app-level rollback (with opt-in auto-install)
- **Declarative service lifecycle** — apps declare `SVC_BLE`/`SVC_WIFI`
  needs; framework starts/stops radios on app switch (saves power, eliminates
  BLE interrupt interference in apps that don't need it)
- Backbuffer-rendered UI, no flicker, side-button (G0) shortcut to home
- C++17 firmware; flash 56.9% used, RAM 23.8%

Known limitations (next things to tackle):

- ANSI escape sequences are stripped in chat/SSH terminal views
- Mac must be on (or reachable on the LAN) for chat/usage. Standalone
  Cardputer chat via direct Anthropic API is the obvious next step

## Documentation entry points

- [`CLAUDE.md`](CLAUDE.md) — orientation for future Claude sessions
- [`protocol/WIRE.md`](protocol/WIRE.md) — wire protocol spec
- [`host/README.md`](host/README.md) — bridge daemon details and launchd install
