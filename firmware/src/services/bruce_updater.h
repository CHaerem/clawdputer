#pragma once

#include <stdint.h>

#include <string>

// Bruce guest firmware — manifest-only update detection.
//
// Originally this service also streamed firmware.bin onto microSD, but
// release-assets.githubusercontent.com's TLS behaviour reliably trips
// mbedtls -0x7100 BAD_INPUT_DATA on the second TLS handshake after a
// redirect on our ESP-IDF 4.4.7 + arduino-as-IDF-component build. We
// tried two HTTP libraries, every redirect strategy, both TLS versions,
// every buffer size — only the manifest fetch (300-byte body, single
// getString call) survives. So Bruce updates are installed manually:
// user builds the fork or downloads the release asset on a PC, copies
// firmware.bin to the SD card as /bruce.bin via card reader.
//
// We still fetch the manifest so the Bruce tile can show "update
// available v1.2.3" and prompt the user to refresh. The "installed"
// sha tracked in NVS is recorded the first time the user confirms via
// a "I copied it" action — there's no way for clawdputer to verify
// the SD file contents matches a specific build without re-reading
// the full 4 MB binary and SHA-256ing it (which we could do but
// haven't yet).

namespace bruce_updater {

struct Manifest {
    std::string sha;       // short git sha of the latest Bruce build
    std::string date;      // ISO 8601 date (YYYY-MM-DD)
    uint32_t    size = 0;  // firmware.bin size in bytes
    std::string sha256;    // hex sha256 of firmware.bin
    std::string url;       // canonical download URL (manual install)
    std::string notes;     // last commit subject
    bool        valid = false;
};

void begin();   // load installed sha + cached manifest from NVS on boot

// Fetch the manifest from the Bruce fork's `latest` release. Blocking
// network call (HTTPS handshake + small JSON GET), ~2-5 s on a healthy
// link. Returns true on success and populates `out`. Failure cases set
// lastError() and leave out.valid = false. Also caches the fetched
// manifest internally so cachedManifest() works after this returns.
bool fetchManifest(Manifest& out);

// Hex sha the user told us is installed on the SD card. Empty string
// if the user has never confirmed an install via markInstalled().
std::string installedSha();

// Record that the user has manually copied a specific Bruce build to
// SD. Called after the user confirms via the Bruce tile's "I copied
// it"-style action. Persists to NVS.
void markInstalled(const std::string& sha);

// Snapshot of the most-recently-fetched manifest (or default-constructed
// if no fetch has run this boot).
Manifest cachedManifest();

// True iff manifest is cached AND its sha differs from installedSha().
bool updateAvailable();

// Stream Bruce firmware.bin from manifest URL directly into ota_0 via
// esp_https_ota. Available only in IDF5 build (#ifdef CLAWD_IDF5_BUILD).
// progress callback fires every ~200 ms.
using ProgressFn = void(*)(int pct, uint32_t written, uint32_t total);
bool installToOta0(const Manifest& m, ProgressFn progress);

// Diagnostic: download the firmware.bin from the manifest URL and
// discard every byte (no OTA partition target, no SD write). Returns
// total bytes received. Used to bisect whether mbedtls handles a full
// 4 MB body read without hitting -0x7100 BAD_INPUT_DATA, independent
// of OTA/SD plumbing.
uint32_t testLargeBodyDownload(const Manifest& m, ProgressFn progress);

std::string lastError();

}  // namespace bruce_updater
