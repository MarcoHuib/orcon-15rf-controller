// net.cpp — WiFi (STA + SoftAP), web UI + setup, OLED.
// WiFi settings AND device IDs persist in NVS (Preferences).
#include "net.h"
#include "config.h"
#if ORCON_NATIVE_PROBE
#include "integrations.h"
#endif
#include "orcon.h"
#include "orcon_log.h"
#include "ramses_radio.h"
#include "rx_only.h"
#include "oled_power.h"
#include "wifi_watch.h"
#include <atomic>
#include "setup_web.h"
#include "rf_console.h"
#include <esp_system.h>
#include "ota_signed.h"
#include "fw_update_esp.h"
#include "remote_profiles.h"
#if ORCON_OWNER_MODEL
#include "owner_store.h"
#include "reset_gesture.h"
#include "setup_flow.h"
#include <DNSServer.h>
#endif

#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>   // esp_wifi_sta_get_ap_info: is the station associated (the watch's DHCP window)
#if ORCON_SIGNED_OTA
#include <ESPmDNS.h>   // orcon15rf.local for tools/orcon.py (ArduinoOTA starts mDNS on other builds)
#endif
#if !RX_ONLY
#include <ArduinoOTA.h>
#include <Update.h>
#include "web_page.h"   // UPDATE_HTML
#endif
#include <WebServer.h>
#include <WiFiClient.h>
#include <ArduinoJson.h>
#include <U8g2lib.h>
#include <Wire.h>
#include <Preferences.h>
#if ORCON_TX_POC && !ORCON_WEB_CONTROL
#include <esp_system.h>
#include "tx_poc_runtime.h"
#include "tx_poc_page.h"
#endif

namespace net {

static WebServer    server(80);
static Preferences  prefs;
#if ORCON_TX_POC && !ORCON_WEB_CONTROL
static txpoc::Security g_pocSecurity;
static char g_pocBootToken[33] = "";
static uint32_t g_pocBootMs = 0;
static bool g_pocIdentityValid = false, g_pocAuthenticated = false;
#endif

static U8G2_SSD1306_128X64_NONAME_F_HW_I2C
    oled(U8G2_R0, PIN_OLED_RST, PIN_OLED_SCL, PIN_OLED_SDA);
#if defined(BOARD_HELTEC_V2)
static oledpower::Power g_oledPower;
#endif

static bool     g_apMode    = false;
static bool     g_apOnly    = false;      // setup AP without a station: installing, or a PRG recovery boot
static const char* apPassword();          // the setup AP's password (below)
#if ORCON_OWNER_MODEL
static DNSServer g_dns;                   // captive portal: every name points at the setup AP while it runs
static gesture::Gesture g_gesture;        // the PRG recovery menu (reset_gesture.h)
static const char* g_msg[3] = {"", "", ""};   // a short OLED notice after a menu action
static uint32_t g_msgUntil = 0;
#if ORCON_NATIVE_PROBE && ORCON_HAP
static char g_hapPairCode[11]{};
static bool g_hapPairPrompt = false;
#endif
enum class WTest : uint8_t { Idle, Testing, Connected, WrongPassword, NotFound, Failed };
static WTest    g_wt = WTest::Idle;       // the wizard's WiFi test (the AP stays up meanwhile)
static uint32_t g_wtAt = 0;
static std::atomic<uint8_t> g_wtReason{0};   // last station disconnect reason (written by the WiFi event task)
static String   g_wtSsid, g_wtPass;
static char     g_wtIp[16] = "";
static void restartIn(uint32_t ms);
#endif
static bool     g_dirty     = true;
static uint32_t g_lastPub   = 0;
static uint32_t g_rebootAt  = 0;      // when (millis) the scheduled restart is due, if g_rebootArmed
static std::atomic<bool> g_rebootArmed{false};   // also read by the loop watchdog on core 0 (Codex r6)
static void scheduleReboot(uint32_t ms) { g_rebootAt = millis() + ms; g_rebootArmed = true; }   // wrap-safe (Codex r4)
static char     g_ip[24]    = "0.0.0.0";   // the current address: the OLED and the Host check (DNS rebinding) use it
static wifiwatch::Watch g_watch;          // the home network in normal operation (wifi_watch.h)
static std::atomic<uint8_t> g_staReason{0};   // the network's last disconnect reason (written by the WiFi event task)
static RTC_NOINIT_ATTR uint32_t g_watchMark;   // WATCH_MARK: the previous boot ended in the watch's restart
static RTC_NOINIT_ATTR uint32_t g_watchReason; // the disconnect reason at that restart (valid with the mark)
static constexpr uint32_t WATCH_MARK = 0x57a7c4e1u;
static bool     g_watchRestarted = false;
static bool     g_linkUp = false;         // the station has an address (set by the network code; the OLED reads it)
// Tell "offline" from "online at another address" afterwards (an old address then fails ARP by design):
static uint32_t g_ipChanges = 0, g_lastOutageS = 0;

static String   g_ssid, g_pass;
static bool     g_maskIds   = true;   // mask device IDs in the UI (privacy, default on)
static bool     g_showFilter = true;  // show the filter row (some units never report it)

static uint32_t g_cmdRejected = 0; // RX-only: refused /api/cmd requests

// ---------------------------------------------------------------------------
// Persistent config (NVS): WiFi, device IDs. Keys of removed features (MQTT "mqtt", Domoticz "r0".."r6")
// stay in NVS untouched, so an older image (A/B rollback) still finds them.
// ---------------------------------------------------------------------------
static void saveIds(uint8_t uc, uint32_t us, uint8_t fc, uint32_t fs);  // fwd
// A trial-only dry run (ota_signed.cpp) writes nothing it shares with the previous image: a first-boot value it has
// to generate (a RAMSES identity, the setup AP's password) lives in RAM for this boot only. In QEMU, on a state
// without a stored identity, the rx-only candidate otherwise stored a new random one, which beta 2 then reads as its
// own (MATTER-MEMORY-INTEGRATION.md, Codex R2-08).
#ifndef ORCON_TRIAL_ONLY
#define ORCON_TRIAL_ONLY 0
#endif

static void loadConfig() {
    prefs.begin("orcon", true);
    g_ssid     = prefs.getString("ssid", WIFI_SSID);
    g_pass     = prefs.getString("pass", WIFI_PASSWORD);
    uint32_t uc = prefs.getUInt("uc", DEV_US_CLASS);
    uint32_t us = prefs.getUInt("us", 0);        // 0 => never stored -> generate a unique one
    uint32_t fc = prefs.getUInt("fc", DEV_FAN_CLASS);
    uint32_t fs = prefs.getUInt("fs", DEV_FAN_SERIAL);
    int16_t fsv[7]; char key[4];
    for (int i = 0; i < 7; i++) { snprintf(key, sizeof(key), "f%d", i); fsv[i] = (int16_t)prefs.getInt(key, -1); }
    int16_t bpv = (int16_t)prefs.getInt("bp", -1);
    bool     ar = prefs.getBool("ar", false);
    bool     pl = prefs.getBool("pl", false);
    g_maskIds    = prefs.getBool("mask", true);
    g_showFilter = prefs.getBool("fltr", true);
#if defined(BOARD_HELTEC_V2)
    g_oledPower.setMode(oledpower::storedMode(prefs.getString("oled_mode", "auto").c_str()), millis());
#endif
    prefs.end();
#if ORCON_TX_POC && !ORCON_WEB_CONTROL
    // Only existing, fully valid NVS identities are authorized; never generate/write IDs.
    prefs.begin("orcon", true);
    uint32_t storedUc = prefs.getUInt("uc", 0), storedFc = prefs.getUInt("fc", 0);
    uint32_t storedUs = prefs.getUInt("us", 0), storedFs = prefs.getUInt("fs", 0);
    prefs.end();
    g_pocIdentityValid = storedUc > 0 && storedUc < 63 && storedFc > 0 && storedFc < 63 &&
        storedUs > 0 && storedUs <= 0x3FFFF && storedFs > 0 && storedFs <= 0x3FFFF;
#endif
#if ORCON_WEB_CONTROL
    // Validate before narrowing NVS classes to uint8_t. RF images only use an
    // existing identity; never silently introduce a new transmitter on first boot.
    if (uc == 0 || uc >= 63 || us > 0x3FFFF) { uc = 0; us = 0; }
    if (fc == 0 || fc >= 63 || fs > 0x3FFFF) { fc = 0; fs = 0; }
#endif
    bool freshId = (us == 0 && uc != 0);
#if !ORCON_TX_POC || (ORCON_WEB_CONTROL && !ORCON_TX_RF_ENABLE)
    if (freshId) {                               // first boot: a random serial (a factory reset gets a new one)
        us = esp_random() & 0x3FFFFUL;          // 18-bit RAMSES serial space
        if (us == 0) us = 1;
#if !ORCON_TRIAL_ONLY
        saveIds(uc, us, fc, fs);                 // lock the generated identity into NVS
#endif
    }
#endif
    (void)freshId;
    orcon::setIds(uc, us, fc, fs);               // apply stored / generated identities
    for (int i = 0; i < 7; i++) orcon::setFanSaved(i, fsv[i]);
    orcon::setBypassSaved(bpv);
    orcon::setAutoRestore(ar);
    orcon::setPassiveLearn(pl);
}
static void saveKeeper() {
    prefs.begin("orcon", false);
    char key[4];
    for (int i = 0; i < 7; i++) { snprintf(key, sizeof(key), "f%d", i); prefs.putInt(key, orcon::fanSaved(i)); }
    prefs.putInt("bp", orcon::bypassSaved());
    prefs.putBool("ar", orcon::autoRestore());
    prefs.end();
}
static void saveWifi(const char* ssid, const char* pass) {
    // Only overwrite a field that was actually provided: an empty password keeps the stored one.
    prefs.begin("orcon", false);
    if (ssid && strlen(ssid)) prefs.putString("ssid", ssid);
    if (pass && strlen(pass)) prefs.putString("pass", pass);
    prefs.end();
}
static void saveIds(uint8_t uc, uint32_t us, uint8_t fc, uint32_t fs) {
    prefs.begin("orcon", false);
    prefs.putUInt("uc", uc); prefs.putUInt("us", us);
    prefs.putUInt("fc", fc); prefs.putUInt("fs", fs);
    prefs.end();
}

static void idStr(const ramses::DeviceId& d, char* out, size_t cap) {
    snprintf(out, cap, "%02u:%06lu", d.cls, (unsigned long)d.serial);
}

// ---------------------------------------------------------------------------
// State -> JSON
// ---------------------------------------------------------------------------
// Returns the JSON length, or 0 if it does not fit (never emit truncated JSON).
static size_t buildStateJson(char* out, size_t cap) {
    const orcon::State& s = orcon::state();
    JsonDocument d;
    d["mode"]      = orcon::modeName(s.mode);           // reported by the selected unit only
    d["mode_age"]  = s.modeMs ? (int32_t)((millis() - s.modeMs) / 1000) : -1;
    d["supply"]    = s.supplyPct;
    d["exhaust"]   = s.exhaustPct;
    d["t_indoor"]  = s.tempIndoor;
    d["t_outdoor"] = s.tempOutdoor;
    d["t_supply"]  = s.tempSupply;
    d["t_exhaust"] = s.tempExhaust;
    d["humidity"]  = s.humidity;
    d["co2"]       = s.co2;
    d["demand"]    = s.demand;
    d["bypass"]    = s.bypassOpen;
    d["filter"]    = s.filterRemaining;
    d["fault"]     = s.fault;
    d["fan_known"] = s.fanKnown;
    const char* ps = "idle";
    switch (orcon::pairState()) {
        case orcon::PairState::Searching: ps = "searching"; break;
        case orcon::PairState::Paired:    ps = "paired";    break;
        case orcon::PairState::Timeout:   ps = "timeout";   break;
        default: break;
    }
    d["pair"]      = ps;
    d["pair_left"] = (uint32_t)(orcon::pairWindowLeftMs() / 1000);
    d["plearn"]    = orcon::passiveLearn();
    d["mask_ids"]  = g_maskIds;
    d["show_filter"] = g_showFilter;
#if defined(BOARD_HELTEC_V2)
    d["oled_available"] = true;
    d["oled_mode"] = oledpower::modeName(g_oledPower.mode());
    d["oled_on"] = g_oledPower.awake();
#endif
    char uid[16], fid[16];
    idStr(orcon::ids().us,  uid, sizeof(uid));
    idStr(orcon::ids().fan, fid, sizeof(fid));
    d["us_id"]     = uid;
    d["fan_id"]    = fid;
    d["rssi"]      = (int)radio::lastRssi();
    d["radio"]     = radio::name();
    d["online"]    = s.lastFanMs != 0 && (millis() - s.lastFanMs) < 600000UL;   // the selected unit, not any traffic
    // Last remote command to the unit: a request, confirmed only by the unit's own 31D9.
    char rid[16]; idStr(s.remoteId, rid, sizeof(rid));
    d["remote_cmd"]       = orcon::modeName(s.remoteMode);
    d["remote_id"]        = s.remoteMs ? rid : "";
    d["remote_age"]       = s.remoteMs ? (int32_t)((millis() - s.remoteMs) / 1000) : -1;
    d["remote_confirmed"] = s.remoteConfirmedMs != 0;
    d["cmd_mode"]  = orcon::modeName(s.cmdMode);
    d["selftest"]  = s.selftest;
    d["fan_age"]   = s.lastFanMs ? (int)((millis() - s.lastFanMs) / 1000) : -1;
    d["tx_ack"]    = s.txAckMs && (millis() - s.txAckMs) < 15000;
    d["autorestore"] = orcon::autoRestore();
    d["rx_n"]      = s.rxCount;
    d["tx_n"]      = s.txCount;
    d["uptime_ms"] = millis();  // device monotonic time (uptime)
    d["rx_only"]   = (bool)RX_ONLY;   // receive-only firmware: commands are refused
    d["mqtt_on"]   = false;   // no MQTT in this firmware; kept for /api/state readers (tools/rxmon_soak.py)
    d["mqtt_connected"] = false;
    d["fw"]        = FW_VERSION;
    d["tx_refused"] = s.txRefused;
    d["cmd_rejected"] = g_cmdRejected;
    const radio::RxDiagnostics rf = radio::rxDiagnostics();
    d["rf_uart_bytes"] = rf.uartBytes;
    d["rf_sync_hits"] = rf.syncHits;
    d["rf_core_sync_hits"] = rf.coreSyncHits;
    d["rf_frames"] = rf.frames;
    d["rf_uart_overflows"] = rf.uartOverflows;
    d["rf_opmode"] = rf.opMode;
    d["rf_lna"] = rf.lna;
    d["rf_rssi_now"] = rf.rssiNow;
    d["rf_buffer_resets"] = rf.bufferResets;
    d["rf_buffered_bytes"] = rf.bufferedBytes;
    d["rf_pending_bytes"] = rf.pendingBytes;
    d["rf_last_uart_age_ms"] = rf.lastUartMs ? (int32_t)(millis() - rf.lastUartMs) : -1;
    d["rf_last_sync_age_ms"] = rf.lastSyncMs ? (int32_t)(millis() - rf.lastSyncMs) : -1;
#if defined(RADIO_SX1276)
    static const char* const RX_STATE[] = { "receiving", "recovering", "failed" };
    d["rf_state"]         = RX_STATE[rf.rxState < 3 ? rf.rxState : 2];
    d["rf_err"]           = rf.rxErr;
    d["rf_recoveries"]    = rf.rxRecoveries;
    d["rf_lost"]          = rf.rxLost;
    d["rf_queue_depth"]   = rf.queueDepth;
    d["rf_queue_max"]     = rf.queueHighWater;
    d["rf_queue_drops"]   = rf.queueDrops;
    d["rf_uart_pend_max"] = rf.uartPendMax;
    d["rf_task_max_us"]   = rf.taskMaxUs;
    d["rf_stack_free"]    = rf.stackFree;
    d["heap_min"]         = ESP.getMinFreeHeap();
#endif
    d["raw31da"]   = s.raw31DA;
    d["raw31da_age"] = s.raw31DAms ? (int)((millis() - s.raw31DAms) / 1000) : -1;
    d["last_rx"]   = s.lastRx;
    d["last_tx"]   = s.lastTx;
    JsonArray sv = d["saved"].to<JsonArray>();
    for (int i = 0; i < 7; i++) sv.add(orcon::fanSaved(i));
    d["byp_saved"] = orcon::bypassSaved();
    size_t need = measureJson(d);
    if (need >= cap) { Serial.printf("[net] state JSON %u B > %u B buffer: skipped\n", (unsigned)need, (unsigned)cap); return 0; }
    return serializeJson(d, out, cap);
}

// ---------------------------------------------------------------------------
// Command handling (legacy /api/cmd)
// ---------------------------------------------------------------------------
// Returns the refused key (RX-only) or nullptr. A refused request is not applied
// at all: no partial settings, no NVS writes, no TX attempt.
static const char* applyCommand(JsonDocument& d) {
#if RX_ONLY
    for (JsonPair kv : d.as<JsonObject>())
        if (!rxOnlyAllowedCmd(kv.key().c_str())) { g_cmdRejected++; return kv.key().c_str(); }
#endif
    if (!d["mode"].isNull()) {
        orcon::Mode m = orcon::modeFromName(d["mode"] | "");
        if (m != orcon::Mode::Unknown) orcon::setMode(m);
    }
    if (!d["timer"].isNull())  orcon::setTimer((uint16_t)(d["timer"] | 0));
    if (!d["pair"].isNull())   orcon::startPairing();      // open the bind window
    if (!d["plearn"].isNull()) {                            // advanced auto-learn toggle
        bool on = (int)(d["plearn"] | 0) != 0;
        orcon::setPassiveLearn(on);
        prefs.begin("orcon", false); prefs.putBool("pl", on); prefs.end();
    }
    if (!d["maskids"].isNull()) {                           // privacy: mask device IDs in the UI
        g_maskIds = (int)(d["maskids"] | 0) != 0;
        prefs.begin("orcon", false); prefs.putBool("mask", g_maskIds); prefs.end();
    }
    if (!d["showfilter"].isNull()) {                        // show/hide the filter row
        g_showFilter = (int)(d["showfilter"] | 0) != 0;
        prefs.begin("orcon", false); prefs.putBool("fltr", g_showFilter); prefs.end();
    }
    if (!d["selftest"].isNull()) orcon::setSelftest((int)(d["selftest"] | 0) != 0);
    if (!d["connect"].isNull())  orcon::sendConnect();
    if (!d["status"].isNull())   orcon::requestStatus();
    if (!d["bypass"].isNull()) {
        const char* b = d["bypass"] | "";
        uint8_t v = 0xFF;
        if (!strcmp(b, "open")) v = 0xC8; else if (!strcmp(b, "close")) v = 0x00;
        orcon::setBypass(v);
        orcon::setBypassSaved(v); saveKeeper();          // keep across power loss
    }
    if (!d["ac_mode"].isNull()) {
        const char* a = d["ac_mode"] | "";
        uint8_t w = 0;
        if (!strcmp(a, "exhaust")) w = 1; else if (!strcmp(a, "supply")) w = 2;
        orcon::setAcMode(w); saveKeeper();
    }
    if (!d["ac_sup"].isNull() || !d["ac_exh"].isNull()) {
        uint8_t sup = (uint8_t)(d["ac_sup"] | 50);
        uint8_t exh = (uint8_t)(d["ac_exh"] | 50);
        bool    byp = (int)(d["ac_byp"] | 1) != 0;
        orcon::setAcCustom(sup, exh, byp); saveKeeper();
    }
    if (!d["autorestore"].isNull()) { orcon::setAutoRestore((int)(d["autorestore"] | 0) != 0); saveKeeper(); }
    if (!d["reapply"].isNull())      orcon::reapplySaved();
    if (!d["forget"].isNull())     { for (int i = 0; i < 7; i++) orcon::setFanSaved(i, -1); orcon::setBypassSaved(-1); saveKeeper(); }
    if (!d["raw_code"].isNull()) {
        const char* tn = d["raw_type"] | "I";
        uint8_t ty = 0;
        if (!strcmp(tn, "RQ")) ty = 1; else if (!strcmp(tn, "RP")) ty = 2;
        else if (!strcmp(tn, "W")) ty = 3;
        uint16_t code = (uint16_t)strtol(d["raw_code"] | "0000", nullptr, 16);
        uint8_t pl[64]; uint8_t n = 0;
        const char* h = d["raw_pl"] | "";
        while (h[0] && h[1] && n < 64) {
            char b[3] = { h[0], h[1], 0 };
            pl[n++] = (uint8_t)strtol(b, nullptr, 16);
            h += 2; while (*h == ' ') h++;
        }
        orcon::sendRaw(ty, code, pl, n);
    }
    g_dirty = true;
    return nullptr;
}

// ---------------------------------------------------------------------------
// HTTP handlers
// ---------------------------------------------------------------------------
#if !RX_ONLY
static void handleUpdatePage() { server.send_P(200, "text/html", UPDATE_HTML); }
static void handleUpdateUpload() {
    HTTPUpload& up = server.upload();
    if (up.status == UPLOAD_FILE_START) {
        Update.begin(UPDATE_SIZE_UNKNOWN);
    } else if (up.status == UPLOAD_FILE_WRITE) {
        Update.write(up.buf, up.currentSize);
    } else if (up.status == UPLOAD_FILE_END) {
        Update.end(true);
    }
}
static void handleUpdateDone() {
    bool ok = !Update.hasError();
    server.sendHeader("Connection", "close");
    server.send(200, "application/json", ok ? "{\"ok\":1}" : "{\"ok\":0}");
    if (ok) scheduleReboot(1500);           // reboot into the new firmware
}
#endif

static void handleState() {   // in the web server's shared response buffer (setup_web.cpp)
    size_t cap = 0;
    char* const buf = setupweb::responseBuffer(cap);
    if (!buildStateJson(buf, cap)) { server.send(500, "application/json", "{\"err\":\"state too large\"}"); return; }
    server.send(200, "application/json", buf);
}
static void handleNetCfg() {   // current WiFi SSID, to prefill the setup page
    JsonDocument d;
    d["ssid"] = g_ssid;
    char buf[192]; serializeJson(d, buf, sizeof(buf));
    server.send(200, "application/json", buf);
}
static void handleCmd() {
    JsonDocument d;
    if (deserializeJson(d, server.arg("plain"))) {
        server.send(400, "application/json", "{\"err\":\"bad json\"}"); return;
    }
    if (const char* refused = applyCommand(d)) {
        JsonDocument r; r["err"] = "rx-only"; r["key"] = refused;
        char b[128]; serializeJson(r, b, sizeof(b));
        server.send(403, "application/json", b); return;
    }
    server.send(200, "application/json", "{\"ok\":1}");
}

// POST /api/ids {us_class,us_serial,fan_class,fan_serial}
static void handleIds() {
    JsonDocument d;
    if (deserializeJson(d, server.arg("plain"))) {
        server.send(400, "application/json", "{\"err\":\"bad json\"}"); return;
    }
    // Missing fields keep the stored identity (selecting a unit must not reset ours).
    const orcon::Ids& cur = orcon::ids();
    int32_t uc = d["us_class"]   | (int32_t)cur.us.cls;
    int32_t us = d["us_serial"]  | (int32_t)cur.us.serial;
    int32_t fc = d["fan_class"]  | (int32_t)cur.fan.cls;
    int32_t fs = d["fan_serial"] | (int32_t)(orcon::state().fanKnown ? cur.fan.serial : 0);
    if (uc < 0 || uc > 0x3F || fc < 0 || fc > 0x3F || us <= 0 || us > 0x3FFFF || fs < 0 || fs > 0x3FFFF) {
        server.send(400, "application/json", "{\"err\":\"class 0-63, serial 1-262143 (fan 0 = none)\"}"); return;
    }
    saveIds(uc, us, fc, fs);
    orcon::setIds(uc, us, fc, fs);
    g_dirty = true;
    server.send(200, "application/json", "{\"ok\":1}");
}

// GET /api/scan
static void handleScan() {
    int n = WiFi.scanNetworks();
    JsonDocument d;
    JsonArray a = d.to<JsonArray>();
    for (int i = 0; i < n && i < 30; i++) {
        JsonObject o = a.add<JsonObject>();
        o["ssid"] = WiFi.SSID(i);
        o["rssi"] = WiFi.RSSI(i);
        o["lock"] = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
    }
    String out; serializeJson(d, out);
    server.send(200, "application/json", out);
    WiFi.scanDelete();
}

// POST /api/wifi {ssid,pass} -> save + reboot
static void handleWifiSave() {
    if (updsvc::busy()) { server.send(409, "application/json", "{\"error\":\"update-busy\"}"); return; }   // its reboot would cut an install (all builds)
    JsonDocument d;
    if (deserializeJson(d, server.arg("plain"))) {
        server.send(400, "application/json", "{\"err\":\"bad json\"}"); return;
    }
    String ssid = d["ssid"] | "";
    String pass = d["pass"] | "";
    if (ssid.length() == 0 && pass.length() == 0) {
        server.send(400, "application/json", "{\"err\":\"nothing to save\"}"); return;
    }
    saveWifi(ssid.c_str(), pass.c_str());
    server.send(200, "application/json", "{\"ok\":1}");
    scheduleReboot(1200);
}

// ---------------------------------------------------------------------------
// OLED
// ---------------------------------------------------------------------------
static void oledTick() {
#if defined(BOARD_HELTEC_V2)
    if (g_apMode) g_oledPower.wake(millis());   // the setup AP's password must stay readable
#if ORCON_OWNER_MODEL
    if (g_gesture.visible(millis()) || g_msgUntil) g_oledPower.wake(millis());   // the recovery menu and its notices
#endif
    if (g_oledPower.sync(oled, millis())) g_dirty = true;
#endif
}

static void oledInit() {
    pinMode(PIN_VEXT, OUTPUT); digitalWrite(PIN_VEXT, LOW);
    pinMode(PIN_OLED_RST, OUTPUT);
    digitalWrite(PIN_OLED_RST, LOW); delay(20); digitalWrite(PIN_OLED_RST, HIGH);
    oled.begin();
    oled.setFont(u8g2_font_6x12_tf);
#if defined(BOARD_HELTEC_V2)
    pinMode(PIN_PRG_BTN, INPUT_PULLUP);   // read-only: never disturbs the GPIO0 boot/flashing function
    g_oledPower.setMode(g_oledPower.mode(), millis());
    oledTick();
#endif
}
#if ORCON_OWNER_MODEL
// The PRG recovery menu (reset_gesture.h) and the notices after it: 4 lines of 21 characters.
static void oledGesture() {
    using gesture::Phase;
    static const char* const OPT[] = {"Annuleren", "Herstelmodus", "WiFi wissen", "Fabrieksreset"};
    char l[4][24] = {"", "", "", ""};
    const uint32_t now = millis();
    if (g_msgUntil) {
        snprintf(l[0], 24, "%s", g_msg[0]); snprintf(l[1], 24, "%s", g_msg[1]); snprintf(l[2], 24, "%s", g_msg[2]);
    } else switch (g_gesture.phase()) {
        case Phase::Arming:
            snprintf(l[0], 24, "HERSTELMENU"); snprintf(l[1], 24, "PRG vasthouden...");
            snprintf(l[2], 24, "nog %lu s", (unsigned long)((g_gesture.leftMs(now) + 999) / 1000)); snprintf(l[3], 24, "loslaten = stoppen");
            break;
        case Phase::Release:
            snprintf(l[0], 24, "HERSTELMENU"); snprintf(l[1], 24, "Laat PRG nu los");
            break;
        case Phase::Menu:
            snprintf(l[0], 24, "HERSTELMENU %u/4", unsigned(g_gesture.option()) + 1);
            snprintf(l[1], 24, "> %s", OPT[unsigned(g_gesture.option()) % 4]);
            snprintf(l[2], 24, "kort: volgende"); snprintf(l[3], 24, "2 s vast: kiezen");
            break;
        case Phase::Confirm:
            if (g_gesture.confirming()) {
                snprintf(l[0], 24, "FABRIEKSRESET"); snprintf(l[1], 24, "wissen over %lu s", (unsigned long)((g_gesture.leftMs(now) + 999) / 1000));
                snprintf(l[2], 24, "loslaten = stoppen");
            } else {
                snprintf(l[0], 24, "FABRIEKSRESET?"); snprintf(l[1], 24, "Wist ALLES, ook");
                snprintf(l[2], 24, "koppeling + eigenaar"); snprintf(l[3], 24, "PRG 5 s vast = ja");
            }
            break;
        default: break;
    }
    oled.clearBuffer();
    for (int i = 0; i < 4; ++i) oled.drawStr(0, 11 + 15 * i, l[i]);
    oled.sendBuffer();
}
#endif
static void oledDraw() {
#if ORCON_NATIVE_PROBE && ORCON_HAP
    if (g_hapPairCode[0] || g_hapPairPrompt) g_oledPower.wake(millis());
#endif
    oledTick();
#if defined(BOARD_HELTEC_V2)
    if (!g_oledPower.awake()) return;  // no buffer transfers while the OLED is asleep
#endif
    const orcon::State& s = orcon::state();
    char l1[24], l2[24], l3[24], l4[24];
    snprintf(l1, sizeof(l1), "Orcon 15RF  %s", radio::name());
    if (s.selftest)
        snprintf(l2, sizeof(l2), "TST cmd:%s fan:%s",
                 orcon::modeName(s.cmdMode), orcon::modeName(s.mode));
    else
        snprintf(l2, sizeof(l2), "Mode: %s", orcon::modeName(s.mode));
    int fage = s.lastFanMs ? (int)((millis() - s.lastFanMs) / 1000) : -1;
    snprintf(l3, sizeof(l3), "fan %ds  CO2 %u", fage, s.co2);
    // Never a stale address. A flag, not a WiFi call: display code controls nothing else (CI guard).
    if (!g_apMode && !g_linkUp) snprintf(l4, sizeof(l4), "WiFi: verbinden...");
    else snprintf(l4, sizeof(l4), g_apMode ? "AP %s" : "%s", g_ip);
#if ORCON_TX_POC && !ORCON_WEB_CONTROL
    if (!g_pocAuthenticated && g_pocBootToken[0] && uint32_t(millis() - g_pocBootMs) < 60000) {
        // Physical bootstrap only: never put this credential in HTTP, serial or NVS.
        char first[17]; memcpy(first,g_pocBootToken,16); first[16]=0;
        oled.clearBuffer(); oled.drawStr(0,11,"DRY-RUN ONLY / NO RF");
        oled.drawStr(0,26,"Local boot key:"); oled.drawStr(0,41,first);
        oled.drawStr(0,56,g_pocBootToken+16); oled.sendBuffer(); return;
    }
#endif
#if ORCON_OWNER_MODEL
    if (g_msgUntil || g_gesture.visible(millis())) { oledGesture(); return; }
#if ORCON_NATIVE_PROBE && ORCON_HAP
    if (g_hapPairCode[0] || g_hapPairPrompt) {
        oled.clearBuffer();
        oled.drawStr(0, 11, "HomeKit koppelen");
        oled.drawStr(0, 26, g_hapPairPrompt ? "Druk kort op PRG" : g_hapPairCode);
        oled.sendBuffer();
        return;
    }
#endif
#endif
    if (g_apMode) {   // the setup AP: exactly what someone standing at the board needs to connect
        char a[24], b[24], t[24] = "WiFi-instelmodus";
        snprintf(a, sizeof(a), "Ww: %s", apPassword());
        snprintf(b, sizeof(b), "http://%s", g_ip);
#if ORCON_OWNER_MODEL
        if (provision::installing(ownerstore::state())) snprintf(t, sizeof(t), "Installatie");
        else if (ownerstore::state() == provision::State::Locked) snprintf(t, sizeof(t), "Reset nodig (PRG)");
        else if (ownerstore::recoveryActive()) snprintf(t, sizeof(t), "Herstelmodus  %lum", (unsigned long)(ownerstore::physicalLeftMs() / 60000 + 1));
#endif
        oled.clearBuffer();
        oled.drawStr(0, 11, t); oled.drawStr(0, 26, WIFI_AP_NAME);
        oled.drawStr(0, 41, a); oled.drawStr(0, 56, b);
        oled.sendBuffer();
        return;
    }
    oled.clearBuffer();
    oled.drawStr(0, 11, l1); oled.drawStr(0, 26, l2);
    oled.drawStr(0, 41, l3); oled.drawStr(0, 56, l4);
    if (s.fault) oled.drawStr(104, 11, "!");
    oled.sendBuffer();
}

#if ORCON_OWNER_MODEL
#if ORCON_NATIVE_PROBE && ORCON_HAP
void showHapPairCode(const char* code) {
    g_hapPairPrompt = false;
    memset(g_hapPairCode, 0, sizeof(g_hapPairCode));
    if (code) strlcpy(g_hapPairCode, code, sizeof(g_hapPairCode));
    oledDraw();
}
void showHapPairPrompt(bool show) {
    g_hapPairPrompt = show;
    oledDraw();
}
#endif
static void notice(const char* a, const char* b, const char* c, uint32_t ms) {
    g_msg[0] = a; g_msg[1] = b; g_msg[2] = c; g_msgUntil = millis() + ms; if (!g_msgUntil) g_msgUntil = 1;
    oledDraw();
}
// Stored home network, ours and the WiFi driver's copy (written by boots before persistent(false)).
static void eraseWifi() {
    prefs.begin("orcon", false); prefs.remove("ssid"); prefs.remove("pass"); prefs.end();
    Preferences d; if (d.begin("nvs.net80211", false)) { d.clear(); d.end(); }
}
// PRG (GPIO0): read-only with a pull-up, so reset+hold still enters the ROM flasher. A short press
// wakes the OLED as before; the boot-time hold opens the recovery menu (reset_gesture.h).
static void prgPoll(uint32_t now) {
    using gesture::Action;
    if (g_msgUntil && int32_t(now - g_msgUntil) >= 0) { g_msgUntil = 0; g_dirty = true; }
    const Action a = g_gesture.poll(digitalRead(PIN_PRG_BTN), now);
    static uint32_t drawn = 0;
    switch (a) {
        case Action::None:
            if (g_gesture.visible(now) && now - drawn >= 200) { drawn = now; oledDraw(); }   // countdown
            return;
        case Action::Wake:
#if ORCON_NATIVE_PROBE && ORCON_HAP
            if (integration_probe::confirmHapPairing()) return;
#endif
            g_oledPower.wake(now); oledDraw(); return;
        case Action::Cancelled: notice("Herstelmenu", "geannuleerd", "", 2000); return;
        default: break;
    }
    // Every menu action restarts the board. During an OTA trial boot that would roll the update
    // back first, so all three wait until the new image has confirmed itself (at most 5 minutes).
    if (ownerstore::unsettledBoot()) { notice("Even wachten:", "update nog niet", "bevestigd (5 min)", 6000); return; }
    if (updsvc::busy()) { notice("Even wachten:", "update bezig,", "daarna herstart", 6000); return; }   // never cut an install (Codex r5)
    switch (a) {
        case Action::Recovery:
            setupweb::note(rfcon::WARN, "PRG-menu: herstelmodus (setup-accesspoint, 15 minuten)");
            ownerstore::armMode(ownerstore::Mode::Recovery); notice("Herstelmodus", "herstart...", "", 5000); restartIn(1500);
            return;
        case Action::WifiReset:
            setupweb::note(rfcon::WARN, "PRG-menu: WiFi gewist; setup-accesspoint start");
            eraseWifi(); ownerstore::armMode(ownerstore::Mode::WifiReset); notice("WiFi gewist", "herstart...", "", 5000); restartIn(1500);
            return;
        case Action::FactoryReset:
#if ORCON_TRIAL_ONLY   // unreachable in a dry run (never settled, see above); the marker writer stays out of it (R4-01)
            return;
#else
            if (!ownerstore::requestFactoryReset()) { notice("Reset mislukt:", "opslaan niet gelukt", "probeer opnieuw", 6000); return; }
            setupweb::note(rfcon::WARN, "PRG-menu: fabrieksreset bevestigd");
            notice("Fabrieksreset", "herstart en wist", "niet uitschakelen", 8000);
            delay(1500); ESP.restart();                // blocking: no web request runs in between (Codex OWNER-13)
            return;
#endif
        default: return;
    }
}
#elif defined(BOARD_HELTEC_V2)
// Physical PRG button (GPIO0): a short press restarts the OLED viewing window
// (wake + fresh 30 s in Auto/Off; no visible change while On). The pin is only
// ever read, with a pull-up — GPIO0 keeps its plain boot-strapping role, so
// reset+hold still enters the ROM flasher exactly as on a stock board.
static void prgPoll(uint32_t now) {
    constexpr uint32_t DEBOUNCE_MS = 30;
    static bool     raw     = true;    // last pin level read
    static bool     stable  = true;    // debounced level; true = released
    static uint32_t changed = 0;       // when the raw level last changed
    const bool level = digitalRead(PIN_PRG_BTN);
    if (level != raw) { raw = level; changed = now; }
    else if (level != stable && uint32_t(now - changed) >= DEBOUNCE_MS) {
        stable = level;
        if (!stable) {                 // debounced press: exactly one wake per press
            g_oledPower.wake(now);
            oledDraw();                // lift power-save and redraw the status now
        }
    }
}

#endif
#if defined(BOARD_HELTEC_V2)
// Local display setting, separate from /api/cmd: the RX-only allowlist and all
// TX/OTA guards stay unchanged. Reject unknown keys before any NVS/state change.
// {"mode":...} persists the policy; {"toggle":1} flips the screen right now
// without touching the stored mode (same wake/sleep actions as the PRG button).
static void handleOledSave() {
    JsonDocument d;
    oledpower::Mode mode = oledpower::Mode::Auto;
    bool toggle = false;
    if (deserializeJson(d, server.arg("plain")) || !d.is<JsonObject>() || d.size() != 1) {
        server.send(400, "application/json", "{\"err\":\"expected mode: on, off or auto\"}"); return;
    }
    if (d["mode"].is<const char*>()) {
        if (!oledpower::parseMode(d["mode"].as<const char*>(), mode)) {
            server.send(400, "application/json", "{\"err\":\"expected mode: on, off or auto\"}"); return;
        }
    } else if (!(d["toggle"].is<int>() && d["toggle"].as<int>() == 1)) {
        server.send(400, "application/json", "{\"err\":\"expected mode: on, off or auto\"}"); return;
    } else {
        toggle = true;
    }
    if (toggle) {
        if (g_oledPower.awake()) g_oledPower.sleep();
        else                     g_oledPower.wake(millis());
    } else {
        if (mode != g_oledPower.mode()) {
            if (!prefs.begin("orcon", false)) {
                server.send(500, "application/json", "{\"err\":\"display setting not saved\"}"); return;
            }
            size_t written = prefs.putString("oled_mode", oledpower::modeName(mode));
            prefs.end();
            if (!written) {
                server.send(500, "application/json", "{\"err\":\"display setting not saved\"}"); return;
            }
        }
        g_oledPower.setMode(mode, millis());
    }
    oledDraw();  // apply power-save immediately; redraw current status on wake
    g_dirty = true;
    server.send(200, "application/json", "{\"ok\":1}");
}
#endif

// ---------------------------------------------------------------------------
// WiFi
// ---------------------------------------------------------------------------
// Setup-AP password: random per device (stored once), shown on the OLED while the setup AP runs
// and nowhere else (no serial or HTTP).
static char g_apPass[13] = "";             // 12 of 31 symbols: ~59 bits against an offline WPA2 attack
static const char* apPassword() {
    if (g_apPass[0]) return g_apPass;
    prefs.begin("orcon", true);
    String stored = prefs.getString("appw", "");
    prefs.end();
    if (stored.length() == 12) { memcpy(g_apPass, stored.c_str(), 12); g_apPass[12] = 0; return g_apPass; }
    static const char A[] = "abcdefghjkmnpqrstuvwxyz23456789";   // 31 symbols: no 0/o, 1/l/i
    uint8_t r[12];
    esp_fill_random(r, sizeof(r));
    for (int i = 0; i < 12; ++i) g_apPass[i] = A[r[i] % 31];
    g_apPass[12] = 0;
#if !ORCON_TRIAL_ONLY
    prefs.begin("orcon", false); prefs.putString("appw", g_apPass); prefs.end();   // once per device
#endif
    return g_apPass;
}
static void startAp(bool only) {
    g_apMode = true; g_apOnly = only;
    WiFi.mode(only ? WIFI_AP : WIFI_AP_STA);
    WiFi.softAP(WIFI_AP_NAME, apPassword());
    snprintf(g_ip, sizeof(g_ip), "%s", WiFi.softAPIP().toString().c_str());
#if ORCON_OWNER_MODEL
    g_dns.setErrorReplyCode(DNSReplyCode::NoError);
    g_dns.start(53, "*", WiFi.softAPIP());   // phones then offer the wizard by themselves (captive portal)
#endif
}
static void wifiConnect() {
    WiFi.persistent(false);   // no flash copy in the WiFi driver: credentials live in NVS "orcon" only
    // Mesh and multi-AP homes: every join (here, apRecovery, the watch, the wizard's test) picks the
    // strongest access point of the network, not the first one a channel-by-channel scan happens to find.
    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
    WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
#if ORCON_OWNER_MODEL
    // Installing, or a PRG recovery boot: the setup AP only. Without a station the device has no path
    // to the home network while the wizard handles passwords and the key file.
    if (provision::installing(ownerstore::state()) || ownerstore::bootMode() != ownerstore::Mode::None) { startAp(true); return; }
#endif
    g_apMode = (g_ssid.length() == 0);
    if (!g_apMode) {
        WiFi.mode(WIFI_STA);
        WiFi.begin(g_ssid.c_str(), g_pass.c_str());
        uint32_t t0 = millis(), drawn = 0;
        while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) {
            delay(25);
#if defined(BOARD_HELTEC_V2)
            prgPoll(millis());                   // the PRG boot window also runs while WiFi connects
#endif
            if (millis() - drawn >= 250) { drawn = millis(); oledDraw(); }
        }
    }
    if (WiFi.status() == WL_CONNECTED) {
        g_apMode = false;
        snprintf(g_ip, sizeof(g_ip), "%s", WiFi.localIP().toString().c_str());
        g_linkUp = true;
    } else {
        startAp(false);
    }
}

// The stored network was not there at boot (e.g. the router starts slower after a power cut):
// keep trying it in the background and leave the setup AP as soon as it connects. Never while
// someone is connected to the setup AP, so a user configuring WiFi is not disturbed.
static void apRecovery(uint32_t now) {
    static uint32_t last = 0;
    if (!g_apMode || g_apOnly || g_ssid.length() == 0) return;
#if ORCON_OWNER_MODEL
    if (g_wt == WTest::Testing) return;          // the wizard's WiFi test owns the station now
#endif
    if (WiFi.status() == WL_CONNECTED) {
        g_apMode = false;
#if ORCON_OWNER_MODEL
        g_dns.stop();
#endif
        WiFi.softAPdisconnect(true);
        WiFi.mode(WIFI_STA);
        snprintf(g_ip, sizeof(g_ip), "%s", WiFi.localIP().toString().c_str());
        g_linkUp = true;
#if ORCON_SIGNED_OTA
        MDNS.begin("orcon15rf");
#endif
#if !ORCON_TX_POC || ORCON_WEB_CONTROL
        setupweb::note(rfcon::INFO, "WiFi: thuisnetwerk weer bereikbaar, accesspoint uitgeschakeld");
#endif
        g_dirty = true;
        return;
    }
    if (uint32_t(now - last) < 60000 || WiFi.softAPgetStationNum() > 0) return;
    last = now;
    WiFi.begin(g_ssid.c_str(), g_pass.c_str());
}

static void staEvent(arduino_event_id_t, arduino_event_info_t info) {
    const uint8_t r = info.wifi_sta_disconnected.reason;
    if (r != WIFI_REASON_ASSOC_LEAVE) g_staReason.store(r, std::memory_order_relaxed);   // 8: our own disconnect()
}
static void wifiNote(uint8_t kind, const char* m) {
#if !ORCON_TX_POC || ORCON_WEB_CONTROL
    setupweb::note(kind, m);
#else
    (void)kind; Serial.println(m);
#endif
}
// What holds back the watch's last-resort restart right now (nullptr: nothing). It never cuts into: an
// unconfirmed update (OWNER-10), the PRG menu, an RF transaction, a read/pair session (web), or a legacy
// pairing (/api/cmd). A learned identity is saved earlier in loop() than staWatch(). An OTA upload runs
// inside server.handleClient(), in this same loop task, so the watch never runs during one; a retry only
// happens without a connection and only touches WiFi. No timeout overrides these: /api/diag shows the reason
// (Codex WIFI-10), and a flag that never clears leaves the device retrying, never restarting.
static const char* restartBlock() {
#if ORCON_OWNER_MODEL
    if (ownerstore::unsettledBoot()) return "update";
    if (g_gesture.phase() != gesture::Phase::Idle) return "menu";
#endif
    if (orcon::pairState() == orcon::PairState::Searching) return "pairing";
#if ORCON_TX_POC && !ORCON_WEB_CONTROL
    if (txpoc::controller().status().busy) return "rf";
#else
    if (setupweb::busy()) return "rf-or-session";
#endif
    return nullptr;
}
// The home network in normal operation (wifi_watch.h): retry a lost connection whatever the reason, keep
// the address current (after an outage a DHCP server may hand out another one; without this the Host check
// refuses the new address and the OLED shows the old one), and restart as a last resort. In setup-AP mode
// the AP code and apRecovery() own the radio (the wizard's WiFi test only runs there).
static void staWatch(uint32_t now) {
    static uint32_t last = 0, noted = 0;
    if (g_apMode || uint32_t(now - last) < 1000) return;
    last = now;
    const bool up = WiFi.status() == WL_CONNECTED;
    if (g_linkUp != up) { g_linkUp = up; g_dirty = true; }   // the OLED line
    char m[80];
    if (up) {
        const IPAddress a = WiFi.localIP();
        char ip[16]; snprintf(ip, sizeof(ip), "%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
        if (strcmp(ip, g_ip)) { snprintf(g_ip, sizeof(g_ip), "%s", ip); ++g_ipChanges; g_dirty = true; }
        if (g_watch.down()) {   // before tick(), which ends the outage
            g_lastOutageS = g_watch.downMs(now) / 1000;
            snprintf(m, sizeof(m), "WiFi: weer verbonden na %lu s (adres %s)", (unsigned long)g_lastOutageS, g_ip);
            wifiNote(rfcon::INFO, m);
        }
    }
    wifi_ap_record_t ap;
    const bool joined = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;   // associated; DHCP may still run (IDF, any core)
    const bool wasDown = g_watch.down();
    const wifiwatch::Act act = g_watch.tick(up, joined, now, !restartBlock());
    if (wasDown != g_watch.down()) g_dirty = true;   // the OLED line
    if (act == wifiwatch::Act::Retry) {
        if (noted != g_watch.outages()) {        // once per outage: no flood in the console
            noted = g_watch.outages();
            snprintf(m, sizeof(m), "WiFi: verbinding weg (reden %u), opnieuw verbinden", (unsigned)g_staReason.load(std::memory_order_relaxed));
            wifiNote(rfcon::ERR, m);
        }
        if (WiFi.status() != WL_CONNECTED) {     // not if the link came back since the sample above
            WiFi.disconnect();                   // ends a half-finished attempt of the core's own retry
            WiFi.begin(g_ssid.c_str(), g_pass.c_str());
        }
    } else if (act == wifiwatch::Act::Restart) {
        Serial.println("[wifi] 15 minutes without the home network: restart");
        g_watchReason = g_staReason.load(std::memory_order_relaxed);   // kept over the restart for /api/diag
        g_watchMark = WATCH_MARK;
        delay(100);
        ESP.restart();
    }
}

#if ORCON_OWNER_MODEL
static void restartIn(uint32_t ms) { scheduleReboot(ms); }
static void wifiEvent(arduino_event_id_t e, arduino_event_info_t info) {
    if (e == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) g_wtReason.store(info.wifi_sta_disconnected.reason, std::memory_order_relaxed);
}
static void wifiTestEnd(WTest r) {
    g_wt = r;
    WiFi.disconnect(false, true);                // stop the station and its retries; the AP stays up
    if (g_apOnly) WiFi.mode(WIFI_AP);            // installing/recovery: no path to the home network again
    g_wtPass = "";
}
// Saved only once it worked, so a wrong choice never strands the device; the AP stays up throughout.
static void wifiTestTick(uint32_t now) {
    if (g_wt != WTest::Testing) return;
    if (WiFi.status() == WL_CONNECTED) {
        snprintf(g_wtIp, sizeof(g_wtIp), "%s", WiFi.localIP().toString().c_str());
        saveWifi(g_wtSsid.c_str(), g_wtPass.c_str());
        g_ssid = g_wtSsid; g_pass = g_wtPass;
        setupweb::note(rfcon::INFO, "WiFi-test geslaagd: netwerk opgeslagen");
        wifiTestEnd(WTest::Connected);
        // Outside the installation (AP fallback, "WiFi wissen", recovery mode): join it now. While
        // installing, the wizard continues on the AP and the device joins after the last step.
        if (!provision::installing(ownerstore::state())) restartIn(3000);
        return;
    }
    const uint8_t r = g_wtReason.load(std::memory_order_relaxed);
    if (r == WIFI_REASON_AUTH_FAIL || r == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || r == WIFI_REASON_HANDSHAKE_TIMEOUT ||
        r == WIFI_REASON_802_1X_AUTH_FAILED) { wifiTestEnd(WTest::WrongPassword); return; }
    if (r == WIFI_REASON_NO_AP_FOUND && now - g_wtAt > 8000) { wifiTestEnd(WTest::NotFound); return; }
    if (now - g_wtAt > 20000) wifiTestEnd(r == WIFI_REASON_NO_AP_FOUND ? WTest::NotFound : WTest::Failed);
}
bool wifiTestStart(const char* ssid, const char* pass) {
    if (g_wt == WTest::Testing || !g_apMode) return false;
    g_wtSsid = ssid; g_wtPass = pass; g_wtIp[0] = 0; g_wtReason.store(0, std::memory_order_relaxed); g_wtAt = millis(); g_wt = WTest::Testing;
    WiFi.mode(WIFI_AP_STA);
    WiFi.begin(g_wtSsid.c_str(), g_wtPass.c_str());   // a hidden network is found by name (directed probe)
    return true;
}
const char* wifiTestState() {
    switch (g_wt) {
        case WTest::Testing: return "testing";
        case WTest::Connected: return "connected";
        case WTest::WrongPassword: return "wrong-password";
        case WTest::NotFound: return "not-found";
        case WTest::Failed: return "failed";
        default: return "idle";
    }
}
const char* wifiTestIp() { return g_wtIp; }
const char* storedSsid() { return g_ssid.c_str(); }
bool staUp() { return g_wt == WTest::Testing || ((WiFi.getMode() & WIFI_STA) && WiFi.status() == WL_CONNECTED); }
bool apOnly() { return g_apOnly; }
// Checked on the socket, not from headers: the local address is the AP address and the client is in
// the AP subnet. A home-network host that routes to 192.168.4.1 through our station address fails the
// client check; a spoofed AP-subnet source gets its replies on the AP side and cannot complete TCP.
bool fromSetupAp() {
    if (!g_apMode) return false;
    WiFiClient c = server.client();
    return setupflow::apClient((uint32_t)c.localIP(), (uint32_t)c.remoteIP(), (uint32_t)WiFi.softAPIP(), (uint32_t)WiFi.softAPSubnetMask());
}
// Siri: the request came in over the station from a host in the home network's own subnet (socket
// addresses). A port-forwarded or routed request keeps its foreign source address and is refused; a
// router that also rewrites the source to its own LAN address is not caught (defence in depth only).
bool fromHomeNet() {
    if (g_apMode || WiFi.status() != WL_CONNECTED) return false;
    WiFiClient c = server.client();
    return (uint32_t)c.localIP() == (uint32_t)WiFi.localIP() &&
           setupflow::lanClient((uint32_t)c.localIP(), (uint32_t)c.remoteIP(), (uint32_t)WiFi.subnetMask());
}
// The control image creates its radio identity at the first pairing (never at boot): random.
bool ensureOwnIdentity() {
    const orcon::Ids& id = orcon::ids();
    if (id.us.cls > 0 && id.us.cls < 63 && id.us.serial > 0 && id.us.serial <= 0x3FFFFUL) return true;
    uint32_t us = esp_random() & 0x3FFFFUL;
    if (!us) us = 1;
    saveIds(DEV_US_CLASS, us, id.fan.cls, id.fan.serial);
    orcon::setIds(DEV_US_CLASS, us, id.fan.cls, id.fan.serial);
    setupweb::note(rfcon::INFO, "eigen zender-ID aangemaakt (willekeurig)");
    return true;
}
#endif
// Captive portal: on the setup AP, a request for any other name (a phone's connectivity check)
// goes to the wizard. Our own address and orcon15rf.local are served normally.
static bool captiveRedirect() {
#if ORCON_OWNER_MODEL
    if (!g_apMode || setupflow::hostAllowed(server.hostHeader().c_str(), g_ip)) return false;
    server.sendHeader("Location", String("http://") + g_ip + "/");
    server.sendHeader("Cache-Control", "no-store");
    server.send(302, "text/plain", "");
    return true;
#else
    return false;
#endif
}

// ---------------------------------------------------------------------------
#if ORCON_TX_POC && !ORCON_WEB_CONTROL
static void pocToken(char out[33]) {
    uint8_t bytes[16]; esp_fill_random(bytes,sizeof(bytes));
    static const char TOKEN_HEX[]="0123456789abcdef";
    for(unsigned i=0;i<16;++i) { out[2*i]=TOKEN_HEX[bytes[i]>>4]; out[2*i+1]=TOKEN_HEX[bytes[i]&15]; }
    out[32]=0;
}
static bool pocReady() {   // RX health only via the owner's atomic heartbeat
    return !ORCON_TX_RF_ENABLE && g_pocIdentityValid && orcon::state().fanKnown && txpoc::validIds(orcon::ids()) && txpoc::rxReady();
}
static bool pocAuthorize(bool mutation) {
    if(uint32_t(millis()-g_pocBootMs)>=600000) {
        server.send(401,"application/json","{\"error\":\"boot-session-expired\"}"); return false;
    }
    String host=server.header("Host"),local=WiFi.localIP().toString();
    String auth=server.header("Authorization"),csrf=server.header("X-CSRF-Token");
    String origin=server.header("Origin"),type=server.header("Content-Type");
    txpoc::Access a=txpoc::accessFrom(!g_apMode && WiFi.getMode()==WIFI_STA && WiFi.status()==WL_CONNECTED,
        host.c_str(),local.c_str(),origin.c_str(),type.c_str());
    const char* token=auth.startsWith("Bearer ")?auth.c_str()+7:"";
    txpoc::AccessResult result=g_pocSecurity.check(token,csrf.c_str(),a,mutation,millis());
    if(result!=txpoc::AccessResult::Allowed) {
        int code=result==txpoc::AccessResult::Limited?429:result==txpoc::AccessResult::Unauthorized?401:403;
        server.send(code,"application/json","{\"error\":\"access-denied\"}"); return false;
    }
    g_pocAuthenticated=true; return true;
}
static void pocStateBody(int code) {
    txpoc::controller().tick(millis());
    const txpoc::Status& s=txpoc::controller().status();
    JsonDocument d;
    d["firmware_mode"]=ORCON_TX_RF_ENABLE?"tx-poc-rf-disabled":"tx-poc-dryrun"; d["fw"]=FW_VERSION;
    d["dry_run"]=!ORCON_TX_RF_ENABLE; d["rf_capable"]=bool(ORCON_TX_RF_ENABLE); d["rf_armed"]=false;
    d["rf_sent"]=false; d["unit_confirmed"]=false;
    d["request"]=s.result.request.input.request; d["next_request"]=s.nextRequest;
    d["mode"]=s.result.request.input.mode; d["busy"]=s.busy; d["locked"]=s.locked;
    d["phase"]=txpoc::phaseName(s.phase); d["error"]=txpoc::errorName(s.result.error);
    d["rx_restored"]=s.result.rxRestored; d["bytes"]=(unsigned)s.result.bytes;
    char source[16],unit[16];
    const orcon::Ids& pinned=s.result.request.input.request?s.result.request.ids:orcon::ids();
    idStr(pinned.us,source,sizeof(source)); idStr(pinned.fan,unit,sizeof(unit));
    d["source_id"]=source; d["unit_id"]=unit;
    d["ready"]=pocReady(); d["csrf"]=g_pocSecurity.csrf();
    if(s.haveUnit) { d["unit_mode"]=s.unitMode; d["unit_age_s"]=(millis()-s.unitMs)/1000; }
    d["remote_seen"]=s.haveRemote;
    d["rx_check"]="dry-run observation; no radio mode switch";
    char body[1024];
    if(measureJson(d)>=sizeof(body)) { server.send(500,"application/json","{\"error\":\"state-too-large\"}"); return; }
    serializeJson(d,body,sizeof(body));
    server.sendHeader("Cache-Control","no-store"); server.sendHeader("X-Content-Type-Options","nosniff");
    server.send(code,"application/json",body);
}
static void handlePocState() { if(pocAuthorize(false)) pocStateBody(200); }
static void handlePocMode() {
    if(!pocAuthorize(true)) return;
#if ORCON_TX_RF_ENABLE
    // The old portal is explicitly dry-run. Never let it drive an RF backend.
    server.send(501,"application/json","{\"error\":\"rf-web-control-required\"}"); return;
#endif
    String body=server.arg("plain"); txpoc::Input input;
    if(!txpoc::parseInput(body.c_str(),body.length(),input)) {
        server.send(400,"application/json","{\"error\":\"expected-mode-1-2-3-and-request\"}"); return;
    }
    txpoc::controller().tick(millis());
    const rlog::Device* heard=nullptr; const size_t heardN=rlog::devices(&heard);
    const bool identityClear=!txpoc::identityConflict(orcon::ids(),rlog::seen(),heard,heardN);
    txpoc::Admission result=txpoc::controller().submit(input,orcon::ids(),
        g_pocIdentityValid && orcon::state().fanKnown,pocReady(),identityClear,millis());
    if(result==txpoc::Admission::Accepted || result==txpoc::Admission::Duplicate) {
        pocStateBody(result==txpoc::Admission::Accepted?202:200); return;
    }
    const char* error="invalid"; int code=400;
    switch(result) {
        case txpoc::Admission::UnknownUnit:error="unknown-or-invalid-identities"; code=403; break;
        case txpoc::Admission::Unavailable:error="radio-unavailable"; code=503; break;
        case txpoc::Admission::Busy:error="transaction-busy"; code=409; break;
        case txpoc::Admission::Limited:error="rate-limited"; code=429; break;
        case txpoc::Admission::Replay:error="request-sequence"; code=409; break;
        case txpoc::Admission::Conflict:error="idempotency-conflict"; code=409; break;
        case txpoc::Admission::IdentityConflict:error="source-id-heard-on-air"; code=403; break;
        case txpoc::Admission::IdentityUnverified:error="press-physical-remote-first"; code=409; break;
        case txpoc::Admission::UnitStateUnknown:error="unit-mode-unknown-or-stale"; code=409; break;
        case txpoc::Admission::Unchanged:error="unit-already-in-mode"; code=409; break;
        case txpoc::Admission::RemoteActive:error="remote-recently-active"; code=409; break;
        default:break;
    }
    char response[96]; snprintf(response,sizeof(response),"{\"error\":\"%s\"}",error);
    server.send(code,"application/json",response);
}
static void handlePocRoot() {
#if ORCON_TX_RF_ENABLE
    server.send(503,"text/plain","RF PoC portal disabled; use the explicit web-control firmware."); return;
#endif
    server.sendHeader("Cache-Control","no-store"); server.sendHeader("X-Frame-Options","DENY");
    server.sendHeader("Content-Security-Policy","default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; connect-src 'self'; frame-ancestors 'none'; base-uri 'none'; form-action 'none'");
    server.send_P(200,"text/html",TX_POC_HTML);
}
#endif // ORCON_TX_POC && !ORCON_WEB_CONTROL
#if !ORCON_TX_POC || ORCON_WEB_CONTROL
class ProfileNvs : public profiles::Storage {
public:
    bool read(uint8_t* out,size_t cap,size_t& len) override {
        Preferences p;if(!p.begin("orconprofiles",false))return false;
        if(!p.isKey("data")){len=0;p.end();return true;}
        len=p.getBytesLength("data");
        const bool ok=len>0&&len<=cap&&p.getBytes("data",out,len)==len;p.end();return ok;
    }
    bool write(const uint8_t* in,size_t len) override {
        Preferences p;if(!p.begin("orconprofiles",false))return false;
        const bool ok=p.putBytes("data",in,len)==len;p.end();return ok;
    }
};
static ProfileNvs profileNvs;
#endif
void begin() {
#if ORCON_OWNER_MODEL
    // A confirmed factory reset completes here, before anything reads NVS; interrupted, it resumes
    // at the next boot. Then a clean restart, so the device starts exactly as a new one.
    bool ran = false;
#if ORCON_TRIAL_ONLY
    // A dry run reads the reset marker once and never runs the reset machinery (Codex R3-04, R4-01): absent starts it;
    // pending or unreadable takes the fail-closed path below (its one rollback route: the previous, owner-model image
    // after the usual 300 s, else the trial's hardware deadline), and that image completes or repairs the reset.
    // resumeFactoryReset and the PRG marker writers are not part of this image (candidate.py's ELF check).
    const bool held = !ownerstore::trialMayStart();
    if (held) Serial.println("[ota] dry run: a factory reset is pending or its storage unreadable; left to the previous image");
    if (held) {
#elif ORCON_NATIVE_PROBE
    const bool unsettled = ownerstore::unsettledBoot();
    if (!unsettled && ownerstore::resetPending()) { oledInit(); notice("Fabrieksreset", "bezig: niet", "uitschakelen", 120000); }
    const bool canStart = unsettled ? ownerstore::trialMayStart() : ownerstore::resumeFactoryReset(ran);
    if (unsettled && !canStart) Serial.println("[ota] trial: a factory reset is pending or its storage unreadable; left to the previous image");
    if (!canStart) {
#else
    if (ownerstore::resetPending()) { oledInit(); notice("Fabrieksreset", "bezig: niet", "uitschakelen", 120000); }
    if (!ownerstore::resumeFactoryReset(ran)) {
#endif
        // The reset/ownership storage cannot be read, or a pending reset could not finish: fail closed, no
        // normal start. The PRG factory reset stays available (RST, then PRG 15 s, then confirm 5 s): it
        // rewrites that storage with a pending reset, so recovering never needs a computer.
        oledInit();
        pinMode(PIN_PRG_BTN, INPUT_PULLUP);
        // Every restart obeys the OTA settlement rule (Codex OWNER-10): during an unconfirmed update a restart
        // makes the bootloader return to the previous image first, which may predate the ownership model. So
        // then this loop neither restarts by itself nor accepts the reset; the user decides with RST.
        // Read again once a second: a passing read error neither latches this loop nor decides the return (Codex legacy r6).
        bool settled = !ownerstore::unsettledBoot();
        uint32_t lastRead = millis(), lastBack = 0;
        const uint32_t until = millis() + 60000;
        while (!settled || int32_t(millis() - until) < 0 || g_gesture.phase() != gesture::Phase::Idle) {   // never cut a menu short
            if (millis() - lastRead >= 1000) { lastRead = millis(); settled = !ownerstore::unsettledBoot(); }
            // An unconfirmed update that cannot read this storage still returns to the previous image after the usual
            // 300 s, but only while it reads as a trial right now and that image is a confirmed one of the ownership model
            // itself (Codex r4). Otherwise the OWNER-10 rule stands: no automatic return to a possibly pre-owner image, and
            // an unknown state is no trial; the user decides with RST. The slot scan is repeated at most every 10 s.
            if (!settled && millis() >= 300000 && g_gesture.phase() == gesture::Phase::Idle && (!lastBack || millis() - lastBack >= 10000)) {
                lastBack = millis();
                if (ota::trialNow() && ota::previousIsOwnerModel()) {
                    Serial.println("[ota] unconfirmed update cannot read the ownership storage: back to the previous image");
                    ota::rollbackNow();
                }
            }
            const gesture::Action a = g_gesture.poll(digitalRead(PIN_PRG_BTN), millis());
            if (a == gesture::Action::FactoryReset && !settled) notice("Update onbevestigd:", "reset kan niet,", "RST = vorige versie", 8000);
#if !ORCON_TRIAL_ONLY   // a dry run is never settled; the marker writer stays out of it (R4-01)
            else if (a == gesture::Action::FactoryReset) {
                if (!ownerstore::forceResetMarker()) notice("Reset mislukt:", "opslag onleesbaar,", "probeer opnieuw", 8000);
                else { notice("Fabrieksreset", "herstart en wist", "niet uitschakelen", 8000); delay(1500); ESP.restart(); }
            }
#endif
            if (g_gesture.visible(millis())) { g_msgUntil = 0; oledDraw(); }   // the countdown and menu come first
            else if (!g_msgUntil || int32_t(millis() - g_msgUntil) >= 0) {
                if (settled) notice("Opslag onleesbaar:", "RST, PRG 15 s vast", "= fabrieksreset", 60000);
                else notice("Opslag onleesbaar,", "update onbevestigd:", "RST = vorige versie", 60000);
            }
            delay(20);
        }
        ESP.restart();                                 // settled only: and offer it again
    }
    if (ran) { Serial.println("[reset] factory reset complete: restart as a new device"); delay(200); ESP.restart(); }
    ownerstore::begin();
    WiFi.onEvent(wifiEvent);
#endif
    loadConfig();          // also applies stored device IDs via orcon::setIds
#if !ORCON_TX_POC || ORCON_WEB_CONTROL
    profiles::store().begin(profileNvs);
    setupweb::restoreProfileSelection();
#endif
    oledInit();
    // RTC memory: random after a power cut, kept over a restart. Best-effort evidence (diagnostics only).
    g_watchRestarted = g_watchMark == WATCH_MARK && esp_reset_reason() == ESP_RST_SW;
    if (g_watchRestarted) g_staReason.store(uint8_t(g_watchReason), std::memory_order_relaxed);   // why it gave up
    g_watchMark = 0;
    WiFi.onEvent(staEvent, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    wifiConnect();

#if ORCON_SIGNED_OTA
    if (!g_apMode) MDNS.begin("orcon15rf");
#endif
#if !RX_ONLY   // RX-only: no network firmware update (would allow a TX-capable image)
    if (!g_apMode) {                    // OTA only makes sense on the home network
        ArduinoOTA.setHostname("orcon15rf");
        ArduinoOTA.begin();
    }
#endif

#if ORCON_TX_POC && !ORCON_WEB_CONTROL
    char csrf[33]; pocToken(g_pocBootToken); pocToken(csrf);
    if(!g_pocSecurity.begin(g_pocBootToken,csrf,millis())) g_pocBootToken[0]=0;
    memset(csrf,0,sizeof(csrf)); g_pocBootMs=millis();
    const char* headers[]={"Host","Origin","Authorization","X-CSRF-Token","Content-Type"};
    server.collectHeaders(headers,sizeof(headers)/sizeof(headers[0]));
    server.on("/",HTTP_GET,handlePocRoot);
    server.on("/api/tx-poc/state",HTTP_GET,handlePocState);
    server.on("/api/tx-poc/mode",HTTP_POST,handlePocMode);
    server.on("/api/oled",HTTP_POST,[](){ if(pocAuthorize(true)) handleOledSave(); });
    // No legacy command, ID, WiFi/config, log, setup or update routes in the PoC.
    server.onNotFound([](){ server.send(403,"application/json","{\"error\":\"route-disabled-in-poc\"}"); });
#elif ORCON_WEB_CONTROL
    // Wizard control + the read-only /api/state. Legacy mutations stay absent.
    setupweb::begin(server);
    server.on("/api/state", HTTP_GET, handleState);
#if ORCON_TX_CONTROL
    // The setup page's WiFi and OLED settings: logged in only (WiFi also from the setup AP).
    server.on("/api/netcfg", HTTP_GET,  [](){ if (setupweb::authorize(false, true)) handleNetCfg(); });
    server.on("/api/scan",   HTTP_GET,  [](){ if (setupweb::authorize(false, true)) handleScan(); });
    server.on("/api/wifi",   HTTP_POST, [](){ if (setupweb::authorize(true, true)) handleWifiSave(); });
    server.on("/api/oled",   HTTP_POST, [](){ if (setupweb::authorize(true)) handleOledSave(); });
#endif
    server.onNotFound([](){ if (captiveRedirect()) return; server.send(403,"application/json","{\"error\":\"route-disabled-in-web-control\"}"); });
#else
    setupweb::begin(server);            // "/" = setup wizard + /api/setup/*, /api/remote/*
#if !RX_ONLY
    server.on("/update",    HTTP_GET,  handleUpdatePage);
    server.on("/update",    HTTP_POST, handleUpdateDone, handleUpdateUpload);
#endif
    server.on("/api/state", handleState);
    server.onNotFound([](){ if (captiveRedirect()) return; server.send(404, "text/plain", "Not found"); });
#if ORCON_WEB_AUTH
    // Heltec V2 RX-only (the rollback image): settings need the web login. Identity editing and
    // the command route are gone (receive-only; pairing and profiles live in the setup page).
    server.on("/api/netcfg", HTTP_GET,  [](){ if (setupweb::authorize(false, true)) handleNetCfg(); });
    server.on("/api/scan",   HTTP_GET,  [](){ if (setupweb::authorize(false, true)) handleScan(); });
    server.on("/api/wifi",   HTTP_POST, [](){ if (setupweb::authorize(true, true)) handleWifiSave(); });
    server.on("/api/oled",   HTTP_POST, [](){ if (setupweb::authorize(true)) handleOledSave(); });
#else
    server.on("/api/netcfg", handleNetCfg);
    server.on("/api/cmd",   HTTP_POST, handleCmd);
    server.on("/api/ids",   HTTP_POST, handleIds);
    server.on("/api/scan",  handleScan);
    server.on("/api/wifi",  HTTP_POST, handleWifiSave);
#if defined(BOARD_HELTEC_V2)
    server.on("/api/oled",  HTTP_POST, handleOledSave);
#endif
#endif
#endif // ORCON_TX_POC routes
#if ORCON_SIGNED_OTA
    ota::begin(server);                 // signed OTA + /api/diag (every Heltec V2 SX1276 build)
#endif
#if ORCON_UPDATE_CHECK
    updsvc::begin(server);              // official-release update check + one-click install (control image)
#endif
#if ORCON_NATIVE_PROBE
    integration_probe::begin(server);
#endif
    server.begin();

    oledDraw();
}

void notifyStateChanged() { g_dirty = true; }

// ---- accessors for the on-screen System page -------------------------------
const char* ipAddr()       { return g_ip; }
const char* ssidName()     { return g_apMode ? WIFI_AP_NAME : g_ssid.c_str(); }
bool        apMode()       { return g_apMode; }
bool        wifiConnected(){ return !g_apMode && WiFi.status() == WL_CONNECTED; }
void wifiDiag(char* out, size_t n) {
    const bool up = wifiConnected();
    snprintf(out, n, "\"wifi\":{\"up\":%s,\"rssi\":%d,\"ip\":\"%s\",\"outages\":%lu,\"retries\":%lu,\"down_s\":%lu,"
             "\"last_outage_s\":%lu,\"ip_changes\":%lu,\"last_reason\":%u,\"watch_restart\":%s,\"restart_block\":\"%s\"},",
             up ? "true" : "false", up ? (int)WiFi.RSSI() : 0, g_ip, (unsigned long)g_watch.outages(),
             (unsigned long)g_watch.retries(), (unsigned long)(g_watch.downMs(millis()) / 1000),
             (unsigned long)g_lastOutageS, (unsigned long)g_ipChanges,
             (unsigned)g_staReason.load(std::memory_order_relaxed),
             g_watchRestarted ? "true" : "false", restartBlock() ? restartBlock() : "none");
}
uint32_t    wifiOutages()  { return g_watch.outages(); }
bool        maskIds()      { return g_maskIds; }
void        restartSoon()  { scheduleReboot(1200); }
bool        restartQueued() { return g_rebootArmed; }
// Only SSID + password: profiles, OLED and IDs stay. An empty SSID makes wifiConnect() start the setup AP.
void        forgetWifi()   {
#if ORCON_OWNER_MODEL
    eraseWifi();                                 // ours and the WiFi driver's copy
#else
    prefs.begin("orcon", false); prefs.remove("ssid"); prefs.remove("pass"); prefs.end();
#endif
    restartSoon();
}

void publishState() {
    oledDraw();
    g_dirty = false;
    g_lastPub = millis();
}

void loop() {
#if ORCON_TX_POC && !ORCON_WEB_CONTROL
    g_pocSecurity.expire(millis());
#endif
    oledTick();  // runs independently of state publishing and RF activity
    apRecovery(millis());
#if ORCON_OWNER_MODEL
    if (g_apMode) g_dns.processNextRequest();
    wifiTestTick(millis());
    // The PRG recovery mode lasts 15 minutes; then back to normal when a home network is stored.
    static bool physicalEnded = false;
    if (!physicalEnded && ownerstore::bootMode() != ownerstore::Mode::None && !ownerstore::physicalActive()) {
        physicalEnded = true;
        setupweb::note(rfcon::INFO, "herstelmodus afgelopen");
        if (g_ssid.length() && !provision::installing(ownerstore::state())) restartIn(1000);
        g_dirty = true;
    }
#endif
#if defined(BOARD_HELTEC_V2)
    prgPoll(millis());   // OLED wake button; a plain GPIO read, no RF/WiFi impact
#endif
    if (g_rebootArmed && int32_t(millis() - g_rebootAt) >= 0) ESP.restart();
    if (orcon::idsDirty()) {                  // pairing learned a fan -> persist it
        const orcon::Ids& id = orcon::ids();
        saveIds(id.us.cls, id.us.serial, id.fan.cls, id.fan.serial);
        orcon::clearIdsDirty();
        g_dirty = true;
    }
#if ORCON_WEB_CONTROL
    // Web-control pairing completed: store the learned unit once (never rewrite an
    // existing, identical pairing), then let orcon track it like a configured unit.
    ramses::DeviceId learned;
    if (setupweb::takeLearnedFan(learned)) {
        const orcon::Ids& id = orcon::ids();
        saveIds(id.us.cls, id.us.serial, learned.cls, learned.serial);
        orcon::setIds(id.us.cls, id.us.serial, learned.cls, learned.serial);
        g_dirty = true;
    }
#endif
    staWatch(millis());   // after the saves above: a learned pairing is never lost to the watch's restart
#if !RX_ONLY
    if (!g_apMode) ArduinoOTA.handle();
#endif
    server.handleClient();
#if ORCON_NATIVE_PROBE
    integration_probe::loop();
#endif
    oledTick();
    if (g_dirty || millis() - g_lastPub > 5000) publishState();
}

} // namespace net
