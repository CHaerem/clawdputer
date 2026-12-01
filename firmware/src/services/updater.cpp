// GitOps self-update — robust pipeline that never gets stuck.
//
// Flow (each step bounded by a wall-clock timeout):
//   1. Preparing      — pause BLE + release canvas + pause SD to free
//                       contiguous heap for the TLS handshake.
//   2. WaitingForWifi — up to 10 s; fails fast if STA never associates.
//   3. FetchingManifest — pull manifest.json (single source of truth:
//                       sha / date / size / sha256 / notes / url) with
//                       up to 3 retries + exponential backoff. Falls
//                       back to legacy version.txt if the JSON file is
//                       missing (older releases pre-dating schema v1).
//   4. ComparingVersions — short-circuit if device sha matches manifest
//                       or device is newer.
//   5. Downloading    — stream firmware.bin straight into the inactive
//                       OTA partition while feeding every chunk through
//                       a mbedtls_sha256 context. Stall watchdog aborts
//                       if 20 s pass without a byte; 3 retries with
//                       backoff before declaring failure.
//   6. Verifying      — compare computed SHA-256 against manifest.sha256
//                       BEFORE Update.end(true) — partition boot pointer
//                       is not flipped on mismatch, so a corrupted
//                       download can never brick the device.
//   7. Rebooting      — Update.end(true) flipped the boot partition;
//                       NVS "pending" flag was written earlier; restart.
//
// TLS:  WiFiClientSecure attaches the IDF CA bundle
// (esp_crt_bundle_attach via setCACertBundle) so github.com and
// releases.githubusercontent.com are validated against ~30 bundled
// Mozilla NSS roots. setInsecure() is gone.
//
// Rollback: pre-flash we write {pending=true, boots=0, target=sha} to
// NVS. updater::begin() on the next boot increments boots; if >3 we
// switch boot partition back. tick() clears pending after 30 s of
// healthy main loop.

#include "updater.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <M5Cardputer.h>
#include <Preferences.h>
#include <Update.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_ota_ops.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/sha256.h>
#include <time.h>

#if defined(CLAWD_IDF5_BUILD)
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#endif

#include <algorithm>
#include <cstdio>

#include "ble.h"
#include "sd.h"
#include "settings.h"
#include "telemetry.h"
#include "wifi.h"
#include "ui/canvas.h"

#ifndef CLAWD_BUILD_SHA
#define CLAWD_BUILD_SHA "unknown"
#endif
#ifndef CLAWD_BUILD_DATE
#define CLAWD_BUILD_DATE ""
#endif

namespace {

constexpr const char* MANIFEST_JSON_URL =
    "https://github.com/CHaerem/clawdputer/releases/latest/download/manifest.json";
constexpr const char* MANIFEST_TXT_URL =
    "https://github.com/CHaerem/clawdputer/releases/latest/download/version.txt";
constexpr const char* DEFAULT_FIRMWARE_URL =
    "https://github.com/CHaerem/clawdputer/releases/latest/download/firmware.bin";

constexpr uint32_t HEALTH_CONFIRM_MS    = 30UL * 1000UL;
constexpr int      MAX_BOOT_ATTEMPTS    = 3;
constexpr uint32_t BG_FIRST_CHECK_MS    = 30UL * 1000UL;
constexpr uint32_t BG_CHECK_INTERVAL_MS = 15UL * 60UL * 1000UL;
#if defined(CLAWD_IDF5_BUILD)
// On IDF5 the prebuilt mbedtls 3.x carries more state, so esp_http_client's
// TLS handshake bottoms out around 40 KB largest-free. 28 KB (the IDF4
// threshold) lets the bg task fire and reliably fail with esp-tls
// "Failed to open new connection".
constexpr size_t   BG_MIN_LARGEST_BLOCK = 40UL * 1024UL;
#else
constexpr size_t   BG_MIN_LARGEST_BLOCK = 28UL * 1024UL;
#endif

constexpr int      NET_RETRIES            = 3;
constexpr uint32_t NET_BACKOFF_BASE_MS    = 1000;
// HTTPClient::setTimeout takes uint16_t (per-read stall, milliseconds),
// so it has to fit in 65535. Total download wall-clock is enforced by
// DOWNLOAD_BUDGET_MS in the streaming loop below.
constexpr uint16_t MANIFEST_HTTP_TIMEOUT  = 15000;
constexpr uint16_t DOWNLOAD_HTTP_TIMEOUT  = 30000;
constexpr uint32_t DOWNLOAD_BUDGET_MS     = 120UL * 1000UL;
constexpr uint32_t DOWNLOAD_STALL_MS      = 20000;
constexpr uint32_t WIFI_WAIT_MS           = 10000;
constexpr uint32_t INSTALL_WALL_BUDGET_MS = 5UL * 60UL * 1000UL;

// IDF certificate bundle (compiled in by CONFIG_MBEDTLS_CERTIFICATE_BUNDLE).
// arduino-esp32's WiFiClientSecure::setCACertBundle attaches it to the
// mbedtls SSL context.
extern const uint8_t kRootCABundleStart[] asm("_binary_x509_crt_bundle_start");
#if defined(CLAWD_IDF5_BUILD)
extern const uint8_t kRootCABundleEnd[]   asm("_binary_x509_crt_bundle_end");
#endif

struct Manifest {
    std::string sha;
    std::string date;
    uint32_t    size = 0;
    std::string sha256;
    std::string notes;
    std::string url;
};

bool isRealUpgrade(const std::string& latestSha, const std::string& latestDate) {
    if (latestSha == CLAWD_BUILD_SHA) return false;
    std::string deviceDate = CLAWD_BUILD_DATE;
    // Only refuse on a strict-downgrade (manifest dated *before* device).
    // Same-date-different-sha is still an upgrade — multiple commits land
    // the same day, and CLAWD_BUILD_DATE only carries YYYY-MM-DD.
    if (!deviceDate.empty() && !latestDate.empty()) {
        return latestDate >= deviceDate;
    }
    return true;
}

updater::Status g_status      = updater::Status::Idle;
uint32_t        g_lastCheckMs = 0;
uint32_t        g_lastCheckEpoch = 0;
bool            g_confirmed   = false;
std::string     g_latest;
std::string     g_latestBuiltAt;
std::string     g_lastError;
const char*     g_progressPhase = "downloading…";

const char* statusTextFor(updater::Status s) {
    switch (s) {
        case updater::Status::Idle:            return "never checked";
        case updater::Status::Checking:        return "checking…";
        case updater::Status::UpToDate:        return "up to date";
        case updater::Status::UpdateAvailable: return "update available";
        case updater::Status::Downloading:     return "downloading…";
        case updater::Status::Failed:          return "check failed";
    }
    return "?";
}

uint8_t encodeStatus(updater::Status s) {
    switch (s) {
        case updater::Status::UpToDate:        return 1;
        case updater::Status::UpdateAvailable: return 2;
        case updater::Status::Failed:          return 3;
        default:                               return 0;
    }
}

updater::Status decodeStatus(uint8_t v) {
    switch (v) {
        case 1: return updater::Status::UpToDate;
        case 2: return updater::Status::UpdateAvailable;
        case 3: return updater::Status::Failed;
        default: return updater::Status::Idle;
    }
}

void persistResult() {
    Preferences prefs;
    prefs.begin("updater", false);
    prefs.putUChar("result", encodeStatus(g_status));
    prefs.putString("latest", g_latest.c_str());
    prefs.putString("builtAt", g_latestBuiltAt.c_str());
    prefs.putString("err", g_lastError.c_str());
    prefs.putUInt("epoch", g_lastCheckEpoch);
    prefs.end();
}

// Direct-to-LCD progress painter (no canvas — caller is expected to have
// released it to free contiguous heap for HTTPUpdate's buffers).
void drawInstall(const char* phase, int pct) {
    auto& d = M5Cardputer.Display;
    d.fillScreen(BLACK);
    d.setTextSize(2);
    d.setTextColor(WHITE);
    d.setCursor(8, 8);
    d.print("OTA UPDATE");
    d.setTextSize(1);
    d.setCursor(8, 36);
    d.print(phase);
    int barX = 8, barY = 56, barW = 224, barH = 10;
    d.drawRect(barX, barY, barW, barH, WHITE);
    if (pct >= 0) {
        int fill = (int)((barW - 2) * pct / 100);
        d.fillRect(barX + 1, barY + 1, fill, barH - 2, 0x07E0);
    }
    d.setCursor(8, 88);
    d.setTextColor(0x7BEF);
    d.print("do not unplug");
}

void rollbackNow() {
    Serial.println("[updater] rolling back to previous partition");
    const esp_partition_t* other = esp_ota_get_next_update_partition(nullptr);
    if (other && esp_ota_set_boot_partition(other) == ESP_OK) {
        Preferences prefs;
        prefs.begin("updater", false);
        prefs.putBool("pending", false);
        prefs.putInt("boots", 0);
        prefs.putBool("rolled_back", true);
        prefs.end();
        delay(200);
        ESP.restart();
    } else {
        Serial.println("[updater] rollback FAILED — no valid partition to revert to");
    }
}

// Pre-flash NVS bookkeeping so the boot-attempt rollback can fire if
// the new image doesn't boot cleanly.
void markFlashPending(const std::string& targetSha) {
    Preferences prefs;
    prefs.begin("updater", false);
    prefs.putBool("pending", true);
    prefs.putInt("boots", 0);
    prefs.putString("target", targetSha.c_str());
    prefs.end();
}

void clearFlashPending() {
    Preferences prefs;
    prefs.begin("updater", false);
    prefs.putBool("pending", false);
    prefs.putInt("boots", 0);
    prefs.end();
}

// Apply the standard hardening to a WiFiClientSecure: CA bundle, bounded
// handshake/socket waits. All HTTPS in this file goes through one of
// these.
void configureClient(WiFiClientSecure& client) {
#if defined(CLAWD_IDF5_BUILD)
    // Linker-emitted symbols bracketing the cert bundle blob — cppcheck
    // can't tell they alias the same object.
    // cppcheck-suppress [comparePointers, subtractPointers]
    const size_t bundleLen = (size_t)(kRootCABundleEnd - kRootCABundleStart);
    client.setCACertBundle(kRootCABundleStart, bundleLen);
#else
    client.setCACertBundle(kRootCABundleStart);
#endif
    client.setHandshakeTimeout(15);   // seconds
    client.setTimeout(15000);          // ms
}

#if defined(CLAWD_IDF5_BUILD)
// Arduino-esp32 v3.x's WiFiClientSecure::setCACertBundle wires the
// bundle through esp_crt_bundle_set + attach_ssl_certificate_bundle,
// but the bundle_attach_cb ends up NULL at connect time in some flow
// paths (notably bg-task). Going through esp_http_client directly with
// crt_bundle_attach = esp_crt_bundle_attach reliably validates against
// the IDF cert bundle. Bruce_updater proved this path works for both
// small (manifest JSON) and full 4 MB (firmware.bin) bodies on IDF5.
namespace idf5 {

struct StringSink {
    String body;
    bool   overflow = false;
    size_t cap      = 32 * 1024;   // hard cap to keep us off-the-rails
};
esp_err_t stringHandler(esp_http_client_event_t* evt) {
    if (evt->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    auto* s = static_cast<StringSink*>(evt->user_data);
    if (!s || s->overflow) return ESP_OK;
    if (s->body.length() + evt->data_len > s->cap) {
        s->overflow = true;
        return ESP_FAIL;
    }
    s->body.concat((const char*)evt->data, evt->data_len);
    return ESP_OK;
}

bool httpGetString(const char* url, String& out, int& httpCode,
                   uint16_t timeoutMs) {
    StringSink sink;
    esp_http_client_config_t cfg = {};
    cfg.url                   = url;
    cfg.timeout_ms            = timeoutMs;
    cfg.crt_bundle_attach     = esp_crt_bundle_attach;
    cfg.event_handler         = stringHandler;
    cfg.user_data             = &sink;
    cfg.transport_type        = HTTP_TRANSPORT_OVER_SSL;
    cfg.buffer_size           = 4096;
    cfg.buffer_size_tx        = 2048;
    cfg.keep_alive_enable     = true;
    cfg.disable_auto_redirect = false;
    cfg.max_redirection_count = 10;

    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) { httpCode = -1; return false; }
    esp_err_t err = esp_http_client_perform(c);
    httpCode      = esp_http_client_get_status_code(c);
    esp_http_client_cleanup(c);

    if (sink.overflow) return false;
    if (err != ESP_OK) { httpCode = -2; return false; }
    if (httpCode != 200) return false;
    out = sink.body;
    return true;
}

struct FlashSink {
    mbedtls_sha256_context* sha       = nullptr;
    size_t                  written   = 0;
    size_t                  contentLen = 0;
    int                     lastPct    = -1;
    uint32_t                lastProgMs = 0;
    bool                    flashErr   = false;
    char                    errBuf[96] = {};
};
esp_err_t flashHandler(esp_http_client_event_t* evt) {
    if (evt->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    auto* s = static_cast<FlashSink*>(evt->user_data);
    if (!s) return ESP_FAIL;
    if (s->flashErr) return ESP_FAIL;
    size_t got = Update.write((uint8_t*)evt->data, evt->data_len);
    if (got != (size_t)evt->data_len) {
        snprintf(s->errBuf, sizeof(s->errBuf), "flash write %u/%d: %s",
                 (unsigned)got, evt->data_len, Update.errorString());
        s->flashErr = true;
        return ESP_FAIL;
    }
    mbedtls_sha256_update(s->sha, (const unsigned char*)evt->data,
                          evt->data_len);
    s->written += evt->data_len;
    if (millis() - s->lastProgMs > 200) {
        int pct = s->contentLen > 0
                      ? (int)((100ULL * s->written) / s->contentLen) : 0;
        if (pct != s->lastPct) {
            drawInstall(g_progressPhase, pct);
            s->lastPct = pct;
        }
        s->lastProgMs = millis();
    }
    return ESP_OK;
}

}  // namespace idf5
#endif

// Drain an HTTPClient body into a String, then close. Used for small
// responses (manifest.json, version.txt) — not for firmware.bin.
bool httpGetString(WiFiClientSecure& client, const char* url, String& out,
                   int& httpCode, uint16_t timeoutMs) {
#if defined(CLAWD_IDF5_BUILD)
    (void)client;
    return idf5::httpGetString(url, out, httpCode, timeoutMs);
#else
    HTTPClient http;
    http.setConnectTimeout(timeoutMs);
    http.setTimeout(timeoutMs);
    http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
    if (!http.begin(client, url)) {
        httpCode = -1;
        return false;
    }
    httpCode = http.GET();
    if (httpCode != HTTP_CODE_OK) {
        http.end();
        return false;
    }
    out = http.getString();
    http.end();
    return true;
#endif
}

bool fetchManifestJson(WiFiClientSecure& client, Manifest& out) {
    String body;
    int code = 0;
    if (!httpGetString(client, MANIFEST_JSON_URL, body, code, MANIFEST_HTTP_TIMEOUT)) {
        char buf[64];
        snprintf(buf, sizeof(buf), "manifest.json http %d", code);
        g_lastError = buf;
        return false;
    }

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, body);
    if (err) {
        char buf[80];
        snprintf(buf, sizeof(buf), "manifest parse: %s", err.c_str());
        g_lastError = buf;
        return false;
    }
    out.sha    = doc["sha"]    | "";
    out.date   = doc["date"]   | "";
    out.size   = doc["size"]   | 0u;
    out.sha256 = doc["sha256"] | "";
    out.notes  = doc["notes"]  | "";
    out.url    = doc["url"]    | "";
    if (out.url.empty()) out.url = DEFAULT_FIRMWARE_URL;
    if (out.sha.empty()) {
        g_lastError = "manifest: missing sha";
        return false;
    }
    if (out.sha256.empty() || out.size == 0) {
        g_lastError = "manifest: missing sha256/size";
        return false;
    }
    return true;
}

// version.txt fallback. Two lines: sha + date. No sha256/size — the
// download path skips verification (degraded mode for releases predating
// schema v1). Used only if manifest.json 404s.
bool fetchManifestLegacy(WiFiClientSecure& client, Manifest& out) {
    String body;
    int code = 0;
    if (!httpGetString(client, MANIFEST_TXT_URL, body, code, MANIFEST_HTTP_TIMEOUT)) {
        char buf[64];
        snprintf(buf, sizeof(buf), "version.txt http %d", code);
        g_lastError = buf;
        return false;
    }
    body.trim();
    int nl = body.indexOf('\n');
    if (nl < 0) {
        out.sha = body.c_str();
    } else {
        String first  = body.substring(0, nl);
        String second = body.substring(nl + 1);
        first.trim(); second.trim();
        int nl2 = second.indexOf('\n');
        if (nl2 >= 0) second = second.substring(0, nl2);
        out.sha  = first.c_str();
        out.date = second.c_str();
    }
    out.url = DEFAULT_FIRMWARE_URL;
    if (out.sha.empty()) {
        g_lastError = "version.txt: empty sha";
        return false;
    }
    Serial.println("[updater] using legacy version.txt manifest (no sha256 verify)");
    return true;
}

bool fetchManifestWithRetries(WiFiClientSecure& client, Manifest& out) {
    for (int i = 0; i < NET_RETRIES; i++) {
        g_lastError.clear();
        if (fetchManifestJson(client, out)) return true;
        // Only fall through to version.txt if json was unreachable (404
        // or network), not if it parsed but was malformed.
        if (g_lastError.find("http 404") != std::string::npos ||
            g_lastError.find("http -") != std::string::npos) {
            if (fetchManifestLegacy(client, out)) return true;
        }
        if (i + 1 < NET_RETRIES) {
            uint32_t backoff = NET_BACKOFF_BASE_MS << i;
            Serial.printf("[updater] manifest retry %d/%d in %ums (last: %s)\n",
                          i + 1, NET_RETRIES, (unsigned)backoff,
                          g_lastError.c_str());
            delay(backoff);
        }
    }
    return false;
}

#if defined(CLAWD_IDF5_BUILD)
// IDF5 streaming path: esp_http_client → Update.write() + sha256 in
// the HTTP_EVENT_ON_DATA callback. Same verify-before-commit guarantee
// as the IDF4 path — Update.end(true) is only called after the inline
// SHA-256 matches manifest.sha256, so a corrupted download cannot flip
// the boot partition.
bool downloadAndVerifyOnce_idf5(const Manifest& m) {
    if (!Update.begin((size_t)m.size, U_FLASH)) {
        char buf[96];
        snprintf(buf, sizeof(buf), "Update.begin: %s", Update.errorString());
        g_lastError = buf;
        return false;
    }
    mbedtls_sha256_context shaCtx;
    mbedtls_sha256_init(&shaCtx);
    mbedtls_sha256_starts(&shaCtx, 0);

    idf5::FlashSink sink;
    sink.sha        = &shaCtx;
    sink.contentLen = m.size;

    esp_http_client_config_t cfg = {};
    cfg.url                   = m.url.c_str();
    cfg.timeout_ms            = DOWNLOAD_HTTP_TIMEOUT;
    cfg.crt_bundle_attach     = esp_crt_bundle_attach;
    cfg.event_handler         = idf5::flashHandler;
    cfg.user_data             = &sink;
    cfg.transport_type        = HTTP_TRANSPORT_OVER_SSL;
    cfg.buffer_size           = 4096;
    cfg.buffer_size_tx        = 4096;
    cfg.keep_alive_enable     = true;
    cfg.disable_auto_redirect = false;
    cfg.max_redirection_count = 10;

    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        Update.abort();
        mbedtls_sha256_free(&shaCtx);
        g_lastError = "http client init";
        return false;
    }
    esp_err_t err = esp_http_client_perform(c);
    int      code = esp_http_client_get_status_code(c);
    esp_http_client_cleanup(c);

    auto fail = [&](const char* msg) {
        Update.abort();
        mbedtls_sha256_free(&shaCtx);
        g_lastError = msg;
    };
    if (sink.flashErr)        { fail(sink.errBuf); return false; }
    if (err != ESP_OK) {
        char buf[80];
        snprintf(buf, sizeof(buf), "perform: %s", esp_err_to_name(err));
        fail(buf);
        return false;
    }
    if (code != 200) {
        char buf[64];
        snprintf(buf, sizeof(buf), "download http %d", code);
        fail(buf);
        return false;
    }
    if (sink.written != m.size) {
        char buf[80];
        snprintf(buf, sizeof(buf), "truncated %u/%u",
                 (unsigned)sink.written, (unsigned)m.size);
        fail(buf);
        return false;
    }

    uint8_t hash[32];
    mbedtls_sha256_finish(&shaCtx, hash);
    mbedtls_sha256_free(&shaCtx);
    char hashHex[65];
    for (int i = 0; i < 32; i++) snprintf(hashHex + i * 2, 3, "%02x", hash[i]);

    if (!m.sha256.empty() && m.sha256 != hashHex) {
        Update.abort();
        char buf[120];
        snprintf(buf, sizeof(buf), "sha256 mismatch (got %.8s…, want %.8s…)",
                 hashHex, m.sha256.c_str());
        g_lastError = buf;
        Serial.printf("[updater] %s\n", buf);
        return false;
    }

    g_progressPhase = "committing…";
    drawInstall(g_progressPhase, 100);
    if (!Update.end(true)) {
        char buf[96];
        snprintf(buf, sizeof(buf), "Update.end: %s", Update.errorString());
        g_lastError = buf;
        return false;
    }
    Serial.printf("[updater] flash committed: %u bytes, sha256=%.16s…\n",
                  (unsigned)sink.written, hashHex);
    return true;
}
#endif

// Stream firmware into the inactive OTA partition while computing
// SHA-256 inline. On mismatch we call Update.abort() so the boot
// partition pointer is NOT flipped — a corrupted download cannot brick
// the device.
//
// Returns true iff Update.end(true) has committed the new boot partition
// and the caller can reboot.
bool downloadAndVerifyOnce(WiFiClientSecure& client, const Manifest& m) {
#if defined(CLAWD_IDF5_BUILD)
    (void)client;
    return downloadAndVerifyOnce_idf5(m);
#else
    HTTPClient http;
    http.setConnectTimeout(DOWNLOAD_HTTP_TIMEOUT);
    http.setTimeout(DOWNLOAD_HTTP_TIMEOUT);
    http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
    if (!http.begin(client, m.url.c_str())) {
        g_lastError = "download begin failed";
        return false;
    }
    int code = http.GET();
    if (code != HTTP_CODE_OK) {
        char buf[64];
        snprintf(buf, sizeof(buf), "download http %d", code);
        g_lastError = buf;
        http.end();
        return false;
    }
    int contentLength = http.getSize();
    if (contentLength <= 0) contentLength = (int)m.size;
    if (contentLength <= 0) {
        g_lastError = "download: unknown size";
        http.end();
        return false;
    }
    if (m.size && (uint32_t)contentLength != m.size) {
        char buf[80];
        snprintf(buf, sizeof(buf), "size mismatch %d != %u",
                 contentLength, (unsigned)m.size);
        g_lastError = buf;
        http.end();
        return false;
    }

    if (!Update.begin((size_t)contentLength, U_FLASH)) {
        char buf[96];
        snprintf(buf, sizeof(buf), "Update.begin: %s", Update.errorString());
        g_lastError = buf;
        http.end();
        return false;
    }

    mbedtls_sha256_context shaCtx;
    mbedtls_sha256_init(&shaCtx);
    mbedtls_sha256_starts(&shaCtx, 0);  // 0 = SHA-256 (not SHA-224)

    WiFiClient*  stream         = http.getStreamPtr();
    uint8_t      buf[2048];
    size_t       written        = 0;
    uint32_t     lastProgressMs = 0;
    uint32_t     lastDataMs     = millis();
    uint32_t     startMs        = millis();
    int          lastPct        = -1;

    auto teardown = [&](const char* err) {
        Update.abort();
        mbedtls_sha256_free(&shaCtx);
        http.end();
        if (err) g_lastError = err;
    };

    while (written < (size_t)contentLength) {
        if (!http.connected() && !stream->available()) {
            teardown("connection dropped");
            return false;
        }
        size_t avail = stream->available();
        if (avail > 0) {
            int n = stream->readBytes(buf, std::min(avail, sizeof(buf)));
            if (n > 0) {
                if (Update.write(buf, (size_t)n) != (size_t)n) {
                    char errbuf[96];
                    snprintf(errbuf, sizeof(errbuf), "flash write: %s",
                             Update.errorString());
                    teardown(errbuf);
                    return false;
                }
                mbedtls_sha256_update(&shaCtx, buf, (size_t)n);
                written += (size_t)n;
                lastDataMs = millis();
                if (millis() - lastProgressMs > 200) {
                    int pct = (int)((int64_t)written * 100 / contentLength);
                    if (pct != lastPct) {
                        drawInstall(g_progressPhase, pct);
                        lastPct = pct;
                    }
                    lastProgressMs = millis();
                }
            }
        } else {
            if (millis() - lastDataMs > DOWNLOAD_STALL_MS) {
                teardown("download stalled");
                return false;
            }
            delay(1);
        }
        if (millis() - startMs > DOWNLOAD_BUDGET_MS) {
            teardown("download timeout");
            return false;
        }
    }

    http.end();

    if (written != (size_t)contentLength) {
        Update.abort();
        mbedtls_sha256_free(&shaCtx);
        char errbuf[80];
        snprintf(errbuf, sizeof(errbuf), "truncated %u/%d",
                 (unsigned)written, contentLength);
        g_lastError = errbuf;
        return false;
    }

    uint8_t hash[32];
    mbedtls_sha256_finish(&shaCtx, hash);
    mbedtls_sha256_free(&shaCtx);

    char hashHex[65];
    for (int i = 0; i < 32; i++) {
        snprintf(hashHex + i * 2, 3, "%02x", hash[i]);
    }

    if (!m.sha256.empty() && m.sha256 != hashHex) {
        Update.abort();
        char errbuf[120];
        snprintf(errbuf, sizeof(errbuf),
                 "sha256 mismatch (got %.8s…, want %.8s…)",
                 hashHex, m.sha256.c_str());
        g_lastError = errbuf;
        Serial.printf("[updater] %s\n", errbuf);
        return false;
    }

    g_progressPhase = "committing…";
    drawInstall(g_progressPhase, 100);

    if (!Update.end(true)) {
        char errbuf[96];
        snprintf(errbuf, sizeof(errbuf), "Update.end: %s", Update.errorString());
        g_lastError = errbuf;
        return false;
    }

    Serial.printf("[updater] flash committed: %u bytes, sha256=%.16s…\n",
                  (unsigned)written, hashHex);
    return true;
#endif
}

bool downloadAndVerifyWithRetries(WiFiClientSecure& client, const Manifest& m) {
    for (int i = 0; i < NET_RETRIES; i++) {
        g_lastError.clear();
        if (downloadAndVerifyOnce(client, m)) return true;
        if (i + 1 < NET_RETRIES) {
            uint32_t backoff = NET_BACKOFF_BASE_MS << i;
            Serial.printf("[updater] download retry %d/%d in %ums (last: %s)\n",
                          i + 1, NET_RETRIES, (unsigned)backoff,
                          g_lastError.c_str());
            delay(backoff);
        }
    }
    return false;
}

// Run the manifest check (no flash) on the main thread, pausing BLE and
// the canvas if needed to free contiguous heap for the TLS handshake.
// Returns true if the fetch completed (regardless of whether a new
// version was found); false if we couldn't even attempt it.
// Runs on a dedicated FreeRTOS task ("updater_bg") so the TLS handshake
// and HTTPS GET to github.com don't block the main loop (which would
// freeze the UI and key dispatch for several seconds). Never touches
// canvas / BLE state from the task — that's main-thread only.
volatile bool g_bgTaskRunning = false;

// Mutual-exclusion flag — held by bruce_updater (or anyone else) while
// they're running an HTTPS download. Blocks the bg-task from firing
// concurrently. mbedTLS on this hardware can't run two TLS handshakes
// in parallel cleanly; the watchdog triggers on one and the other hits
// -28928 BAD_INPUT_DATA mid-read. Symmetric: we also won't start an
// exclusive download if bg-task is already running.
volatile bool g_otherDownloadActive = false;

// Set by the bg task when it detects a newer release AND the user has
// opted into auto-update. updater::tick() (main thread) picks it up and
// calls installNow() — which is main-thread-only because it touches
// canvas/BLE/SD. Without this hop the bg task would race the UI.
volatile bool g_autoInstallRequested = false;

void runBackgroundCheckTask(void*) {
    Serial.printf("[updater] bg check: free=%u largest=%u\n",
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
    // Silence the BLE advertising broadcast while we're holding the radio
    // for a TLS handshake. ESP32-S3 shares one 2.4 GHz radio between WiFi
    // and BT; the coex scheduler is fair but TLS sockets time out faster
    // than the handshake completes under high BT contention, surfacing as
    // "esp-tls: Failed to open new connection". Stopping advertising is
    // a thread-safe one-shot via NimBLE's host command queue.
    bool wasAdvertising = !ble::isPaused();
    if (wasAdvertising) ble::stopAdvertising();
    WiFiClientSecure client;
    configureClient(client);
    Manifest m;
    bool ok = fetchManifestWithRetries(client, m);
    if (wasAdvertising) ble::startAdvertising();
    if (ok) {
        g_latest         = m.sha;
        g_latestBuiltAt  = m.date;
        g_lastError      = "";
        g_lastCheckMs    = millis();
        g_lastCheckEpoch = (uint32_t)time(nullptr);
        if (isRealUpgrade(m.sha, m.date)) {
            g_status = updater::Status::UpdateAvailable;
            Serial.printf("[updater] bg: update available %s -> %s\n",
                          CLAWD_BUILD_SHA, m.sha.c_str());
            if (settings::autoUpdateEnabled()) {
                Serial.println("[updater] bg: auto-update enabled — requesting install");
                g_autoInstallRequested = true;
            }
        } else {
            g_status = updater::Status::UpToDate;
            if (m.sha != CLAWD_BUILD_SHA) {
                Serial.printf("[updater] bg: device sha=%s newer than published %s\n",
                              CLAWD_BUILD_SHA, m.sha.c_str());
            }
        }
        persistResult();
    } else {
        Serial.printf("[updater] bg check failed: %s\n", g_lastError.c_str());
    }
    g_bgTaskRunning = false;
    vTaskDelete(nullptr);
}

// Returns true if we kicked off (or skipped) a check, so tick() can
// mark the slot as attempted. The actual work happens on a task.
bool runBackgroundCheck() {
    if (g_bgTaskRunning) return false;
    if (g_otherDownloadActive) {
        Serial.println("[updater] bg skip: another download is in progress");
        return true;  // attempted; defer
    }
    if (!wifi::isConnected()) return false;

    size_t largest = ESP.getMaxAllocHeap();
    if (largest < BG_MIN_LARGEST_BLOCK) {
        Serial.printf("[updater] bg skip: largest=%u < %u\n",
                      (unsigned)largest, (unsigned)BG_MIN_LARGEST_BLOCK);
        return true;  // attempted; reschedule on the normal interval
    }

    g_bgTaskRunning = true;
    BaseType_t rc = xTaskCreatePinnedToCore(
        runBackgroundCheckTask, "updater_bg", 8192, nullptr, 1, nullptr, 1);
    if (rc != pdPASS) {
        g_bgTaskRunning = false;
        Serial.println("[updater] bg: xTaskCreate failed");
        return false;
    }
    return true;
}

}  // namespace

namespace updater {

// Called from main.cpp::setup() right after M5Cardputer.begin(), before
// any heavy services start. The two-stage update flow is:
//
//   1. installNow() downloads the new image to ota_0, sets the
//      pendFactCpy flag in NVS, and reboots.
//   2. Bootloader boots ota_0 (it's PENDING_VERIFY but the bootloader
//      only rolls that back on the *second* boot, which we never reach).
//   3. The new clawdputer (running from ota_0) calls this function,
//      which copies itself byte-for-byte into the factory partition,
//      flips boot to factory, clears the flag, and reboots.
//   4. Next boot lands in factory with the new image; ota_0 is free
//      again for guest firmwares like Bruce.
//
// All UI uses drawInstall (direct LCD, no canvas) because we run before
// canvas allocation. Errors fall through to a normal boot from ota_0;
// the user keeps the new firmware but the next time they "Run Bruce"
// they'll lose the update because ota_0 gets overwritten. Imperfect
// but not bricking.
void applyPendingFactoryUpgrade() {
    Preferences prefs;
    prefs.begin("updater", true);
    bool     pending = prefs.getBool("pendFactCpy", false);
    uint32_t imgSize = prefs.getUInt("imgSize", 0);
    prefs.end();

    if (!pending) return;

    auto clearFlag = []() {
        Preferences p;
        p.begin("updater", false);
        p.putBool("pendFactCpy", false);
        p.end();
    };

    const esp_partition_t* running = esp_ota_get_running_partition();
    const esp_partition_t* factory = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);

    if (!factory) { clearFlag(); return; }

    // Flag was meant for the new image running in ota_0. If we're
    // somewhere else (factory after a Bruce session that wiped ota_0,
    // or some race condition), the flag is stale — clear it.
    if (running == factory || !running ||
        running->subtype != ESP_PARTITION_SUBTYPE_APP_OTA_0) {
        Serial.println("[updater] pendFactCpy stale (not in ota_0) — clearing");
        clearFlag();
        return;
    }

    if (imgSize == 0 || imgSize > factory->size) {
        Serial.printf("[updater] pendFactCpy bad imgSize=%u (factory cap %u) — clearing\n",
                      (unsigned)imgSize, (unsigned)factory->size);
        clearFlag();
        return;
    }

    Serial.printf("[updater] finalizing update: copying %u bytes ota_0 → factory\n",
                  (unsigned)imgSize);
    drawInstall("finalizing update…", 0);

    esp_ota_handle_t handle;
    esp_err_t err = esp_ota_begin(factory, imgSize, &handle);
    if (err != ESP_OK) {
        Serial.printf("[updater] esp_ota_begin(factory): %s\n", esp_err_to_name(err));
        drawInstall("factory copy: begin failed", -1);
        delay(3000);
        clearFlag();
        return;
    }

    constexpr size_t COPY_CHUNK = 4096;
    uint8_t buf[COPY_CHUNK];
    size_t  copied  = 0;
    int     lastPct = -1;

    while (copied < imgSize) {
        size_t n = (imgSize - copied < COPY_CHUNK) ? (imgSize - copied) : COPY_CHUNK;
        err = esp_partition_read(running, copied, buf, n);
        if (err != ESP_OK) {
            esp_ota_abort(handle);
            Serial.printf("[updater] ota_0 read @%u: %s\n",
                          (unsigned)copied, esp_err_to_name(err));
            drawInstall("factory copy: read failed", -1);
            delay(3000);
            clearFlag();
            return;
        }
        err = esp_ota_write(handle, buf, n);
        if (err != ESP_OK) {
            esp_ota_abort(handle);
            Serial.printf("[updater] factory write @%u: %s\n",
                          (unsigned)copied, esp_err_to_name(err));
            drawInstall("factory copy: write failed", -1);
            delay(3000);
            clearFlag();
            return;
        }
        copied += n;
        int pct = (int)((100ULL * copied) / imgSize);
        if (pct != lastPct) {
            drawInstall("finalizing update…", pct);
            lastPct = pct;
        }
    }

    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        Serial.printf("[updater] esp_ota_end(factory): %s\n", esp_err_to_name(err));
        drawInstall("factory copy: commit failed", -1);
        delay(3000);
        clearFlag();
        return;
    }

    err = esp_ota_set_boot_partition(factory);
    if (err != ESP_OK) {
        Serial.printf("[updater] set_boot(factory): %s\n", esp_err_to_name(err));
        drawInstall("factory copy: set_boot failed", -1);
        delay(3000);
        clearFlag();
        return;
    }

    clearFlag();
    Serial.println("[updater] factory copy complete — rebooting into factory");
    drawInstall("rebooting…", 100);
    delay(500);
    esp_restart();
}

void begin() {
    Preferences prefs;
    prefs.begin("updater", false);
    bool pending      = prefs.getBool("pending", false);
    int  bootAttempts = prefs.getInt("boots", 0);
    bool rolledBack   = prefs.getBool("rolled_back", false);

    g_status         = decodeStatus(prefs.getUChar("result", 0));
    g_latest         = prefs.getString("latest", "").c_str();
    g_latestBuiltAt  = prefs.getString("builtAt", "").c_str();
    g_lastError      = prefs.getString("err", "").c_str();
    g_lastCheckEpoch = prefs.getUInt("epoch", 0);

    if (rolledBack) {
        Serial.println("[updater] booted after a rollback — previous flash was unhealthy");
        prefs.putBool("rolled_back", false);
    }

    if (pending) {
        bootAttempts++;
        prefs.putInt("boots", bootAttempts);
        Serial.printf("[updater] pending flash, boot attempt %d/%d\n",
                      bootAttempts, MAX_BOOT_ATTEMPTS);
        prefs.end();

        if (bootAttempts > MAX_BOOT_ATTEMPTS) {
            rollbackNow();   // does not return
        }
    } else {
        prefs.end();
    }
}

void tick() {
    if (!g_confirmed && millis() >= HEALTH_CONFIRM_MS) {
        Preferences prefs;
        prefs.begin("updater", false);
        if (prefs.getBool("pending", false)) {
            prefs.putBool("pending", false);
            prefs.putInt("boots", 0);
            Serial.printf("[updater] boot confirmed healthy (sha=%s)\n", CLAWD_BUILD_SHA);
            const esp_partition_t* running = esp_ota_get_running_partition();
            esp_ota_img_states_t state;
            if (running && esp_ota_get_state_partition(running, &state) == ESP_OK
                && state == ESP_OTA_IMG_PENDING_VERIFY) {
                esp_ota_mark_app_valid_cancel_rollback();
            }
        }
        prefs.end();
        g_confirmed = true;
    }

    static uint32_t lastDrainMs = 0;
    if (millis() - lastDrainMs > 30000 && wifi::isConnected()
        && telemetry::pending()) {
        lastDrainMs = millis();
        telemetry::drain();
    }

    static uint32_t lastCheckAttemptMs = 0;
    static bool     didFirstCheck      = false;
    uint32_t        now                = millis();
    uint32_t        dueAt              = didFirstCheck
                                       ? lastCheckAttemptMs + BG_CHECK_INTERVAL_MS
                                       : BG_FIRST_CHECK_MS;
    if (now >= dueAt && wifi::isConnected()) {
        lastCheckAttemptMs = now;
        didFirstCheck      = true;
        runBackgroundCheck();
    }

    // Apply an auto-update request from the bg task. Must run on the main
    // thread because installNow() releases the canvas, pauses BLE/SD, and
    // draws the install progress UI — all of which would race the loop if
    // invoked from the worker task.
    if (g_autoInstallRequested && !g_bgTaskRunning) {
        g_autoInstallRequested = false;
        Serial.println("[updater] auto-install firing");
        installNow();
    }
}

void installNow() {
    const uint32_t wallStart = millis();

    bool hadCanvas    = ui::canvasActive();
    bool wasBlePaused = ble::isPaused();
    bool wasSdPaused  = sd::isPaused();
    if (hadCanvas)     ui::releaseCanvas();
    if (!wasBlePaused) ble::pause();
    if (!wasSdPaused)  sd::pause();
    delay(100);

    Serial.printf("[updater] live install: free=%u largest=%u\n",
                  (unsigned)ESP.getFreeHeap(),
                  (unsigned)ESP.getMaxAllocHeap());

    auto restoreUi = [&]() {
        if (!wasSdPaused)  sd::resume();
        if (!wasBlePaused) ble::resume();
        if (hadCanvas)     ui::tryAcquireCanvas();
    };

    auto fail = [&](const char* msg) {
        g_status = Status::Failed;
        if (g_lastError.empty()) g_lastError = msg;
        persistResult();
        clearFlashPending();
        drawInstall(g_lastError.c_str(), -1);
        delay(2500);
        restoreUi();
    };

    auto budgetBlown = [&]() {
        return millis() - wallStart > INSTALL_WALL_BUDGET_MS;
    };

    if (!wifi::isConnected()) {
        drawInstall("waiting for wifi…", -1);
        uint32_t deadline = millis() + WIFI_WAIT_MS;
        while (!wifi::isConnected() && millis() < deadline) delay(100);
    }
    if (!wifi::isConnected()) { fail("wifi unavailable"); return; }
    if (budgetBlown())        { fail("install budget exceeded"); return; }

    drawInstall("checking manifest…", -1);
    WiFiClientSecure client;
    configureClient(client);

    Manifest m;
    if (!fetchManifestWithRetries(client, m)) {
        fail(g_lastError.c_str());
        return;
    }
    Serial.printf("[updater] manifest: sha=%s date=%s size=%u sha256=%.8s%s\n",
                  m.sha.c_str(), m.date.c_str(),
                  (unsigned)m.size,
                  m.sha256.empty() ? "(absent)" : m.sha256.c_str(),
                  m.sha256.empty() ? "" : "…");

    if (!isRealUpgrade(m.sha, m.date)) {
        g_status         = Status::UpToDate;
        g_latest         = m.sha;
        g_latestBuiltAt  = m.date;
        g_lastError      = "";
        g_lastCheckEpoch = (uint32_t)time(nullptr);
        persistResult();
        const char* msg = (m.sha == CLAWD_BUILD_SHA)
                            ? "already up to date"
                            : "device is newer";
        drawInstall(msg, 100);
        delay(1500);
        restoreUi();
        return;
    }
    if (budgetBlown()) { fail("install budget exceeded"); return; }

    Serial.printf("[updater] live: flashing %s (have %s)\n",
                  m.sha.c_str(), CLAWD_BUILD_SHA);
    g_status        = Status::Downloading;
    g_latest        = m.sha;
    g_latestBuiltAt = m.date;
    g_progressPhase = m.sha256.empty() ? "downloading…" : "downloading (sha256)";
    drawInstall(g_progressPhase, 0);

    markFlashPending(m.sha);

    // Fresh client for the download — the manifest fetch above consumed
    // `client` for a github.com handshake; reusing it for the redirect
    // target (releases.githubusercontent.com) left residual TLS state
    // that could deadlock the second handshake on this hardware.
    WiFiClientSecure dlClient;
    configureClient(dlClient);
    if (!downloadAndVerifyWithRetries(dlClient, m)) {
        fail(g_lastError.c_str());
        return;
    }

    // New image lives in ota_0; boot pointer was flipped by Update.end(true).
    // After the reboot, the new clawdputer will start running from ota_0 —
    // but factory still holds the old image. The "pending factory copy"
    // marker tells the *new* image (in setup() via applyPendingFactoryUpgrade)
    // to copy itself into factory and flip back, so subsequent boots land
    // in factory again. This is the dual-boot equivalent of the standard
    // dual-OTA pattern, adapted for our factory+ota_0 layout where ota_0
    // doubles as the guest slot for Bruce.
    {
        Preferences prefs;
        prefs.begin("updater", false);
        prefs.putBool("pendFactCpy", true);
        prefs.putUInt("imgSize", m.size);
        prefs.end();
    }

    Serial.println("[updater] reboot into ota_0 (factory copy pending)");
    drawInstall("rebooting…", 100);
    delay(500);
    ESP.restart();
}

Status      status()           { return g_status; }
const char* statusText()       { return statusTextFor(g_status); }
const char* currentVersion()   { return CLAWD_BUILD_SHA; }
const char* currentBuiltAt()   { return CLAWD_BUILD_DATE; }
std::string latestVersion()    { return g_latest; }
std::string latestBuiltAt()    { return g_latestBuiltAt; }
uint32_t    lastCheckMs()      { return g_lastCheckMs; }
uint32_t    lastCheckEpoch()   { return g_lastCheckEpoch; }
std::string lastError()        { return g_lastError; }

bool beginExclusive() {
    if (g_bgTaskRunning || g_otherDownloadActive) return false;
    g_otherDownloadActive = true;
    return true;
}

void endExclusive() { g_otherDownloadActive = false; }

}  // namespace updater
