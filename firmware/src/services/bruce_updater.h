#pragma once

#include <stdint.h>

#include <string>

// In-device GitOps for the Bruce guest firmware.
//
// Parallels services/updater.cpp but with a different target: instead
// of streaming a new clawdputer image into ota_0, this fetches Bruce's
// firmware.bin from our fork's GitHub release and writes it to
// /bruce.bin on microSD. The Bruce home tile then loads it into ota_0
// at boot time via the existing dual-boot mechanism.
//
// Single source of truth lives at the Bruce fork's release manifest:
//   https://github.com/CHaerem/Bruce/releases/latest/download/manifest.json
// Same schema as clawdputer's manifest — {sha, date, size, sha256,
// url, notes}.

namespace bruce_updater {

struct Manifest {
    std::string sha;       // short git sha of the Bruce build
    std::string date;      // ISO 8601 date (YYYY-MM-DD)
    uint32_t    size = 0;  // firmware.bin size in bytes
    std::string sha256;    // hex sha256 of firmware.bin
    std::string url;       // canonical download URL
    std::string notes;     // last commit subject
    bool        valid = false;
};

void begin();   // load installed sha from NVS on boot

// Fetch the manifest from the Bruce fork's `latest` release. Blocking
// network call (HTTPS handshake + small JSON GET), ~2-5 s on a healthy
// link. Returns true on success and populates `out`. Failure cases set
// lastError() and leave out.valid = false.
bool fetchManifest(Manifest& out);

// Hex sha that was last successfully written to /bruce.bin (from NVS).
// Empty string if we've never installed Bruce on this device.
std::string installedSha();

// Snapshot of the most-recently-fetched manifest (or default-constructed
// if no fetch has run this boot). Useful for the Bruce tile UI to avoid
// re-fetching across stage transitions.
Manifest cachedManifest();

// Hint to the UI: does the latest known manifest differ from the
// installed sha? Returns false when no manifest is cached.
bool updateAvailable();

// Stream firmware.bin from manifest.url straight onto microSD as
// `/bruce.bin`. SHA-256 is verified inline against `m.sha256`; on
// mismatch the temp file is deleted and false is returned.
//
// Progress is reported via `progress(pct, written, total)` roughly
// every 200 ms; the callback may render UI but must not block the
// caller for long. Blocking — typical ~15-45 s for a ~4 MB Bruce
// build over good WiFi.
using ProgressFn = void(*)(int pct, uint32_t written, uint32_t total);
bool downloadToSd(const Manifest& m, ProgressFn progress);

std::string lastError();

}  // namespace bruce_updater
