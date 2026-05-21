// Bruce — guest firmware launcher tile (GitOps live install).
//
// Pressing Enter on an "update available" state streams the latest
// Bruce firmware.bin from the CHaerem/Bruce GitHub release directly
// into the ota_0 partition via esp_https_ota (mbedtls 3.x handles
// the release-assets.githubusercontent.com redirect cleanly on the
// IDF5 build). Once written, flips the boot pointer to ota_0 and
// restarts — Bruce comes up next.
//
// "Boot Bruce" (Enter on Ready) just flips the boot pointer to ota_0
// without re-downloading. The earlier SD-card path is gone — see
// the pre-idf5-migration tag for the previous design.
//
// On the cardputer-idf4 fallback env, installToOta0 is stubbed out
// and we surface an error tile. Live install is IDF5-only because
// it depends on mbedtls 3.x.

#include <Arduino.h>
#include <M5Cardputer.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>

#include <algorithm>
#include <string>

#include "core/app.h"
#include "core/key.h"
#include "services/bruce_updater.h"
#include "services/wifi.h"
#include "ui/canvas.h"
#include "ui/statusbar.h"

namespace {

enum class Stage : uint8_t {
    Checking,       // fetching manifest (blocking ~2-5 s)
    Ready,          // ota_0 holds bruce build matching manifest
    UpdateAvail,    // ota_0 holds a different sha (or none) — download offered
    Offline,        // manifest fetch failed; can still boot existing ota_0
    Downloading,    // esp_https_ota in progress; main loop is blocked
    Success,        // brief frame before esp_restart
    Error,
};

Stage       g_stage   = Stage::Checking;
bool        g_dirty   = true;
std::string g_error;

bruce_updater::Manifest g_manifest;

// Progress as reported by installToOta0's ProgressFn.
uint32_t g_dlPct       = 0;
uint32_t g_dlBytes     = 0;
uint32_t g_dlTotal     = 0;

void setError(const char* msg) {
    g_error = msg;
    g_stage = Stage::Error;
    g_dirty = true;
}

bool ota0Holds(const std::string& sha) {
    if (sha.empty()) return false;
    return bruce_updater::installedSha() == sha;
}

void resolveStageAfterCheck() {
    if (g_manifest.valid) {
        if (ota0Holds(g_manifest.sha)) {
            g_stage = Stage::Ready;
        } else {
            g_stage = Stage::UpdateAvail;
        }
    } else if (!bruce_updater::installedSha().empty()) {
        g_stage = Stage::Offline;
    } else {
        setError("manifest fetch failed; never installed");
        return;
    }
    g_dirty = true;
}

// ── rendering ───────────────────────────────────────────────────────────────

void drawFooter(const char* hint) {
    auto& d = ui::display();
    d.fillRect(0, 124, SCREEN_W, 11, 0x1082);
    d.drawFastHLine(0, 124, SCREEN_W, 0x2945);
    d.setTextColor(0x8C71);
    d.setCursor(4, 127);
    d.print(hint);
}

void renderChecking() {
    auto& d = ui::display();
    ui::beginFrame();
    ui::statusbar::draw();
    d.setTextSize(1);
    d.setTextColor(0xFFFF);
    d.setCursor(6, ui::statusbar::HEIGHT + 4);
    d.print("Bruce");
    d.setCursor(6, ui::statusbar::HEIGHT + 30);
    d.setTextColor(0xFFE0);
    d.print("checking manifest…");
    drawFooter("");
    ui::flush();
}

void renderReady() {
    auto& d = ui::display();
    ui::beginFrame();
    ui::statusbar::draw();
    d.setTextSize(1);

    d.setTextColor(0xFFFF);
    d.setCursor(6, ui::statusbar::HEIGHT + 4);
    d.printf("Bruce %s", g_manifest.sha.c_str());

    d.setTextColor(0x07E0);
    d.setCursor(6, ui::statusbar::HEIGHT + 22);
    d.print("up to date");

    d.setTextColor(0x8C71);
    d.setCursor(6, ui::statusbar::HEIGHT + 40);
    d.printf("%s  •  %.2f MB", g_manifest.date.c_str(),
             g_manifest.size / (1024.0 * 1024.0));

    d.setCursor(6, ui::statusbar::HEIGHT + 60);
    d.setTextColor(0x07FF);
    d.print("power-cycle returns to clawd");

    drawFooter("enter boot   u recheck   hold G0 home");
    ui::flush();
}

void renderUpdateAvail() {
    auto& d = ui::display();
    ui::beginFrame();
    ui::statusbar::draw();
    d.setTextSize(1);

    d.setTextColor(0xFFE0);
    d.setCursor(6, ui::statusbar::HEIGHT + 4);
    d.print("Bruce update available");

    d.setTextColor(0xFFFF);
    d.setCursor(6, ui::statusbar::HEIGHT + 22);
    std::string have = bruce_updater::installedSha();
    if (have.empty()) have = "(none)";
    d.printf("%s -> %s", have.c_str(), g_manifest.sha.c_str());

    d.setTextColor(0x8C71);
    d.setCursor(6, ui::statusbar::HEIGHT + 38);
    d.printf("%.2f MB live download",
             g_manifest.size / (1024.0 * 1024.0));

    if (!have.empty()) {
        d.setCursor(6, ui::statusbar::HEIGHT + 56);
        d.setTextColor(0x07FF);
        d.print("b boots the existing build");
    }

    drawFooter("enter download   u recheck   hold G0 home");
    ui::flush();
}

void renderOffline() {
    auto& d = ui::display();
    ui::beginFrame();
    ui::statusbar::draw();
    d.setTextSize(1);

    d.setTextColor(0xFFE0);
    d.setCursor(6, ui::statusbar::HEIGHT + 4);
    d.print("Bruce (offline)");

    d.setTextColor(0xFFFF);
    d.setCursor(6, ui::statusbar::HEIGHT + 22);
    std::string have = bruce_updater::installedSha();
    if (have.empty()) have = "(unknown)";
    d.printf("installed: %s", have.c_str());

    d.setTextColor(0x8C71);
    d.setCursor(6, ui::statusbar::HEIGHT + 38);
    d.print("manifest fetch failed");

    drawFooter("enter boot   u retry   hold G0 home");
    ui::flush();
}

// Direct-to-LCD painter for the download progress — installToOta0
// releases the canvas before starting, so we go straight to the
// display API.
void renderDownloadProgress() {
    auto& d = M5Cardputer.Display;
    d.fillScreen(BLACK);
    d.setTextSize(2);
    d.setTextColor(WHITE);
    d.setCursor(8, 8);
    d.print("BRUCE OTA");
    d.setTextSize(1);
    d.setCursor(8, 36);
    d.printf("downloading %s", g_manifest.sha.c_str());

    int barX = 8, barY = 56, barW = 224, barH = 10;
    d.drawRect(barX, barY, barW, barH, WHITE);
    int fill = (int)((barW - 2) * g_dlPct / 100);
    d.fillRect(barX + 1, barY + 1, fill, barH - 2, 0x07E0);

    d.setCursor(8, 76);
    d.setTextColor(0xFFFF);
    d.printf("%lu%%   %.2f / %.2f MB",
             (unsigned long)g_dlPct,
             g_dlBytes / (1024.0 * 1024.0),
             g_dlTotal / (1024.0 * 1024.0));

    d.setCursor(8, 96);
    d.setTextColor(0xF800);
    d.print("do not unplug");
}

void renderSuccess() {
    auto& d = ui::display();
    ui::beginFrame();
    ui::statusbar::draw();
    d.setTextSize(1);
    d.setTextColor(0x07E0);
    d.setCursor(6, ui::statusbar::HEIGHT + 4);
    d.print("Bruce booting \xE2\x9C\x93");
    d.setCursor(6, ui::statusbar::HEIGHT + 22);
    d.setTextColor(0xFFFF);
    d.print("rebooting…");
    drawFooter("");
    ui::flush();
}

void renderError() {
    auto& d = ui::display();
    ui::beginFrame();
    ui::statusbar::draw();
    d.setTextSize(1);

    d.setTextColor(0xF800);
    d.setCursor(6, ui::statusbar::HEIGHT + 4);
    d.print("Bruce error");

    d.setTextColor(0xFFFF);
    d.setCursor(6, ui::statusbar::HEIGHT + 22);
    d.print(g_error.c_str());

    d.setTextColor(0x8C71);
    d.setCursor(6, ui::statusbar::HEIGHT + 50);
    d.print("u retry");

    drawFooter("hold G0 home");
    ui::flush();
}

// ── transitions ─────────────────────────────────────────────────────────────

void startCheck() {
    g_stage = Stage::Checking;
    renderChecking();   // immediate feedback before blocking fetch
    bruce_updater::Manifest m;
    bool ok = bruce_updater::fetchManifest(m);
    if (ok) g_manifest = m;
    else    g_manifest = bruce_updater::cachedManifest();   // last good
    resolveStageAfterCheck();
}

void bootOta0() {
    const esp_partition_t* p = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, nullptr);
    if (!p) { setError("ota_0 partition missing"); return; }
    esp_err_t err = esp_ota_set_boot_partition(p);
    if (err != ESP_OK) {
        char buf[64];
        snprintf(buf, sizeof(buf), "set_boot: %s", esp_err_to_name(err));
        setError(buf);
        return;
    }
    g_stage = Stage::Success;
    renderSuccess();
    delay(500);
    esp_restart();
}

void onProgress(int pct, uint32_t written, uint32_t total) {
    g_dlPct   = (uint32_t)pct;
    g_dlBytes = written;
    g_dlTotal = total;
    renderDownloadProgress();
}

void startDownload() {
    if (!g_manifest.valid) { setError("no manifest"); return; }
    if (!wifi::isConnected()) { setError("wifi not connected"); return; }
    g_stage     = Stage::Downloading;
    g_dlPct     = 0;
    g_dlBytes   = 0;
    g_dlTotal   = g_manifest.size;
    renderDownloadProgress();
    bool ok = bruce_updater::installToOta0(g_manifest, onProgress);
    if (!ok) {
        setError(bruce_updater::lastError().c_str());
        return;
    }
    bootOta0();
}

// ── lifecycle ───────────────────────────────────────────────────────────────

void onEnter() {
    g_error.clear();
    startCheck();
}

void onExit() {
    // Nothing persistent to tear down — installToOta0 is synchronous
    // and either completes-then-reboots or returns with an error.
}

void onTick() {
    // Downloads are blocking inside installToOta0 — there's nothing
    // for us to do between frames.
}

void onKey(char ch) {
    switch (g_stage) {
        case Stage::Ready:
            if (ch == '\n')                  bootOta0();
            else if (ch == 'u' || ch == 'U') startCheck();
            break;
        case Stage::UpdateAvail:
            if (ch == '\n')                  startDownload();
            else if (ch == 'b' || ch == 'B') {
                if (!bruce_updater::installedSha().empty()) bootOta0();
            }
            else if (ch == 'u' || ch == 'U') startCheck();
            break;
        case Stage::Offline:
            if (ch == '\n')                  bootOta0();
            else if (ch == 'u' || ch == 'U') startCheck();
            break;
        case Stage::Error:
            if (ch == 'u' || ch == 'U')      startCheck();
            break;
        default:
            break;
    }
}

void onDraw() {
    if (!g_dirty) return;
    switch (g_stage) {
        case Stage::Checking:     renderChecking();    break;
        case Stage::Ready:        renderReady();       break;
        case Stage::UpdateAvail:  renderUpdateAvail(); break;
        case Stage::Offline:      renderOffline();     break;
        case Stage::Downloading:  /* painted from progress cb */ break;
        case Stage::Success:      renderSuccess();     break;
        case Stage::Error:        renderError();       break;
    }
    g_dirty = false;
}

App bruce_app = {
    .id           = "bruce",
    .name         = "Bruce",
    .description  = "Pentest firmware",
    .services     = SVC_WIFI | SVC_CANVAS,
    .onEnter      = onEnter,
    .onExit       = onExit,
    .onTick       = onTick,
    .onKey        = onKey,
    .onDraw       = onDraw,
    .onEvent      = nullptr,
};

}  // namespace

REGISTER_APP(bruce_app);
