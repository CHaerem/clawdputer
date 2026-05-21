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

#include "wifi.h"

namespace {

constexpr const char* MANIFEST_URL =
    "https://github.com/CHaerem/Bruce/releases/latest/download/manifest.json";
constexpr uint16_t MANIFEST_TIMEOUT_MS = 15000;

extern "C" const uint8_t kRootCABundleStart[] asm("_binary_x509_crt_bundle_start");

bruce_updater::Manifest g_cached;
std::string             g_installedSha;
std::string             g_lastError;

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

}  // namespace bruce_updater
