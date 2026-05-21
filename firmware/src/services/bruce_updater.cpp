// In-device GitOps for the Bruce guest firmware. See bruce_updater.h
// for the wider design — this file implements the network + SD plumbing.
//
// HTTPS streaming uses ESP-IDF's esp_http_client (not arduino-esp32's
// HTTPClient). The arduino-esp32 wrapper has a state bug on this build:
// after a TLS handshake to release-assets.githubusercontent.com (the
// redirect target for GitHub release assets), the SSL context's
// internal conf pointer ends up NULL, so the first read of the body
// hits mbedtls_ssl_read with bad input and the connection drops with
// -28928. esp_http_client uses the same mbedtls underneath but manages
// its SSL context lifetime cleanly across redirects, so the body read
// just works.
//
// Manifest fetch still uses arduino-esp32 HTTPClient::getString — that
// path works for small JSON bodies. Only the large-body streaming path
// goes through esp_http_client.

#include "bruce_updater.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <SD.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_wifi.h>
#include <mbedtls/sha256.h>

#include <algorithm>

#include "sd.h"
#include "updater.h"
#include "wifi.h"

namespace {

constexpr const char* MANIFEST_URL =
    "https://github.com/CHaerem/Bruce/releases/latest/download/manifest.json";

constexpr const char* SD_PATH      = "/bruce.bin";
constexpr const char* SD_TMP_PATH  = "/bruce.tmp";

constexpr uint16_t MANIFEST_TIMEOUT_MS = 15000;
constexpr int      DOWNLOAD_TIMEOUT_MS = 30000;

extern "C" const uint8_t kRootCABundleStart[] asm("_binary_x509_crt_bundle_start");

bruce_updater::Manifest g_cached;
std::string             g_installedSha;
std::string             g_lastError;

void loadInstalledSha() {
    Preferences prefs;
    prefs.begin("bruce", true);
    g_installedSha = prefs.getString("sha", "").c_str();
    prefs.end();
}

void persistInstalledSha(const std::string& sha) {
    Preferences prefs;
    prefs.begin("bruce", false);
    prefs.putString("sha", sha.c_str());
    prefs.end();
    g_installedSha = sha;
}

// Manifest fetch still uses arduino-esp32 HTTPClient — getString() on a
// 300-byte JSON body works reliably and is one less moving piece than
// duplicating the esp_http_client setup for both flows.
void configureClient(WiFiClientSecure& client) {
    client.setCACertBundle(kRootCABundleStart);
    client.setHandshakeTimeout(15);
    client.setTimeout(15000);
}

bool httpGetString(WiFiClientSecure& client, const char* url, String& out,
                   int& httpCode, uint16_t timeoutMs) {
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
}

// ── streaming download via esp_http_client ──────────────────────────────────
//
// Lives in this struct so the static event handler (C-style callback)
// can reach our SHA / SD / progress state through the user_data pointer
// in esp_http_client_config_t.
struct DownloadCtx {
    File*                       file        = nullptr;
    mbedtls_sha256_context*     sha         = nullptr;
    uint32_t                    expectSize  = 0;
    uint32_t                    written     = 0;
    bruce_updater::ProgressFn   progress    = nullptr;
    uint32_t                    lastProgMs  = 0;
    int                         lastPct     = -1;
    bool                        sdShortWrite = false;
};

esp_err_t httpEventHandler(esp_http_client_event_t* evt) {
    if (evt->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    auto* ctx = static_cast<DownloadCtx*>(evt->user_data);
    if (!ctx || !ctx->file || !ctx->sha) return ESP_FAIL;

    const uint8_t* buf  = static_cast<const uint8_t*>(evt->data);
    size_t         len  = (size_t)evt->data_len;
    if (len == 0) return ESP_OK;

    // SD writes can short-write under load; retry the remainder.
    size_t off = 0;
    int    retries = 0;
    while (off < len) {
        int wrote = ctx->file->write(buf + off, len - off);
        if (wrote > 0) {
            off += wrote;
            retries = 0;
        } else if (++retries > 3) {
            ctx->sdShortWrite = true;
            return ESP_FAIL;
        } else {
            delay(10);
        }
    }
    mbedtls_sha256_update(ctx->sha, buf, len);
    ctx->written += len;

    if (ctx->progress && millis() - ctx->lastProgMs > 200) {
        int pct = ctx->expectSize > 0
                      ? (int)((100ULL * ctx->written) / ctx->expectSize)
                      : 0;
        if (pct != ctx->lastPct) {
            ctx->progress(pct, ctx->written, ctx->expectSize);
            ctx->lastPct = pct;
        }
        ctx->lastProgMs = millis();
    }
    return ESP_OK;
}

}  // namespace

namespace bruce_updater {

void begin() {
    loadInstalledSha();
    Serial.printf("[bruce_updater] installed sha=%s\n",
                  g_installedSha.empty() ? "(none)" : g_installedSha.c_str());
}

bool fetchManifest(Manifest& out) {
    g_lastError.clear();
    if (!wifi::isConnected()) {
        g_lastError = "wifi not connected";
        return false;
    }

    WiFiClientSecure client;
    configureClient(client);

    String body;
    int code = 0;
    if (!httpGetString(client, MANIFEST_URL, body, code, MANIFEST_TIMEOUT_MS)) {
        char buf[64];
        snprintf(buf, sizeof(buf), "manifest http %d", code);
        g_lastError = buf;
        Serial.printf("[bruce_updater] %s\n", g_lastError.c_str());
        return false;
    }

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, body);
    if (err) {
        char buf[80];
        snprintf(buf, sizeof(buf), "manifest parse: %s", err.c_str());
        g_lastError = buf;
        Serial.printf("[bruce_updater] %s\n", g_lastError.c_str());
        return false;
    }
    out.sha    = doc["sha"]    | "";
    out.date   = doc["date"]   | "";
    out.size   = doc["size"]   | 0u;
    out.sha256 = doc["sha256"] | "";
    out.url    = doc["url"]    | "";
    out.notes  = doc["notes"]  | "";
    if (out.sha.empty() || out.url.empty() || out.sha256.empty() || out.size == 0) {
        g_lastError = "manifest: missing fields";
        Serial.printf("[bruce_updater] %s\n", g_lastError.c_str());
        return false;
    }
    out.valid = true;
    g_cached  = out;
    Serial.printf("[bruce_updater] manifest: sha=%s date=%s size=%u\n",
                  out.sha.c_str(), out.date.c_str(), (unsigned)out.size);
    return true;
}

std::string installedSha()      { return g_installedSha; }
Manifest    cachedManifest()    { return g_cached; }
std::string lastError()         { return g_lastError; }

bool updateAvailable() {
    if (!g_cached.valid) return false;
    if (g_installedSha.empty()) return true;
    return g_cached.sha != g_installedSha;
}

bool downloadToSd(const Manifest& m, ProgressFn progress) {
    g_lastError.clear();
    if (!wifi::isConnected()) { g_lastError = "wifi not connected"; return false; }
    if (!sd::isAvailable())   { g_lastError = "SD not mounted";     return false; }
    if (!m.valid)             { g_lastError = "manifest not loaded"; return false; }

    // Hold the HTTPS-exclusion flag for the duration of this download.
    {
        uint32_t waitStart = millis();
        while (!updater::beginExclusive()) {
            if (millis() - waitStart > 30000) {
                g_lastError = "updater bg-check still running after 30 s";
                Serial.printf("[bruce_updater] %s\n", g_lastError.c_str());
                return false;
            }
            Serial.println("[bruce_updater] waiting for updater bg-check…");
            delay(500);
        }
    }
    struct ExclusiveGuard {
        ~ExclusiveGuard() { updater::endExclusive(); }
    } _exclusiveGuard;

    // Disable WiFi power-save for the duration of the download. With
    // type 1 (MIN_MODEM) on, the radio sleeps between beacons (~100 ms
    // intervals) and can leave mbedTLS reads timing out or returning
    // partial records mid-handshake. WIFI_PS_NONE keeps the radio
    // awake — costs power but only for the 30 s download window.
    wifi_ps_type_t prevPs = WIFI_PS_MIN_MODEM;
    esp_wifi_get_ps(&prevPs);
    esp_wifi_set_ps(WIFI_PS_NONE);
    Serial.printf("[bruce_updater] wifi ps off (was %d)\n", (int)prevPs);
    struct WifiPsGuard {
        wifi_ps_type_t prev;
        ~WifiPsGuard() {
            esp_wifi_set_ps(prev);
            Serial.printf("[bruce_updater] wifi ps restored to %d\n", (int)prev);
        }
    } _wifiPsGuard{prevPs};

    // Open temp file. arduino-esp32 SD.open needs create=true for new
    // files; 8.3-safe filename (single dot) for FATFS without LFN.
    SD.remove(SD_TMP_PATH);
    File tmp = SD.open(SD_TMP_PATH, FILE_WRITE, /*create=*/true);
    if (!tmp) { g_lastError = "SD open .tmp failed"; return false; }

    mbedtls_sha256_context shaCtx;
    mbedtls_sha256_init(&shaCtx);
    mbedtls_sha256_starts(&shaCtx, 0);

    // Point esp_http_client at the github.com URL and let it follow the
    // full redirect chain (github.com → release-assets → Azure blob).
    // With WiFi power save off + TLS 1.3 enabled, this works cleanly.
    // Manual two-stage redirect handling broke the second hop's status
    // parser and gave bogus status codes.
    const char* downloadUrlPtr = m.url.c_str();

    DownloadCtx ctx;
    ctx.file       = &tmp;
    ctx.sha        = &shaCtx;
    ctx.expectSize = m.size;
    ctx.progress   = progress;

    esp_http_client_config_t config = {};
    config.url                = downloadUrlPtr;    // github.com URL with auto-redirect
    config.event_handler      = httpEventHandler;
    config.user_data          = &ctx;
    config.timeout_ms         = DOWNLOAD_TIMEOUT_MS;
    config.crt_bundle_attach  = esp_crt_bundle_attach;
    config.buffer_size        = 4096;
    // Big enough for the entire GET request line — release-assets signed
    // URLs include a JWT token in the query string and run ~1.2 KB. A
    // 1 KB tx buffer truncates the URL, server sees a garbled path,
    // returns 200 OK to "something else" and then the body read fails.
    config.buffer_size_tx     = 4096;
    // release-assets.githubusercontent.com itself 302s to the actual
    // Azure blob URL — allow auto-redirect on this stage. The earlier
    // manual resolution handles the first hop (github.com → release-
    // assets) so we don't compound mbedtls state issues across all
    // three handshakes; auto-redirect from here is just one extra hop.
    config.disable_auto_redirect = false;
    config.max_redirection_count = 10;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        mbedtls_sha256_free(&shaCtx);
        tmp.close();
        SD.remove(SD_TMP_PATH);
        g_lastError = "esp_http_client_init failed";
        return false;
    }

    Serial.println("[bruce_updater] download perform starting");
    esp_err_t err = esp_http_client_perform(client);
    int  status     = esp_http_client_get_status_code(client);
    int  cl         = esp_http_client_get_content_length(client);
    Serial.printf("[bruce_updater] download perform=%s status=%d content-length=%d written=%u\n",
                  esp_err_to_name(err), status, cl, (unsigned)ctx.written);
    esp_http_client_cleanup(client);
    tmp.close();

    if (ctx.sdShortWrite) {
        mbedtls_sha256_free(&shaCtx);
        SD.remove(SD_TMP_PATH);
        g_lastError = "SD write stalled";
        return false;
    }
    if (err != ESP_OK) {
        mbedtls_sha256_free(&shaCtx);
        SD.remove(SD_TMP_PATH);
        char emsg[80];
        snprintf(emsg, sizeof(emsg), "perform: %s", esp_err_to_name(err));
        g_lastError = emsg;
        Serial.printf("[bruce_updater] %s\n", g_lastError.c_str());
        return false;
    }
    if (status != 200) {
        mbedtls_sha256_free(&shaCtx);
        SD.remove(SD_TMP_PATH);
        char emsg[64];
        snprintf(emsg, sizeof(emsg), "http %d", status);
        g_lastError = emsg;
        return false;
    }

    uint32_t written = ctx.written;
    if (cl > 0 && (uint32_t)cl != written) {
        mbedtls_sha256_free(&shaCtx);
        SD.remove(SD_TMP_PATH);
        char emsg[80];
        snprintf(emsg, sizeof(emsg), "truncated %u/%d", (unsigned)written, cl);
        g_lastError = emsg;
        return false;
    }
    if (written != m.size) {
        mbedtls_sha256_free(&shaCtx);
        SD.remove(SD_TMP_PATH);
        char emsg[80];
        snprintf(emsg, sizeof(emsg), "size mismatch %u != %u",
                 (unsigned)written, (unsigned)m.size);
        g_lastError = emsg;
        return false;
    }

    uint8_t hash[32];
    mbedtls_sha256_finish(&shaCtx, hash);
    mbedtls_sha256_free(&shaCtx);

    char hashHex[65];
    for (int i = 0; i < 32; i++) snprintf(hashHex + i * 2, 3, "%02x", hash[i]);

    if (m.sha256 != hashHex) {
        SD.remove(SD_TMP_PATH);
        char emsg[120];
        snprintf(emsg, sizeof(emsg), "sha256 mismatch (got %.8s…, want %.8s…)",
                 hashHex, m.sha256.c_str());
        g_lastError = emsg;
        Serial.printf("[bruce_updater] %s\n", g_lastError.c_str());
        return false;
    }

    SD.remove(SD_PATH);
    if (!SD.rename(SD_TMP_PATH, SD_PATH)) {
        g_lastError = "SD rename failed";
        SD.remove(SD_TMP_PATH);
        return false;
    }

    persistInstalledSha(m.sha);
    Serial.printf("[bruce_updater] installed sha=%s (%u bytes verified)\n",
                  m.sha.c_str(), (unsigned)written);
    return true;
}

}  // namespace bruce_updater
