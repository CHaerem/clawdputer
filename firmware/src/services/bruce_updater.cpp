// Bruce manifest-only updater. See bruce_updater.h for why downloads
// went away — short version: mbedtls reliably corrupts the SSL context
// on the second TLS handshake in a release-assets redirect chain, only
// short-body responses (manifest.json) survive. So we still fetch the
// manifest to surface "update available" prompts; the actual install
// is a manual SD card copy.

#include "bruce_updater.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>

#if defined(CLAWD_IDF5_BUILD)
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_https_ota.h>
#endif

#include "ble.h"
#include "ui/canvas.h"
#include "wifi.h"

namespace {

constexpr const char* MANIFEST_URL =
    "https://github.com/CHaerem/Bruce/releases/latest/download/manifest.json";
constexpr uint16_t MANIFEST_TIMEOUT_MS = 15000;

extern "C" const uint8_t kRootCABundleStart[] asm("_binary_x509_crt_bundle_start");
#if defined(CLAWD_IDF5_BUILD)
extern "C" const uint8_t kRootCABundleEnd[]   asm("_binary_x509_crt_bundle_end");
#endif

bruce_updater::Manifest g_cached;
std::string             g_installedSha;
std::string             g_lastError;

void configureClient(WiFiClientSecure& client) {
#if defined(CLAWD_IDF5_BUILD)
    // IDF5 path doesn't use this — fetchManifest goes through
    // esp_http_client directly. Kept stub so the IDF4 codepath compiles
    // unchanged.
    (void)client;
#else
    client.setCACertBundle(kRootCABundleStart);
    client.setHandshakeTimeout(15);
    client.setTimeout(15000);
#endif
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

}  // namespace

namespace bruce_updater {

void begin() {
    Preferences prefs;
    prefs.begin("bruce", true);
    g_installedSha = prefs.getString("sha", "").c_str();
    prefs.end();
    Serial.printf("[bruce_updater] installed sha=%s\n",
                  g_installedSha.empty() ? "(none)" : g_installedSha.c_str());
}

#if defined(CLAWD_IDF5_BUILD)
// Accumulate response body via esp_http_client event handler. Body
// stays small (manifest.json is ~300 bytes) so we cap at 2 KB to catch
// any unexpected blowup early.
struct ManifestSink {
    char buf[2048];
    size_t len = 0;
};
esp_err_t manifestEventHandler(esp_http_client_event_t* evt) {
    if (evt->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    auto* sink = static_cast<ManifestSink*>(evt->user_data);
    if (!sink) return ESP_FAIL;
    size_t copy = std::min((size_t)evt->data_len, sizeof(sink->buf) - sink->len - 1);
    memcpy(sink->buf + sink->len, evt->data, copy);
    sink->len += copy;
    sink->buf[sink->len] = '\0';
    return ESP_OK;
}
#endif

bool fetchManifest(Manifest& out) {
    g_lastError.clear();
    if (!wifi::isConnected()) {
        g_lastError = "wifi not connected";
        return false;
    }

    // IDF 5.x has a ~70 KB static heap regression vs IDF 4.4, leaving us
    // with ~32 KB largest free block — too tight for mbedtls TLS
    // handshake (~30 KB). Release canvas + pause BLE temporarily to free
    // contiguous heap. Same trick updater::installNow uses.
    bool hadCanvas    = ui::canvasActive();
    bool wasBlePaused = ble::isPaused();
    if (hadCanvas)     ui::releaseCanvas();
    if (!wasBlePaused) ble::pause();
    delay(100);
    Serial.printf("[bruce_updater] heap after pause: free=%u largest=%u\n",
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());

    struct UiGuard {
        bool hadCanvas;
        bool wasBlePaused;
        ~UiGuard() {
            if (!wasBlePaused) ble::resume();
            if (hadCanvas)     ui::tryAcquireCanvas();
        }
    } _uiGuard{hadCanvas, wasBlePaused};

    String body;
#if defined(CLAWD_IDF5_BUILD)
    // Use esp_http_client directly — arduino-esp32 v3.x's HTTPClient
    // doesn't reliably wire up the CA bundle via setCACertBundle on
    // sub-connections after a redirect. esp_http_client + crt_bundle_attach
    // is the path that actually validates the chain.
    ManifestSink sink;
    esp_http_client_config_t cfg = {};
    cfg.url                = MANIFEST_URL;
    cfg.timeout_ms         = MANIFEST_TIMEOUT_MS;
    cfg.crt_bundle_attach  = esp_crt_bundle_attach;
    cfg.event_handler      = manifestEventHandler;
    cfg.user_data          = &sink;
    cfg.transport_type     = HTTP_TRANSPORT_OVER_SSL;
    cfg.buffer_size        = 1024;
    cfg.buffer_size_tx     = 4096;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) { g_lastError = "manifest client init failed"; return false; }
    esp_err_t perr = esp_http_client_perform(c);
    int status = esp_http_client_get_status_code(c);
    esp_http_client_cleanup(c);
    if (perr != ESP_OK) {
        char buf[80];
        snprintf(buf, sizeof(buf), "manifest perform: %s", esp_err_to_name(perr));
        g_lastError = buf;
        Serial.printf("[bruce_updater] %s\n", g_lastError.c_str());
        return false;
    }
    if (status != 200) {
        char buf[64];
        snprintf(buf, sizeof(buf), "manifest http %d", status);
        g_lastError = buf;
        return false;
    }
    body = sink.buf;
#else
    WiFiClientSecure client;
    configureClient(client);
    int code = 0;
    if (!httpGetString(client, MANIFEST_URL, body, code, MANIFEST_TIMEOUT_MS)) {
        char buf[64];
        snprintf(buf, sizeof(buf), "manifest http %d", code);
        g_lastError = buf;
        Serial.printf("[bruce_updater] %s\n", g_lastError.c_str());
        return false;
    }
#endif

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
    if (out.sha.empty() || out.url.empty()) {
        g_lastError = "manifest: missing sha/url";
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

void markInstalled(const std::string& sha) {
    Preferences prefs;
    prefs.begin("bruce", false);
    prefs.putString("sha", sha.c_str());
    prefs.end();
    g_installedSha = sha;
    Serial.printf("[bruce_updater] marked installed sha=%s\n", sha.c_str());
}

bool updateAvailable() {
    if (!g_cached.valid) return false;
    if (g_installedSha.empty()) return true;
    return g_cached.sha != g_installedSha;
}

#if defined(CLAWD_IDF5_BUILD)
bool installToOta0(const Manifest& m, ProgressFn progress) {
    g_lastError.clear();
    if (!wifi::isConnected()) { g_lastError = "wifi not connected"; return false; }
    if (!m.valid)             { g_lastError = "manifest not loaded"; return false; }

    // Same heap-management dance as fetchManifest — IDF 5.x is tighter.
    bool hadCanvas    = ui::canvasActive();
    bool wasBlePaused = ble::isPaused();
    if (hadCanvas)     ui::releaseCanvas();
    if (!wasBlePaused) ble::pause();
    delay(100);
    Serial.printf("[bruce_updater] install heap: free=%u largest=%u\n",
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
    struct UiGuard {
        bool hadCanvas, wasBlePaused;
        ~UiGuard() {
            if (!wasBlePaused) ble::resume();
            if (hadCanvas)     ui::tryAcquireCanvas();
        }
    } _uiGuard{hadCanvas, wasBlePaused};

    esp_http_client_config_t http_cfg = {};
    http_cfg.url                       = m.url.c_str();
    http_cfg.timeout_ms                = 30000;
    // esp_https_ota in v3.x requires explicit server verification —
    // skip_cert_common_name_check isn't enough on its own. Use the IDF
    // bundled CA via esp_crt_bundle_attach which arduino-esp32 v3.x
    // wires up to the same bundle as our IDF4 path.
    http_cfg.crt_bundle_attach         = esp_crt_bundle_attach;
    http_cfg.transport_type            = HTTP_TRANSPORT_OVER_SSL;
    http_cfg.keep_alive_enable         = true;
    http_cfg.buffer_size               = 4096;
    http_cfg.buffer_size_tx            = 4096;

    esp_https_ota_config_t ota_cfg = {};
    ota_cfg.http_config = &http_cfg;

    Serial.println("[bruce_updater] esp_https_ota_begin");
    esp_https_ota_handle_t handle = nullptr;
    esp_err_t err = esp_https_ota_begin(&ota_cfg, &handle);
    if (err != ESP_OK) {
        char emsg[80];
        snprintf(emsg, sizeof(emsg), "ota_begin: %s", esp_err_to_name(err));
        g_lastError = emsg;
        Serial.printf("[bruce_updater] %s\n", g_lastError.c_str());
        return false;
    }
    int image_size = esp_https_ota_get_image_size(handle);
    Serial.printf("[bruce_updater] image_size=%d\n", image_size);

    int lastPct = -1;
    uint32_t lastProgMs = 0;
    while (true) {
        err = esp_https_ota_perform(handle);
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) break;
        int read = esp_https_ota_get_image_len_read(handle);
        if (progress && millis() - lastProgMs > 200) {
            int pct = image_size > 0 ? (int)((100LL * read) / image_size) : 0;
            if (pct != lastPct) {
                progress(pct, (uint32_t)read, (uint32_t)image_size);
                lastPct = pct;
            }
            lastProgMs = millis();
        }
    }
    if (err != ESP_OK) {
        char emsg[96];
        snprintf(emsg, sizeof(emsg), "ota_perform: %s", esp_err_to_name(err));
        g_lastError = emsg;
        Serial.printf("[bruce_updater] %s\n", g_lastError.c_str());
        esp_https_ota_abort(handle);
        return false;
    }
    if (!esp_https_ota_is_complete_data_received(handle)) {
        g_lastError = "ota: incomplete data";
        esp_https_ota_abort(handle);
        return false;
    }
    err = esp_https_ota_finish(handle);
    if (err != ESP_OK) {
        char emsg[80];
        snprintf(emsg, sizeof(emsg), "ota_finish: %s", esp_err_to_name(err));
        g_lastError = emsg;
        Serial.printf("[bruce_updater] %s\n", g_lastError.c_str());
        return false;
    }

    Preferences prefs;
    prefs.begin("bruce", false);
    prefs.putString("sha", m.sha.c_str());
    prefs.end();
    g_installedSha = m.sha;

    int finalRead = esp_https_ota_get_image_len_read(handle);
    Serial.printf("[bruce_updater] installed sha=%s (%d bytes)\n",
                  m.sha.c_str(), finalRead);
    return true;
}
#else
bool installToOta0(const Manifest&, ProgressFn) {
    g_lastError = "esp_https_ota only in IDF5 build";
    return false;
}
#endif

#if defined(CLAWD_IDF5_BUILD)
namespace {
struct DiscardSink {
    uint32_t       bytes = 0;
    uint32_t       total = 0;
    uint32_t       lastProgMs = 0;
    int            lastPct = -1;
    bruce_updater::ProgressFn progress = nullptr;
};
esp_err_t discardEventHandler(esp_http_client_event_t* evt) {
    if (evt->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    auto* sink = static_cast<DiscardSink*>(evt->user_data);
    if (!sink) return ESP_FAIL;
    sink->bytes += evt->data_len;
    if (sink->progress && millis() - sink->lastProgMs > 200) {
        int pct = sink->total > 0 ? (int)((100ULL * sink->bytes) / sink->total) : 0;
        if (pct != sink->lastPct) {
            sink->progress(pct, sink->bytes, sink->total);
            sink->lastPct = pct;
        }
        sink->lastProgMs = millis();
    }
    return ESP_OK;
}
}  // anonymous namespace

uint32_t testLargeBodyDownload(const Manifest& m, ProgressFn progress) {
    g_lastError.clear();
    if (!wifi::isConnected()) { g_lastError = "wifi not connected"; return 0; }
    if (!m.valid)             { g_lastError = "manifest not loaded"; return 0; }

    bool hadCanvas    = ui::canvasActive();
    bool wasBlePaused = ble::isPaused();
    if (hadCanvas)     ui::releaseCanvas();
    if (!wasBlePaused) ble::pause();
    delay(100);
    Serial.printf("[bruce_updater] testLargeBody heap: free=%u largest=%u\n",
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
    struct UiGuard {
        bool hadCanvas, wasBlePaused;
        ~UiGuard() {
            if (!wasBlePaused) ble::resume();
            if (hadCanvas)     ui::tryAcquireCanvas();
        }
    } _uiGuard{hadCanvas, wasBlePaused};

    DiscardSink sink;
    sink.total    = m.size;
    sink.progress = progress;

    esp_http_client_config_t cfg = {};
    cfg.url                = m.url.c_str();
    cfg.timeout_ms         = 60000;
    cfg.crt_bundle_attach  = esp_crt_bundle_attach;
    cfg.event_handler      = discardEventHandler;
    cfg.user_data          = &sink;
    cfg.transport_type     = HTTP_TRANSPORT_OVER_SSL;
    cfg.buffer_size        = 4096;
    cfg.buffer_size_tx     = 4096;
    cfg.keep_alive_enable  = true;
    cfg.disable_auto_redirect = false;
    cfg.max_redirection_count = 10;

    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) { g_lastError = "discard client init"; return 0; }

    Serial.println("[bruce_updater] testLargeBody perform starting");
    esp_err_t err  = esp_http_client_perform(c);
    int status     = esp_http_client_get_status_code(c);
    int cl         = esp_http_client_get_content_length(c);
    Serial.printf("[bruce_updater] testLargeBody perform=%s status=%d cl=%d bytes=%u\n",
                  esp_err_to_name(err), status, cl, (unsigned)sink.bytes);
    esp_http_client_cleanup(c);

    if (err != ESP_OK) {
        char buf[80];
        snprintf(buf, sizeof(buf), "perform: %s", esp_err_to_name(err));
        g_lastError = buf;
        return sink.bytes;   // return partial count for diagnosis
    }
    if (status != 200) {
        char buf[64];
        snprintf(buf, sizeof(buf), "http %d", status);
        g_lastError = buf;
        return sink.bytes;
    }
    return sink.bytes;
}
#else
uint32_t testLargeBodyDownload(const Manifest&, ProgressFn) {
    g_lastError = "esp_http_client only in IDF5 build";
    return 0;
}
#endif

}  // namespace bruce_updater
