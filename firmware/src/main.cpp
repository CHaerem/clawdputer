// clawdputer firmware entrypoint.
//
// Boots core services and runs the active app's lifecycle. The app registry
// is populated by static initialisers in each apps/<name>/*.cpp; this file
// stays agnostic of which apps are linked in.

#include <Arduino.h>
#include <M5Cardputer.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>

#include <string>

#include "core/app.h"
#include "core/key.h"
#include "core/registry.h"
#include "services/audio.h"
#include "services/ble.h"
#include "services/bridge.h"
#include "services/crashlog.h"
#include "services/health.h"
#include "services/identity.h"
#include "services/imu.h"
#include "services/ota.h"
#include "services/power.h"
#include "services/settings.h"
#include "services/sd.h"
#include "services/sealed.h"
#include "services/bruce_updater.h"
#include "services/updater.h"
#include "services/wifi.h"

extern "C" void clawd_bridge_tick();
#include "ui/canvas.h"

namespace {

const App* g_active  = nullptr;
const App* g_pending = nullptr;

void applyServices(uint32_t needed) {
    if (needed & SVC_WIFI) { if (wifi::isPaused()) wifi::resume(); }
    else                   { if (!wifi::isPaused()) wifi::pause(); }

    if (needed & SVC_BLE)  { if (ble::isPaused()) ble::resume(); }
    else                   { if (!ble::isPaused()) ble::pause(); }

    if (needed & SVC_SD)   { if (sd::isPaused()) sd::resume(); }
    else                   { if (!sd::isPaused()) sd::pause(); }

    // Canvas allocation order matters: do this AFTER pause() calls have freed
    // BLE/WiFi heap, so the 32 KB sprite alloc has the best chance of finding
    // a contiguous block. release before the new app's onEnter draws to it.
    if (needed & SVC_CANVAS) ui::tryAcquireCanvas();
    else                     ui::releaseCanvas();
}

void enter(const App* app) {
    if (!app) return;
    if (g_active && g_active->onExit) g_active->onExit();
    applyServices(app->services);
    g_active = app;
    crashlog::noteAppEntered(app->id);
    health::noteAppEntered(app->id);
    if (g_active->onEnter) g_active->onEnter();
    Serial.printf("[clawdputer] entered app: %s\n", g_active->id);
    Serial0.printf("[clawdputer] entered app: %s\n", g_active->id);
}

const App* findApp(const char* id) {
    for (size_t i = 0; i < registry::count(); i++) {
        const App* a = registry::at(i);
        if (strcmp(a->id, id) == 0) return a;
    }
    return nullptr;
}

void goHome() {
    const App* home = findApp("home");
    if (home) enter(home);
    else if (registry::count() > 0) enter(registry::at(0));
}

// ── serial test harness ─────────────────────────────────────────────────────
// Lets a Mac-side script drive the device over USB without anyone pressing
// physical keys. One line of input = one command. Output lines tagged
// `[test]` so the driver can parse them out of the normal serial log.
//
// Commands:
//   home              → go to Home app
//   app <id>          → request switch to app with that id
//   key <token>       → inject a key into the active app's onKey
//                        printable: any single ASCII char (eg. 'a')
//                        named: enter, tab, back, up, down, left, right
//   state             → print [test] state app=<id>
//   clearcrash        → ack the crashlog flag so Report stops auto-launching
//
// Gated only on Serial being initialized (it is — we call Serial.begin in
// setup before this harness ticks). The commands have no security; this
// is a debug-only path. If the device is in the field, no Mac is plugged
// in, so it's inert.

std::string g_testCmdBuf;

void testEmitState() {
    Serial.printf("[test] state app=%s heap=%u largest=%u\n",
                  g_active ? g_active->id : "(none)",
                  (unsigned)ESP.getFreeHeap(),
                  (unsigned)ESP.getMaxAllocHeap());
}

char testDecodeKeyToken(const std::string& tok) {
    if (tok.size() == 1) return tok[0];
    if (tok == "enter") return '\n';
    if (tok == "tab")   return '\t';
    if (tok == "back")  return '\b';
    if (tok == "esc")   return key::Esc;
    if (tok == "up")    return key::Up;
    if (tok == "down")  return key::Down;
    if (tok == "left")  return key::Left;
    if (tok == "right") return key::Right;
    return 0;
}

void processTestCommand(const std::string& line) {
    if (line.empty()) return;
    if (line == "home") {
        goHome();
        Serial.println("[test] ok home");
        return;
    }
    if (line == "state") { testEmitState(); return; }
    if (line == "clearcrash") {
        crashlog::acknowledgePriorCrash();
        Serial.println("[test] ok clearcrash");
        return;
    }
    if (line == "tls_largebody") {
        // Diagnostic: full 4 MB download from manifest URL with bytes
        // discarded — bisects whether IDF5/mbedtls 3.x fixes the
        // -0x7100 BAD_INPUT_DATA bug independent of OTA/SD plumbing.
        bruce_updater::Manifest m;
        if (!bruce_updater::fetchManifest(m)) {
            Serial.printf("[test] err tls_largebody: manifest %s\n",
                          bruce_updater::lastError().c_str());
            return;
        }
        auto progressFn = +[](int pct, uint32_t bytes, uint32_t total) {
            Serial.printf("[test] tls_largebody progress=%d%% %u/%u\n",
                          pct, bytes, total);
        };
        uint32_t got = bruce_updater::testLargeBodyDownload(m, progressFn);
        if (got == m.size && bruce_updater::lastError().empty()) {
            Serial.printf("[test] ok tls_largebody %u bytes verified\n", got);
        } else {
            Serial.printf("[test] err tls_largebody got=%u/%u err=%s\n",
                          got, (unsigned)m.size,
                          bruce_updater::lastError().c_str());
        }
        return;
    }
    if (line == "boot_factory") {
        // Diagnostic: flip the boot partition to factory and restart.
        // Used when the PIO USB upload landed our image in ota_0 (so
        // OTA flows hit PARTITION_CONFLICT) — booting factory lets the
        // older firmware OTA the new image into ota_0 cleanly.
        const esp_partition_t* f = esp_partition_find_first(
            ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY,
            nullptr);
        if (!f) { Serial.println("[test] err boot_factory: no factory"); return; }
        esp_err_t e = esp_ota_set_boot_partition(f);
        if (e != ESP_OK) {
            Serial.printf("[test] err boot_factory: %s\n", esp_err_to_name(e));
            return;
        }
        Serial.println("[test] ok boot_factory — restarting in 500ms");
        delay(500);
        ESP.restart();
        return;
    }
    if (line == "ota_install") {
        // Same flow as the Settings → check & install button, but
        // triggered over the test harness so we capture every log
        // line on serial without the user touching the device.
        Serial.println("[test] ota_install: calling installNow()…");
        updater::installNow();
        Serial.printf("[test] ota_install done. status=%s lastError=%s\n",
                      updater::statusText(),
                      updater::lastError().c_str());
        return;
    }
    if (line == "ota_state") {
        Serial.printf("[test] ota_state status=%s latest=%s lastError=%s\n",
                      updater::statusText(),
                      updater::latestVersion().c_str(),
                      updater::lastError().c_str());
        return;
    }
    if (line == "sealed_pat") {
        // Verify sealed PAT decrypts on the current firmware build. On
        // IDF5 this exercises mbedtls 3.x's AES-GCM API — the sealed
        // PAT is the canary for whether per-device secrets survive the
        // framework swap.
        std::string pat = sealed::unsealGithubPat();
        if (pat.empty()) {
            Serial.println("[test] err sealed_pat: decrypt failed or empty");
        } else {
            Serial.printf("[test] ok sealed_pat: %zu bytes, prefix=%.4s…\n",
                          pat.size(), pat.c_str());
        }
        return;
    }
    if (line == "bruce_install") {
        // Test command: trigger an actual Bruce binary download into
        // ota_0 via esp_https_ota. Only meaningful on the IDF5 build —
        // on IDF4 builds the function reports "not implemented". Used
        // to bisect whether mbedtls 3.x fixes the large-body TLS read
        // bug independent of any UI flow.
        bruce_updater::Manifest m;
        if (!bruce_updater::fetchManifest(m)) {
            Serial.printf("[test] err bruce_install: %s\n",
                          bruce_updater::lastError().c_str());
            return;
        }
        auto progressFn = +[](int pct, uint32_t written, uint32_t total) {
            Serial.printf("[test] bruce_install progress=%d%% %u/%u\n",
                          pct, written, total);
        };
        bool ok = bruce_updater::installToOta0(m, progressFn);
        if (ok) {
            Serial.printf("[test] ok bruce_install sha=%s\n", m.sha.c_str());
        } else {
            Serial.printf("[test] err bruce_install: %s\n",
                          bruce_updater::lastError().c_str());
        }
        return;
    }
    if (line.rfind("app ", 0) == 0) {
        std::string id = line.substr(4);
        const App* a = findApp(id.c_str());
        if (!a) {
            Serial.printf("[test] err app: no such id '%s'\n", id.c_str());
            return;
        }
        g_pending = a;   // applied on the next loop iteration
        Serial.printf("[test] ok app %s\n", id.c_str());
        return;
    }
    if (line.rfind("key ", 0) == 0) {
        std::string tok = line.substr(4);
        char k = testDecodeKeyToken(tok);
        if (k == 0) {
            Serial.printf("[test] err key: bad token '%s'\n", tok.c_str());
            return;
        }
        if (g_active && g_active->onKey) {
            g_active->onKey(k);
            Serial.printf("[test] ok key %s\n", tok.c_str());
        } else {
            Serial.println("[test] err key: no active app");
        }
        return;
    }
    Serial.printf("[test] err unknown '%s'\n", line.c_str());
}

void pumpTestHarness() {
    while (Serial.available()) {
        char ch = (char)Serial.read();
        if (ch == '\r') continue;
        if (ch == '\n') {
            processTestCommand(g_testCmdBuf);
            g_testCmdBuf.clear();
        } else if (g_testCmdBuf.size() < 128) {
            g_testCmdBuf.push_back(ch);
        }
    }
}

// Last keystate snapshot — read by the home app to render an on-screen
// debug line. Helpful when a key combo isn't doing what we expect.
struct LastKey {
    bool        fn, opt, shift, ctrl, alt, tab, del, enter, space;
    std::string word;
    uint32_t    at;
} g_lastKey;

// Long-press G0 (≥1500 ms) is the universal "go home" gesture — works
// from any clawdputer app, and from any guest firmware that's patched to
// honor the same convention (our Bruce fork picks it up and reboots back
// to factory). Short press is just an activity ping that keeps the
// device awake; the active app's onKey doesn't see it. Tab used to be
// the home shortcut but has been freed so apps can use it (chat
// autocomplete, SSH tab-completion, etc.).
constexpr uint32_t HOME_HOLD_MS = 1500;

void dispatchSideButton() {
    static uint32_t pressedAt = 0;
    static bool     homeFired = false;

    if (M5Cardputer.BtnA.wasPressed()) {
        power::noteActivity();
        pressedAt = millis();
        homeFired = false;
    }
    if (M5Cardputer.BtnA.isPressed() && !homeFired &&
        millis() - pressedAt >= HOME_HOLD_MS) {
        homeFired = true;
        goHome();
    }
}

void dispatchKeys() {
    // isChange() has a side effect (updates _last_key_size) so we MUST
    // only call it once per loop iteration. Putting it anywhere else in
    // the loop steals the edge transition.
    if (!M5Cardputer.Keyboard.isChange()) return;
    if (!M5Cardputer.Keyboard.isPressed()) return;
    power::noteActivity();
    // Any keypress also cancels a pending low-battery sleep countdown.
    if (power::lowBatteryWarning()) power::cancelLowBatteryWarning();
    auto state = M5Cardputer.Keyboard.keysState();

    g_lastKey.fn    = state.fn;
    g_lastKey.opt   = state.opt;
    g_lastKey.shift = state.shift;
    g_lastKey.ctrl  = state.ctrl;
    g_lastKey.alt   = state.alt;
    g_lastKey.tab   = state.tab;
    g_lastKey.del   = state.del;
    g_lastKey.enter = state.enter;
    g_lastKey.space = state.space;
    g_lastKey.word.clear();
    for (char c : state.word) g_lastKey.word.push_back(c);
    g_lastKey.at = millis();

    Serial.printf("[key] fn=%d opt=%d shift=%d tab=%d enter=%d del=%d word='",
                  (int)state.fn, (int)state.opt, (int)state.shift,
                  (int)state.tab, (int)state.enter, (int)state.del);
    for (char c : state.word) Serial.printf("%c", c);
    Serial.println("'");

    if (!g_active || !g_active->onKey) return;

    // Translate ; . , / to arrow keys when either Fn is held (standard
    // Cardputer convention) OR the active app is menu-style. Text-input
    // apps (keysAsArrows=false) only get the arrow translation with Fn.
    bool aliasArrows = state.fn || g_active->keysAsArrows;
    for (char ch : state.word) {
        if (aliasArrows) {
            switch (ch) {
                case ';': g_active->onKey(key::Up);    continue;
                case '.': g_active->onKey(key::Down);  continue;
                case ',': g_active->onKey(key::Left);  continue;
                case '/': g_active->onKey(key::Right); continue;
                default: break;
            }
        }
        g_active->onKey(ch);
    }
    if (state.enter) g_active->onKey('\n');
    if (state.del)   g_active->onKey('\b');
    if (state.tab)   g_active->onKey('\t');
}

}  // namespace

// Apps call this to queue a switch. Applied at the start of the next loop
// iteration so the caller's onKey/onTick can return cleanly first.
void clawd_request_app(const App* app) { g_pending = app; }

extern "C" const char* clawd_last_key_summary() {
    static char buf[80];
    snprintf(buf, sizeof(buf),
             "fn=%d opt=%d sh=%d en=%d del=%d w='%.20s'",
             (int)g_lastKey.fn, (int)g_lastKey.opt, (int)g_lastKey.shift,
             (int)g_lastKey.enter, (int)g_lastKey.del, g_lastKey.word.c_str());
    return buf;
}

void setup() {
    // UART0 ping as the very first action — used by the Wokwi smoke
    // test to disambiguate "Wokwi can see UART0" from "M5Cardputer.begin
    // hung." On real hardware UART0 is unused outside the dock header,
    // so the extra bytes are harmless.
    Serial0.begin(115200);
    Serial0.println();
    Serial0.println("[clawdputer] pre-init");

    auto cfg = M5.config();
    // Without this, autodetect in Wokwi (where the ST7789 doesn't reply
    // to panel-ID reads) lands on board_M5PowerHub via the I2C 0x50
    // probe on GPIO 45/48, then watchdog-panics in PowerHub-specific
    // init. On real Cardputer hardware autodetect always succeeds, so
    // this fallback is never consulted.
    cfg.fallback_board = m5::board_t::board_M5Cardputer;
#ifdef CLAWD_WOKWI_BUILD
    // Wokwi doesn't emulate the Cardputer's IMU, RTC, mic, or speaker
    // — M5Unified's init for any of them stalls on I2C/I2S transfers
    // that never ACK. Disable them so begin() can return and we reach
    // the launcher. Real-hardware builds use the defaults (all on).
    cfg.internal_imu = false;
    cfg.internal_rtc = false;
    cfg.internal_mic = false;
    cfg.internal_spk = false;
    cfg.clear_display = false;
    cfg.output_power = false;
#endif
    M5Cardputer.begin(cfg, true);
    M5Cardputer.Display.setRotation(1);

    Serial.begin(115200);
    delay(200);
    Serial.println();
    Serial.println("[clawdputer] boot");

    // Stage 2 of the dual-boot self-update. If installNow() flipped boot to
    // ota_0 in a previous session, this finalizes by copying ota_0 → factory
    // and rebooting into factory. No-op when there's no pending upgrade, so
    // safe to call on every boot. Runs before any other service so the heap
    // is uncontested and the screen is the only thing initialised.
    updater::applyPendingFactoryUpgrade();
    Serial.printf("[clawdputer] %u app(s) registered\n", (unsigned)registry::count());
    Serial0.println("[clawdputer] boot");
    Serial0.printf("[clawdputer] %u app(s) registered\n", (unsigned)registry::count());

    // Touching ui::display() triggers the canvas allocation so we know up
    // front whether the backbuffer is available. Allocated first because
    // the sprite needs a single large contiguous heap block — once BLE
    // and WiFi have run their begin(), the heap is fragmented enough
    // that the canvas alloc may fail even with plenty of total bytes.
    (void)ui::display();

    power::begin();
    settings::begin();
    audio::begin();
    imu::begin();
    updater::begin();
    bruce_updater::begin();
    identity::begin();
    // ble::begin() is deferred — applyServices() will reinit on first SVC_BLE
    // app entry. Saves ~90 KB of heap during boot so the canvas alloc can
    // grab a contiguous block.
    wifi::begin();
    sd::begin();
    // crashlog needs sd::isAvailable() so init order is sd → crashlog.
    crashlog::begin();
    health::begin();
    bridge::begin();

    goHome();
    if (!g_active) Serial.println("[clawdputer] no apps registered — idle");

    // Auto-prompt the report app when the previous boot was a crash. Done
    // after goHome() so home renders first and the user sees the device
    // boot normally before the prompt comes up.
    if (crashlog::hasPriorCrash()) {
        const App* report = findApp("report");
        if (report) clawd_request_app(report);
    }
}

void loop() {
    M5Cardputer.update();
    pumpTestHarness();
    ota::tick();
    updater::tick();
    crashlog::tick();
    health::tick();
    clawd_bridge_tick();
    if (ota::isUpdating()) {
        delay(5);
        return;
    }
    if (g_pending && g_pending != g_active) {
        const App* next = g_pending;
        g_pending = nullptr;
        enter(next);
    }
    dispatchSideButton();
    dispatchKeys();
    // IMU polled at ~10 Hz instead of the full loop rate — shake events
    // are still caught reliably and we save a noticeable bit of current.
    static uint32_t lastImuTick = 0;
    uint32_t now = millis();
    if (now - lastImuTick >= 100) {
        lastImuTick = now;
        imu::tick();
    }
    if (g_active && g_active->onTick) g_active->onTick();
    if (g_active && g_active->onDraw) g_active->onDraw();

    // Overlay the low-battery countdown on top of whatever just rendered.
    if (power::lowBatteryWarning()) {
        auto& d = ui::display();
        int boxY = 50;
        d.fillRoundRect(20, boxY, SCREEN_W - 40, 38, 6, 0x4800);
        d.drawRoundRect(20, boxY, SCREEN_W - 40, 38, 6, 0xFD20);
        d.setTextSize(1);
        d.setTextColor(0xFFFF);
        d.setCursor(28, boxY + 6);
        d.print("low battery — sleeping in");
        d.setTextSize(2);
        d.setTextColor(0xF800);
        d.setCursor(28, boxY + 18);
        char buf[16];
        snprintf(buf, sizeof(buf), "%d s", power::lowBatterySecondsLeft());
        d.print(buf);
        d.setTextSize(1);
        d.setTextColor(0xC618);
        d.setCursor(120, boxY + 24);
        d.print("any key cancels");
        ui::flush();
    }

    power::tick();
    delay(power::loopDelayMs());
}
