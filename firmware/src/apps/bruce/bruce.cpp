// Bruce — a "guest firmware" launcher tile with built-in GitOps.
//
// User flow:
//   tap tile → checking manifest → one of:
//     • "Bruce vX ready" → Enter boots from SD into ota_0
//     • "Update vX → vY"  → U downloads new bin to SD, Enter boots current
//     • "Not installed"   → Enter downloads bin to SD, then auto-prompt boot
//     • "Offline"         → boot from SD if present, else error
//
// Manifest comes from the Bruce-fork's GitHub release (handled in
// services/bruce_updater). Once /bruce.bin is on SD, the boot path is
// identical to before: stream the file into the ota_0 partition, mark
// PENDING_VERIFY, flip the boot pointer, esp_restart. ota_0 rollback
// brings us back to clawdputer on the next reboot.

#include <Arduino.h>
#include <M5Cardputer.h>
#include <SD.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>

#include <algorithm>
#include <string>

#include "core/app.h"
#include "core/key.h"
#include "services/bruce_updater.h"
#include "services/sd.h"
#include "services/wifi.h"
#include "ui/canvas.h"
#include "ui/statusbar.h"

namespace {

enum class Stage : uint8_t {
    Checking,       // fetching manifest (blocking ~2-5 s)
    Ready,          // /bruce.bin matches manifest — boot or check updates
    UpdateAvail,    // /bruce.bin present but older than manifest
    NotInstalled,   // no /bruce.bin, manifest known
    Offline,        // /bruce.bin present, manifest fetch failed — best-effort boot
    Downloading,    // streaming firmware.bin from GitHub onto SD
    Loading,        // streaming SD → ota_0 (the boot path)
    Success,        // brief "done — rebooting…" frame before esp_restart
    Error,
};

constexpr const char* kBruceFile      = "/bruce.bin";
constexpr size_t      kMinValidSize   = 100 * 1024;
constexpr size_t      kChunkBytes     = 4 * 1024;
constexpr size_t      kOta0Capacity   = 0x500000;

uint8_t g_chunkBuf[kChunkBytes];

Stage       g_stage   = Stage::Checking;
bool        g_dirty   = true;
std::string g_error;

bruce_updater::Manifest g_manifest;

File        g_file;
size_t      g_fileBytes = 0;     // size of /bruce.bin on SD (read at preflight)
size_t      g_written   = 0;
int         g_dlPct     = 0;
uint32_t    g_dlWritten = 0;
uint32_t    g_dlTotal   = 0;

const esp_partition_t* g_target    = nullptr;
esp_ota_handle_t       g_otaHandle = 0;
bool                   g_otaInProgress = false;

void drawFooter(const char* hint) {
    auto& d = ui::display();
    d.fillRect(0, 124, SCREEN_W, 11, 0x1082);
    d.drawFastHLine(0, 124, SCREEN_W, 0x2945);
    d.setTextColor(0x8C71);
    d.setCursor(4, 127);
    d.print(hint);
}

void setError(const char* msg) {
    g_error = msg;
    g_stage = Stage::Error;
    if (g_otaInProgress) {
        esp_ota_abort(g_otaHandle);
        g_otaInProgress = false;
    }
    if (g_file) g_file.close();
    g_dirty = true;
}

bool sdHasBruceFile(size_t& outSize) {
    outSize = 0;
    if (!sd::isAvailable()) return false;
    File f = SD.open(kBruceFile, "r");
    if (!f) return false;
    outSize = f.size();
    f.close();
    return outSize >= kMinValidSize && outSize <= kOta0Capacity;
}

void resolveStageAfterCheck() {
    size_t sz = 0;
    bool hasFile = sdHasBruceFile(sz);
    g_fileBytes = sz;

    if (g_manifest.valid) {
        if (!hasFile) {
            g_stage = Stage::NotInstalled;
        } else if (g_manifest.sha != bruce_updater::installedSha()) {
            g_stage = Stage::UpdateAvail;
        } else {
            g_stage = Stage::Ready;
        }
    } else {
        if (hasFile) {
            g_stage = Stage::Offline;
        } else {
            setError("Bruce not installed (offline)");
            return;
        }
    }
    g_dirty = true;
}

// ── rendering ───────────────────────────────────────────────────────────────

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
             g_fileBytes / (1024.0 * 1024.0));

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
    if (have.empty()) have = "(unknown)";
    d.printf("%s -> %s", have.c_str(), g_manifest.sha.c_str());

    d.setTextColor(0x8C71);
    d.setCursor(6, ui::statusbar::HEIGHT + 38);
    d.printf("%s  •  %.2f MB", g_manifest.date.c_str(),
             g_manifest.size / (1024.0 * 1024.0));

    drawFooter("u update   enter boot current   hold G0 home");
    ui::flush();
}

void renderNotInstalled() {
    auto& d = ui::display();
    ui::beginFrame();
    ui::statusbar::draw();
    d.setTextSize(1);

    d.setTextColor(0xFFE0);
    d.setCursor(6, ui::statusbar::HEIGHT + 4);
    d.print("Bruce not installed");

    d.setTextColor(0xFFFF);
    d.setCursor(6, ui::statusbar::HEIGHT + 22);
    d.printf("latest: %s", g_manifest.sha.c_str());

    d.setTextColor(0x8C71);
    d.setCursor(6, ui::statusbar::HEIGHT + 38);
    d.printf("%s  •  %.2f MB", g_manifest.date.c_str(),
             g_manifest.size / (1024.0 * 1024.0));

    d.setCursor(6, ui::statusbar::HEIGHT + 60);
    d.setTextColor(0x07FF);
    d.print("install to SD, then boot");

    drawFooter("enter install   hold G0 home");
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
    if (have.empty()) have = "(unknown sha)";
    d.printf("installed: %s", have.c_str());

    d.setTextColor(0x8C71);
    d.setCursor(6, ui::statusbar::HEIGHT + 38);
    d.printf("size %.2f MB on SD", g_fileBytes / (1024.0 * 1024.0));

    drawFooter("enter boot   u recheck   hold G0 home");
    ui::flush();
}

void renderDownloading() {
    auto& d = ui::display();
    ui::beginFrame();
    ui::statusbar::draw();
    d.setTextSize(1);

    d.setTextColor(0xFFE0);
    d.setCursor(6, ui::statusbar::HEIGHT + 4);
    d.print("Downloading Bruce…");

    int barX = 6, barY = ui::statusbar::HEIGHT + 26, barW = SCREEN_W - 12, barH = 18;
    d.drawRoundRect(barX, barY, barW, barH, 3, 0x2945);
    int fill = (barW - 4) * g_dlPct / 100;
    if (fill > 0) d.fillRoundRect(barX + 2, barY + 2, fill, barH - 4, 2, 0x07FF);

    d.setCursor(6, barY + barH + 6);
    d.setTextColor(0xFFFF);
    d.printf("%d%%   %.2f / %.2f MB", g_dlPct,
             g_dlWritten / (1024.0 * 1024.0),
             g_dlTotal   / (1024.0 * 1024.0));

    d.setCursor(6, barY + barH + 18);
    d.setTextColor(0xF800);
    d.print("do not power off");

    drawFooter("");
    ui::flush();
}

void renderLoading() {
    auto& d = ui::display();
    ui::beginFrame();
    ui::statusbar::draw();
    d.setTextSize(1);

    d.setTextColor(0xFFE0);
    d.setCursor(6, ui::statusbar::HEIGHT + 4);
    d.print("Loading Bruce…");

    int pct = g_fileBytes > 0 ? (int)((100ULL * g_written) / g_fileBytes) : 0;
    int barX = 6, barY = ui::statusbar::HEIGHT + 26, barW = SCREEN_W - 12, barH = 18;
    d.drawRoundRect(barX, barY, barW, barH, 3, 0x2945);
    int fill = (barW - 4) * pct / 100;
    if (fill > 0) d.fillRoundRect(barX + 2, barY + 2, fill, barH - 4, 2, 0x07E0);

    d.setCursor(6, barY + barH + 6);
    d.setTextColor(0xFFFF);
    d.printf("%d%%   %.2f / %.2f MB", pct,
             g_written   / (1024.0 * 1024.0),
             g_fileBytes / (1024.0 * 1024.0));

    d.setCursor(6, barY + barH + 18);
    d.setTextColor(0xF800);
    d.print("do not power off");

    drawFooter("");
    ui::flush();
}

void renderSuccess() {
    auto& d = ui::display();
    ui::beginFrame();
    ui::statusbar::draw();
    d.setTextSize(1);
    d.setTextColor(0x07E0);
    d.setCursor(6, ui::statusbar::HEIGHT + 4);
    d.print("Bruce loaded \xE2\x9C\x93");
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
    d.print("u retry   enter recheck");

    drawFooter("hold G0 home");
    ui::flush();
}

// ── network + flash plumbing ────────────────────────────────────────────────

// Called by bruce_updater during the SD download. Updates progress vars
// and renders a fresh frame so the user sees the bar move.
void dlProgress(int pct, uint32_t written, uint32_t total) {
    g_dlPct     = pct;
    g_dlWritten = written;
    g_dlTotal   = total;
    g_dirty     = true;
    renderDownloading();
}

void startCheck() {
    g_stage = Stage::Checking;
    renderChecking();   // immediate feedback before blocking fetch
    bruce_updater::Manifest m;
    bool ok = bruce_updater::fetchManifest(m);
    if (ok) g_manifest = m;
    else    g_manifest = bruce_updater::cachedManifest();   // last good
    resolveStageAfterCheck();
}

void startDownload() {
    if (!g_manifest.valid) { setError("no manifest to download"); return; }
    g_stage     = Stage::Downloading;
    g_dlPct     = 0;
    g_dlWritten = 0;
    g_dlTotal   = g_manifest.size;
    renderDownloading();

    bool ok = bruce_updater::downloadToSd(g_manifest, dlProgress);
    if (!ok) {
        std::string err = "download: " + bruce_updater::lastError();
        setError(err.c_str());
        return;
    }
    // After successful download, re-evaluate. Should land in Ready.
    resolveStageAfterCheck();
}

void startLoading() {
    if (!sd::isAvailable()) { setError("No SD card mounted"); return; }
    g_file = SD.open(kBruceFile, "r");
    if (!g_file) { setError("/bruce.bin not on SD"); return; }
    g_fileBytes = g_file.size();
    if (g_fileBytes < kMinValidSize) {
        g_file.close();
        setError("/bruce.bin too small");
        return;
    }
    if (g_fileBytes > kOta0Capacity) {
        g_file.close();
        setError("/bruce.bin too big for ota_0");
        return;
    }
    g_target = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, nullptr);
    if (!g_target) {
        g_file.close();
        setError("ota_0 partition missing");
        return;
    }
    esp_err_t err = esp_ota_begin(g_target, g_fileBytes, &g_otaHandle);
    if (err != ESP_OK) {
        g_file.close();
        char buf[64];
        snprintf(buf, sizeof(buf), "esp_ota_begin: %s", esp_err_to_name(err));
        setError(buf);
        return;
    }
    g_otaInProgress = true;
    g_written       = 0;
    g_stage         = Stage::Loading;
    g_dirty         = true;
}

// ── lifecycle ───────────────────────────────────────────────────────────────

void onEnter() {
    g_error.clear();
    g_written = 0;
    g_otaInProgress = false;
    // Check manifest unconditionally on entry. Cheap when network is up
    // (one HTTPS GET to a tiny JSON), and the only way to surface new
    // releases. If you've been on this tile recently and want to skip
    // the recheck, just don't re-enter.
    startCheck();
}

void onExit() {
    if (g_otaInProgress) {
        esp_ota_abort(g_otaHandle);
        g_otaInProgress = false;
    }
    if (g_file) g_file.close();
}

void onTick() {
    if (g_stage != Stage::Loading) return;

    size_t  remaining = g_fileBytes - g_written;
    size_t  toRead    = std::min(kChunkBytes, remaining);
    size_t  n         = g_file.read(g_chunkBuf, toRead);
    if (n == 0) {
        if (g_written < g_fileBytes) setError("SD read failed mid-stream");
        return;
    }
    esp_err_t err = esp_ota_write(g_otaHandle, g_chunkBuf, n);
    if (err != ESP_OK) {
        char emsg[64];
        snprintf(emsg, sizeof(emsg), "esp_ota_write: %s", esp_err_to_name(err));
        setError(emsg);
        return;
    }
    g_written += n;
    g_dirty = true;

    if (g_written >= g_fileBytes) {
        err = esp_ota_end(g_otaHandle);
        g_otaInProgress = false;
        g_file.close();
        if (err != ESP_OK) {
            char emsg[64];
            snprintf(emsg, sizeof(emsg), "esp_ota_end: %s", esp_err_to_name(err));
            setError(emsg);
            return;
        }
        err = esp_ota_set_boot_partition(g_target);
        if (err != ESP_OK) {
            char emsg[64];
            snprintf(emsg, sizeof(emsg), "set_boot: %s", esp_err_to_name(err));
            setError(emsg);
            return;
        }
        g_stage = Stage::Success;
        renderSuccess();
        delay(500);
        esp_restart();
    }
}

void onKey(char ch) {
    switch (g_stage) {
        case Stage::Ready:
            if (ch == '\n')              startLoading();
            else if (ch == 'u' || ch == 'U') startCheck();
            break;
        case Stage::UpdateAvail:
            if (ch == 'u' || ch == 'U') startDownload();
            else if (ch == '\n')         startLoading();
            break;
        case Stage::NotInstalled:
            if (ch == '\n')              startDownload();
            break;
        case Stage::Offline:
            if (ch == '\n')              startLoading();
            else if (ch == 'u' || ch == 'U') startCheck();
            break;
        case Stage::Error:
            if (ch == 'u' || ch == 'U')  startDownload();
            else if (ch == '\n')         startCheck();
            break;
        default:
            break;
    }
}

void onDraw() {
    if (!g_dirty) return;
    switch (g_stage) {
        case Stage::Checking:     renderChecking();     break;
        case Stage::Ready:        renderReady();        break;
        case Stage::UpdateAvail:  renderUpdateAvail();  break;
        case Stage::NotInstalled: renderNotInstalled(); break;
        case Stage::Offline:      renderOffline();      break;
        case Stage::Downloading:  renderDownloading();  break;
        case Stage::Loading:      renderLoading();      break;
        case Stage::Success:      renderSuccess();      break;
        case Stage::Error:        renderError();        break;
    }
    g_dirty = false;
}

App bruce_app = {
    .id           = "bruce",
    .name         = "Bruce",
    .description  = "Pentest firmware",
    // SVC_WIFI lets the manifest fetch + download happen; SVC_SD is the
    // download target + the source for ota_0 streaming; SVC_CANVAS for
    // the progress UI.
    .services     = SVC_WIFI | SVC_SD | SVC_CANVAS,
    .onEnter      = onEnter,
    .onExit       = onExit,
    .onTick       = onTick,
    .onKey        = onKey,
    .onDraw       = onDraw,
    .onEvent      = nullptr,
};

}  // namespace

REGISTER_APP(bruce_app);
