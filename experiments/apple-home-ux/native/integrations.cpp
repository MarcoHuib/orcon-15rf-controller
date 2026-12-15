#include "integrations.h"
#include "slow_ram.h"

#include <Arduino.h>
#include <atomic>
#include <freertos/timers.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <WebServer.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <lwip/sockets.h>
#include "config.h"
#include "fw_update.h"
#include "fw_update_esp.h"
#include "net.h"
#include "orcon_frames.h"
#include "ota_signed.h"
#include "rf_console.h"
#include "setup_web.h"
#if ORCON_MATTER
#include "orcon_matter.h"
#endif
#if ORCON_HAP
#include "orcon_hap.h"
#include "mdns_host.h"
#include "owner_key.h"
#include "owner_store.h"
#include "selection.h"
#include "admin_boot.h"
#include "admin_https.h"
#include "admin_rtc.h"
#include "tls_identity.h"
#endif
#if ORCON_MMDIAG
#include "mmdiag.h"
#endif
// A diagnostic trial (MATTER-MEMORY-INTEGRATION.md 5, Codex R2-08) is passive: HomeKit starts only when it is already
// set up and owner-enrolled; it never provisions, enrolls, resets HAP storage or opens a pairing window.
#ifndef ORCON_TRIAL_HK_PAIR   // the final validation trial: HomeKit may set up and pair (owner-approved, HomeKit's own storage)
#define ORCON_TRIAL_HK_PAIR 0
#endif
#define ORCON_TRIAL_PASSIVE (ORCON_TRIAL_ONLY && ORCON_MMDIAG && !ORCON_TRIAL_HK_PAIR)
#if !ORCON_HAP && ORCON_MDNS_HOST
#include "mdns_host.h"
#endif

// RF: every transmit path compiled out, or (ORCON_MM_TX, owner decision 2026-12-11) beta 2's complete control-matter
// set, whose every request passes setupweb::ctlAdmit (profile, identity, RF budget) like the web page and Siri.
#define ORCON_PROBE_TX (ORCON_TX_RF_ENABLE && ORCON_TX_PAIR && ORCON_TX_CONTROL && ORCON_MATTER)
#if !ORCON_NATIVE_PROBE || !ORCON_WEB_AUTH || RX_ONLY != 1 || \
    !(ORCON_PROBE_TX || (!ORCON_TX_RF_ENABLE && !ORCON_TX_PAIR && !ORCON_TX_CONTROL))
#error "The native integration probe requires owner authentication and either no RF transmit path or the control-matter set"
#endif

namespace integration_probe {
namespace {
constexpr uint8_t matterBit = 1, hapBit = 2;
constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
constexpr char storage[] = "orconProbe";
uint8_t bootMask = 0, savedMask = 0;
bool loaded = false;
WebServer* web;
#if ORCON_HAP
const char* hapState = "waiting";
bool hapAttempted = false;
bool hapRunning = false;
bool pairShown = false;
bool pairPending = false;
uint32_t pairRequestedAt = 0;
constexpr uint32_t confirmWindowMs = 45000;
bool resetChecked = false, resetBlocked = false;
Selection selection;
unsigned conflicts = 0, duplicates = 0, admissions = 0;
int admission = 0;

uint8_t unitIndex() {
    using orcon::Mode;
    bool busy;
    switch (static_cast<Mode>(setupweb::matterUnitMode(busy))) {
    case Mode::Low: return 0;
    case Mode::Medium: return 1;
    case Mode::High: case Mode::Boost: return 2;   // as Matter shows them (orcon_matter_control.h viewOfUnit):
    case Mode::Auto: case Mode::Auto2: return 3;   // the 15RF timer runs high, Auto2 is Auto
    case Mode::Away: return 4;
    default: return 255;
    }
}

bool allowHapMutation(const char* body) {
    if (!setupweb::authorize(true)) return false;
    if (web->arg("plain") != body) {
        web->send(400, "application/json", "{\"error\":\"request-format\"}");
        return false;
    }
    if (!net::wifiConnected() || net::restartQueued() || updsvc::updateBoot() || updsvc::busy() ||
        ownerstore::unsettledBoot() || setupweb::busy()) {
        web->send(409, "application/json", "{\"error\":\"not-ready\"}");
        return false;
    }
    web->sendHeader("Cache-Control", "no-store");
    return true;
}

void provisionHap() {
    if (!allowHapMutation("{}")) return;
    uint8_t binding[32];
    if (hapRunning || resetBlocked || !ownerstore::hapOwnerBinding(binding, true) ||
        orcon_hap::provisionLocal(binding) != ESP_OK) {
        web->send(409, "application/json", "{\"error\":\"storage-or-already-provisioned\"}");
        return;
    }
    web->send(202, "application/json", "{\"restart_required\":true}");
}

void pairOpen() {
    if (!allowHapMutation("{}")) return;
    if (!hapRunning || pairShown || pairPending) {
        web->send(409, "application/json", "{\"error\":\"pair-window-unavailable\"}");
        return;
    }
    pairPending = true;
    pairRequestedAt = millis();
    net::showHapPairPrompt(true);
    web->send(202, "application/json", "{\"approval\":\"prg\",\"seconds\":45}");
}

void closeWindow() {
    orcon_hap::closePairWindow();
    pairPending = false;
    pairShown = false;
    net::showHapPairCode(nullptr);
}

void pairClose() {
    if (!setupweb::authorize(true)) return;
    if (web->arg("plain") != "{}") {
        web->send(400, "application/json", "{\"error\":\"request-format\"}");
        return;
    }
    closeWindow();
    web->send(200, "application/json", "{\"open\":false}");
}

constexpr char resetKey[] = "hapReset";
void resetHap() {
    if (!allowHapMutation("{\"confirm\":\"HomeKit\"}")) return;
    uint8_t binding[32];
    Preferences prefs;
    if (orcon_hap::checkResetRegion() != ESP_OK || !ownerstore::hapOwnerBinding(binding, true) ||
        !prefs.begin(storage, false) || prefs.putBytes(resetKey, binding, sizeof(binding)) != sizeof(binding)) {
        web->send(409, "application/json", "{\"error\":\"reset-unsafe-or-storage\"}");
        return;
    }
    closeWindow();
    web->send(202, "application/json", "{\"restart_required\":true}");
    net::restartSoon();
}

void resumeHapReset() {
    resetChecked = true;
    Preferences prefs;
#if ORCON_TRIAL_PASSIVE
    // Read only (opening read-write would also create the namespace): a pending reset blocks HomeKit, nothing is erased.
    if (prefs.begin(storage, true) && prefs.isKey(resetKey)) { resetBlocked = true; hapState = "hap-reset-pending"; }
    return;
#endif
    if (!prefs.begin(storage, false) || !prefs.isKey(resetKey)) return;
    uint8_t requested[32], current[32];
    resetBlocked = true;
    hapState = "hap-reset-blocked";
    if (prefs.getBytesLength(resetKey) != sizeof(requested) ||
        prefs.getBytes(resetKey, requested, sizeof(requested)) != sizeof(requested) ||
        !ownerstore::hapOwnerBinding(current, false) || memcmp(requested, current, sizeof(current)) != 0) return;
    if (orcon_hap::eraseResetRegion() == ESP_OK && prefs.remove(resetKey)) {
        resetBlocked = false;
        hapState = "setup-required";
    }
}

// ---- the owner's HTTPS management boot (orcon_admin, RUNTIME-HARDENING-2.md chapter 6) ----
void metrics(const char* phase);
constexpr char adminHostname[] = "orcon15rf.local";
uint8_t adminOwner[32];
bool adminStarted = false, adminLeaving = false;
uint32_t adminLinkDownAt = 0;
std::atomic<bool> hapRestartWanted{false};

// HTTPS task: the owner's key file opens with the passphrase and holds the registered owner key. The same
// check as the recovery route; the private key is wiped at once and never stored.
bool adminOwnerProof(const char* pem, const char* passphrase) {
    uint8_t d[ownerkey::PRIV_LEN], q[ownerkey::PUB_LEN], registered[ownerkey::PUB_LEN];
    const bool ok = ownerstore::cryptoReady() && !ownerkey::decryptPem(pem, passphrase, ownerstore::crypto(), d, q) &&
                    ownerstore::ownerKey(registered) && ownerkey::samePub(q, registered);
    ownerkey::wipe(d, sizeof(d));
    return ok;
}
const char* adminHapState() { return hapState; }
// HTTPS task: create the setup on the device; the loop task starts HAP with it.
const char* adminProvision() {
    uint8_t binding[32];
    if (hapRunning || resetBlocked) return "already-provisioned-or-blocked";
    if (!ownerstore::hapOwnerBinding(binding, true) || orcon_hap::provisionLocal(binding) != ESP_OK) return "storage";
    hapRestartWanted = true;
    return nullptr;
}
// HTTPS task: the same durable, owner-bound intent as POST /api/native-probe/hap-reset.
const char* adminReset() {
    uint8_t binding[32];
    Preferences prefs;
    if (orcon_hap::checkResetRegion() != ESP_OK || !ownerstore::hapOwnerBinding(binding, true) ||
        !prefs.begin(storage, false) || prefs.putBytes(resetKey, binding, sizeof(binding)) != sizeof(binding))
        return "reset-unsafe-or-storage";
    return nullptr;
}

// POST /api/native-probe/admin-boot {}: the owner's session and CSRF token, like every HAP mutation. Only a
// restart: nothing in it is secret, and the management boot grants nothing without the owner key file.
void requestAdminBoot() {
    if (!allowHapMutation("{}")) return;
    if (adminboot::active() || !(bootMask & hapBit) || resetBlocked) {
        web->send(409, "application/json", "{\"error\":\"management-unavailable\"}");
        return;
    }
    adminboot::request();
    setupweb::note(rfcon::INFO, "beheer: herstart in de tijdelijke HTTPS-beheermodus (op verzoek van de eigenaar)");
    web->send(202, "application/json", "{\"restart\":\"management\"}");
    net::restartSoon();
}

// GET /api/native-probe/tls-root: the device root to install, only on the WPA2 setup access point (the
// first exchange). On the home network a substituted root could not be noticed, so it is refused there.
void tlsRoot() {
    if (!net::fromSetupAp()) {
        web->send(403, "application/json", "{\"error\":\"setup-access-point-only\"}");
        return;
    }
    uint8_t binding[32];
    auto* id = new (std::nothrow) tls_identity::Identity;
    char fingerprint[96];
    if (!id || !ownerstore::hapOwnerBinding(binding, false) ||
        (tls_identity::load(adminHostname, binding, *id) != ESP_OK && tls_identity::issue(adminHostname, binding, *id) != ESP_OK) ||
        !tls_identity::fingerprint(id->root, fingerprint)) {
        delete id;
        web->send(409, "application/json", "{\"error\":\"identity-unavailable\"}");
        return;
    }
    web->sendHeader("Cache-Control", "no-store");
    web->sendHeader("X-Orcon-Root-SHA256", fingerprint);
    web->sendHeader("Content-Disposition", "attachment; filename=\"orcon15rf-root.pem\"");
    web->send(200, "application/x-pem-file", id->root);
    ownerkey::wipe(id, sizeof(*id));
    delete id;
}

void adminLoop() {
    const uint32_t now = millis();
    if (!net::wifiConnected()) { if (!adminLinkDownAt) adminLinkDownAt = now ? now : 1; }
    else adminLinkDownAt = 0;
    if (!adminStarted && hapAttempted && net::wifiConnected()) {
        adminStarted = true;
        static const admin_https::Host host{adminHostname, adminOwner, adminOwnerProof, adminHapState, adminProvision, adminReset};
        const esp_err_t result = ownerstore::hapOwnerBinding(adminOwner, false) ? admin_https::start(host) : ESP_ERR_INVALID_STATE;
        char line[96];
        snprintf(line, sizeof(line), "beheer: HTTPS-beheer %s", result == ESP_OK ? "gestart" : esp_err_to_name(result));
        setupweb::note(result == ESP_OK ? rfcon::INFO : rfcon::WARN, line);
        metrics("management-https");
        if (result != ESP_OK) adminLeaving = true;   // nothing to manage: back to normal at once
    }
    const auto leave = adminLeaving ? adminboot::Leave::Cancelled
        : adminStarted ? adminboot::leave(now, admin_https::lastActivity(), adminLinkDownAt, admin_https::cancelled(), admin_https::busy())
        : adminboot::leave(now, 0, adminLinkDownAt, false, false);
    if (leave != adminboot::Leave::Stay && !net::restartQueued()) {
        char line[80];
        snprintf(line, sizeof(line), "beheer: terug naar normaal gebruik (%s)", adminboot::name(leave));
        setupweb::note(rfcon::INFO, line);
        net::restartSoon();
    }
}
#endif

// Without the extended heap monitor (M2) a failed allocation still leaves a trace in the owner status.
std::atomic<unsigned> allocFailures{0}, allocLastSize{0};
bool allocHook = false;   // the failure hook is in place: only then does a count of 0 mean anything (Codex R3-09)
void allocFailed(size_t size, uint32_t, const char*) {
    ++allocFailures;
    allocLastSize = unsigned(size);
}
unsigned stackFree(const char* task) {
    const TaskHandle_t handle = xTaskGetHandle(task);
    return handle ? unsigned(uxTaskGetStackHighWaterMark(handle)) : 0u;
}

struct Phase { const char* name; uint32_t ms, internal, minimum, largest; };
Phase phases[10];
uint8_t phaseCount = 0;
void metrics(const char* phase) {
#if ORCON_MMDIAG
    mmdiag::phase(phase);
#endif
    if (phaseCount < sizeof(phases) / sizeof(phases[0]))   // the physical trial reads these over WiFi (no serial)
        phases[phaseCount++] = {phase, millis(), unsigned(heap_caps_get_free_size(caps)),
                                unsigned(heap_caps_get_minimum_free_size(caps)), unsigned(heap_caps_get_largest_free_block(caps))};
    printf("[native-probe] %s internal=%u minimum=%u largest=%u tasks=%u loop_stack_free=%u\n",
           phase, unsigned(heap_caps_get_free_size(caps)), unsigned(heap_caps_get_minimum_free_size(caps)),
           unsigned(heap_caps_get_largest_free_block(caps)), unsigned(uxTaskGetNumberOfTasks()),
           unsigned(uxTaskGetStackHighWaterMark(nullptr)));
}

// Beta 3 health (owner 12-14): the web interface answers a real request, and a slot for the next OTA exists. The web
// self-test is one GET /api/ota over the loopback to this board's own server (the loop task serves it while a small
// task of its own waits, at most 4 s). Refresh every 15 s during an OTA trial, then every 10 minutes if healthy.
enum : int { kWebNotRun, kWebRunning, kWebOk, kWebFailed };
const char* const kWebName[] = {"not-run", "running", "ok", "failed"};
std::atomic<int> webTest{kWebNotRun};
uint32_t webTestAt = 0, webOkAt = 0;
uint32_t webTestOutages = 0;
unsigned webFails = 0;
void webProbe(void*) {
    bool ok = false;
    const int fd = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd >= 0) {
        timeval tv{4, 0};
        lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        lwip_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        sockaddr_in a{};
        a.sin_family = AF_INET; a.sin_port = htons(80); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        static const char req[] = "GET /api/ota HTTP/1.1\r\nHost: orcon15rf.local\r\nConnection: close\r\n\r\n";
        char head[12];
        size_t n = 0;
        if (lwip_connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 &&
            lwip_send(fd, req, sizeof req - 1, 0) == int(sizeof req - 1)) {
            for (int r; n < sizeof head && (r = lwip_recv(fd, head + n, sizeof head - n, 0)) > 0;) n += size_t(r);
            ok = n == sizeof head && !memcmp(head, "HTTP/1.1 200", sizeof head);
        }
        lwip_close(fd);
    }
    webTest.store(ok ? kWebOk : kWebFailed);
    vTaskDelete(nullptr);
}
void webProbeTick(uint32_t now) {
    static int seen = kWebNotRun;
    const int st = webTest.load();
    const bool wifi = net::wifiConnected();
    const uint32_t outages = net::wifiOutages();
    if (!wifi || outages != webTestOutages) webOkAt = 0;
    if (st != seen) {   // a finished test, counted once
        if (st == kWebOk && wifi && outages == webTestOutages) webOkAt = webTestAt;
        if (st == kWebFailed) { ++webFails; webOkAt = 0; }
        seen = st;
    }
    if (st == kWebRunning || !wifi || now < 20000) return;
    const uint32_t interval = !ota::pendingVerify() && webOkAt ? 600000u : 15000u;
    if (webTestAt && now - webTestAt < interval) return;
    seen = kWebRunning;
    webTest.store(kWebRunning);
    webTestAt = now;
    webTestOutages = outages;
    if (xTaskCreate(webProbe, "web_probe", 3072, nullptr, 1, nullptr) != pdPASS) webTest.store(kWebFailed);
}
bool webOk() {
    const uint32_t maxAge = ota::pendingVerify() ? 20000u : 605000u;
    return webOkAt && webTest.load() != kWebFailed && millis() - webOkAt < maxAge
        && net::wifiConnected() && net::wifiOutages() == webTestOutages;
}
bool otaSlotOk() {
    const esp_partition_t* run = esp_ota_get_running_partition();
    const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
    const esp_partition_t* boot = esp_ota_get_boot_partition();
    return run && boot && boot->address == run->address && next && next->address != run->address
        && next->size >= run->size && !next->encrypted && !updsvc::busy() && !net::restartQueued();
}

void status() {
    if (!setupweb::authorize(false)) return;
#if ORCON_MATTER
    const char* matter = matterEnabled() ? orcon_matter::matterStateName() : "disabled";
#else
    const char* matter = "unavailable";
#endif
#if ORCON_HAP
    char hapMetrics[240] = "\"hap_pairs\":null,\"hap_connections\":null";
    if (hapRunning) orcon_hap::diagnostics(hapMetrics, sizeof(hapMetrics));
    const char* hap = updsvc::updateBoot() ? "maintenance" : bootMask & hapBit ? hapState : "disabled";
    const bool management = adminboot::active();
#else
    const char* hap = "unavailable";
#endif
    const char* memory = fwup::memoryOk(heap_caps_get_free_size(caps), heap_caps_get_largest_free_block(caps));
    static char output[1600] ORCON_SLOW_BSS;   // static: the loop task had 2.7 KB stack left in the physical trial
    const int size = snprintf(output, sizeof(output),
        "{\"matter\":\"%s\",\"hap\":\"%s\",\"boot_mask\":%u,\"saved_mask\":%u,\"maintenance\":%s,"
        "\"health\":{\"wifi\":%s,\"web\":\"%s\",\"owner_web\":%s,\"web_ok_age_s\":%ld,\"web_fails\":%u,\"ota_slot\":%s,\"memory\":\"%s\",\"confirm_ready\":%s},"
#if ORCON_HAP
        "\"management\":%s,"
#endif
        "\"internal\":%u,\"minimum\":%u,\"largest\":%u,\"tasks\":%u,\"loop_stack_free\":%u,\"rf\":%s,"
        "\"alloc_failures\":%u,\"alloc_last_failed\":%u,\"alloc_hook\":%s,\"timer_stack_free\":%u,\"telemetry_stack_free\":%u"
#if ORCON_HAP || ORCON_MDNS_HOST
        ",\"alias\":%d,\"alias_failures\":%u"   // Orcon's name next to CHIP's Matter hostname (Codex R2-09)
#endif
#if ORCON_HAP
        ",\"hap_window\":\"%s\",\"hap_conflicts\":%u,\"hap_duplicates\":%u,\"hap_admissions\":%u,\"hap_last_admission\":%d,%s"
#endif
        "}", matter, hap, unsigned(bootMask), unsigned(savedMask), updsvc::updateBoot() ? "true" : "false",
        net::wifiConnected() ? "true" : "false",
        webOk() ? "ok" : (webTest.load() == kWebOk ? "stale" : kWebName[webTest.load()]),
        setupweb::ownerWebReady() ? "true" : "false",
        webOkAt ? long((millis() - webOkAt) / 1000) : -1L, webFails, otaSlotOk() ? "true" : "false",
        memory ? memory : "ok",
        otaConfirmReady() ? "true" : "false",
#if ORCON_HAP
        management ? "true" : "false",
#endif
        unsigned(heap_caps_get_free_size(caps)),
        unsigned(heap_caps_get_minimum_free_size(caps)), unsigned(heap_caps_get_largest_free_block(caps)),
        unsigned(uxTaskGetNumberOfTasks()), unsigned(uxTaskGetStackHighWaterMark(nullptr)), ORCON_PROBE_TX ? "true" : "false",
        allocFailures.load(), allocLastSize.load(), allocHook ? "true" : "false",
        unsigned(uxTaskGetStackHighWaterMark(xTimerGetTimerDaemonTaskHandle())),
        stackFree("orcon_mtr")
#if ORCON_HAP || ORCON_MDNS_HOST
        , int(mdns_host::delegatedNow()), mdns_host::refreshFailures()
#endif
#if ORCON_HAP
        , pairShown ? "open" : pairPending ? "prg" : "closed", conflicts, duplicates, admissions, admission, hapMetrics
#endif
    );
    int at = size > 0 ? size - 1 : size;   // reopen the object: append the phase snapshots
    if (at > 0 && at < int(sizeof(output))) {
        at += snprintf(output + at, sizeof(output) - at, ",\"phases\":[");
        // A phase entry is at most 120 B: one is added only while it and the closing part still fit (valid JSON);
        // the ones left out are counted, never silently dropped.
        uint8_t i = 0;
        for (; i < phaseCount && at > 0 && at + 150 < int(sizeof(output)); ++i)
            at += snprintf(output + at, sizeof(output) - at, "%s{\"p\":\"%s\",\"ms\":%u,\"internal\":%u,\"minimum\":%u,\"largest\":%u}",
                           i ? "," : "", phases[i].name, unsigned(phases[i].ms), unsigned(phases[i].internal),
                           unsigned(phases[i].minimum), unsigned(phases[i].largest));
        if (at > 0 && at < int(sizeof(output)))
            at += snprintf(output + at, sizeof(output) - at, "],\"phases_left_out\":%u}", unsigned(phaseCount - i));
    }
    web->sendHeader("Cache-Control", "no-store");
    if (size < 0 || at < 0 || at >= static_cast<int>(sizeof(output))) {
        web->send(500, "application/json", "{\"error\":\"diagnostic-size\"}");
        return;
    }
    web->send(200, "application/json", output);
}

void configure() {
    if (!setupweb::authorize(true)) return;
    if (updsvc::updateBoot() || net::restartQueued()) {
        web->send(409, "application/json", "{\"error\":\"restart-or-maintenance\"}");
        return;
    }
    JsonDocument doc;
    if (web->arg("plain").length() > 80 || deserializeJson(doc, web->arg("plain")) || doc.size() != 2 ||
        !doc["matter"].is<bool>() || !doc["hap"].is<bool>()) {
        web->send(400, "application/json", "{\"error\":\"expected-matter-and-hap-booleans\"}");
        return;
    }
    const uint8_t requested = (doc["matter"].as<bool>() ? matterBit : 0) | (doc["hap"].as<bool>() ? hapBit : 0);
    Preferences prefs;
    if (!prefs.begin(storage, false) || prefs.putUChar("enabled", requested) != 1) {
        web->send(503, "application/json", "{\"error\":\"storage\"}");
        return;
    }
    savedMask = requested;
    web->send(202, "application/json", "{\"restart_required\":true}");
}

void page() {
    if (!setupweb::authorize(false)) return;
    web->sendHeader("Cache-Control", "no-store");
    web->send(200, "text/html; charset=utf-8", R"HTML(<!doctype html>
<html lang="nl"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Orcon-integraties</title><h1>Orcon-integraties</h1>
<p>Matter, Apple HomeKit, onderhoud en diagnose.</p>
<form><fieldset disabled><legend>Integraties na de volgende herstart</legend>
<label><input id="matter" type="checkbox"> Matter</label>
<label><input id="hap" type="checkbox"> Apple HomeKit</label>
<p>Als je beide integraties met dezelfde Apple Woning koppelt, kunnen twee accessoires verschijnen.</p>
<p>Uitschakelen bewaart de koppelingen. Definitief verwijderen is een afzonderlijke handeling.</p>
<button>Opslaan</button></fieldset></form><p id="status" role="status"></p>
<fieldset id="hap-actions" hidden disabled><legend>HomeKit-koppelingen</legend>
<button id="hap-setup">Koppeling voorbereiden</button>
<button id="hap-open">Koppelvenster aanvragen</button>
<button id="hap-close">Koppelvenster sluiten</button>
<button id="hap-reset">HomeKit-koppelingen wissen</button>
<button id="admin-boot">Beveiligd beheer (HTTPS) starten</button>
<p>Beveiligd beheer herstart de controller tijdelijk zonder Matter, hooguit 15 minuten. Open daarna
https://orcon15rf.local/ en meld je aan met je eigenaarssleutelbestand.</p>
</fieldset>
<fieldset id="ota-actions" disabled><legend>Onderhoud</legend>
<button id="ota-start">Herstart voor OTA</button>
<button id="ota-cancel" hidden>Terug naar normale start</button>
</fieldset>
<fieldset id="diag-actions"><legend>Diagnose</legend>
<button id="diag-export" type="button">Diagnose exporteren</button>
<p>Eén JSON-bestand voor analyse: geheugen, CPU, Matter, HomeKit, opdrachten, RF, wifi en herstarts. Zonder
wachtwoorden, sleutels of adressen; apparaat-ID's alleen gemaskeerd.</p>
</fieldset>
<script>
const form = document.querySelector("form"), state = document.querySelector("#status");
const controls = ["matter", "hap"].map(key => document.getElementById(key));
let token;
async function json(url) {
    const response = await fetch(url);
    if (!response.ok) throw new Error("Open de beheerpagina en meld je opnieuw aan.");
    return response.json();
}
async function load() {
    const [session, probe] = await Promise.all([json("/api/setup/state"), json("/api/native-probe")]);
    token = session.token;
    if (!token) throw new Error("Meld je aan op de beheerpagina.");
    controls.forEach((element, index) => {
        element.disabled = probe[element.id] === "unavailable";
        element.checked = !element.disabled && !!(probe.saved_mask & (1 << index));
    });
    form.firstElementChild.disabled = probe.maintenance;
    const hapActions = document.getElementById("hap-actions");
    hapActions.hidden = probe.hap === "unavailable";
    hapActions.disabled = probe.maintenance;
    document.getElementById("ota-actions").disabled = false;
    document.getElementById("ota-start").hidden = probe.maintenance;
    document.getElementById("ota-cancel").hidden = !probe.maintenance;
    state.textContent = "Matter: " + probe.matter + " · Apple HomeKit: " + probe.hap;
}
form.onsubmit = async event => {
    event.preventDefault();
    form.firstElementChild.disabled = true;
    try {
        const response = await fetch("/api/native-probe", { method:"POST",
            headers:{"Content-Type":"application/json","X-Orcon-Token":token},
            body:JSON.stringify(Object.fromEntries(controls.map(element => [element.id, element.checked]))) });
        if (!response.ok) throw new Error("Opslaan mislukt.");
        state.textContent = "Opgeslagen. De wijzigingen gaan in na herstart.";
    } catch (error) { state.textContent = error.message; }
    finally { form.firstElementChild.disabled = false; }
};
function command(id, path, message, body = {}, confirmation) {
    document.getElementById(id).onclick = async () => {
        if (confirmation && !confirm(confirmation)) return;
        try {
            const response = await fetch(path, { method:"POST",
                headers:{"Content-Type":"application/json","X-Orcon-Token":token}, body:JSON.stringify(body) });
            const result = await response.json();
            if (!response.ok) throw new Error(result.error ?? "Opdracht mislukt.");
            state.textContent = message;
        } catch (error) { state.textContent = error.message; }
    };
}
command("hap-setup", "/api/native-probe/hap-setup", "Voorbereid. Herstart de controller.");
command("hap-open", "/api/native-probe/hap-pair/open", "Druk binnen 45 seconden kort op PRG. De code verschijnt op het OLED.");
command("hap-close", "/api/native-probe/hap-pair/close", "Koppelvenster gesloten.");
command("hap-reset", "/api/native-probe/hap-reset", "Herstart om de HomeKit-koppelingen te wissen.",
    {confirm:"HomeKit"}, "Wis alle Apple HomeKit-koppelingen en HomeKit-namen op dit apparaat?");
command("admin-boot", "/api/native-probe/admin-boot", "De controller herstart in beveiligd beheer. Open https://orcon15rf.local/.");
command("ota-start", "/api/update/restart", "De controller herstart voor onderhoud.");
command("ota-cancel", "/api/update/cancel", "De controller keert terug zodra de updatebewerking veilig gestopt is.");
document.getElementById("diag-export").onclick = async () => {
    const out = {exported: new Date().toISOString()};
    const read = url => json(url).catch(error => ({error: error.message}));
    state.textContent = "Diagnose verzamelen…";
    for (const [key, url] of [["diag", "/api/diag"], ["probe", "/api/native-probe"], ["memory", "/api/native-probe/memory"],
                              ["remote", "/api/remote/state"], ["commands", "/api/remote/log"]]) out[key] = await read(url);
    for (const part of ["phases", "lows", "events", "line", "hours"]) {   // every page of each table
        out[part] = [];
        for (let from = 0, pages = 0; pages < 40; ++pages) {
            const page = await read("/api/native-probe/memory?part=" + part + "&from=" + from);
            out[part].push(page);
            const rows = (page[part] || []).length;
            if (!rows || page.from + rows >= page.total) break;
            from = page.from + rows;
        }
    }
    out.console = [];   // the RF console: masked device IDs only
    for (let after = 0, pages = 0; pages < 10; ++pages) {
        const page = await read("/api/setup/console?after=" + after);
        out.console.push(page);
        if (!page.more || !(page.ev || []).length) break;
        after = page.ev[page.ev.length - 1].s;
    }
    out.matter_control = (await read("/api/connect")).control;   // Matter's admissions and mirror updates (no identity)
    const rx = await read("/api/state");   // the receiver's counters only
    out.rx = Object.fromEntries(Object.entries(rx).filter(([key]) => key.startsWith("rf_")));
    if (out.diag.wifi) delete out.diag.wifi.ip;   // no addresses in the file
    const link = document.createElement("a");
    link.href = URL.createObjectURL(new Blob([JSON.stringify(out, null, 1)], {type: "application/json"}));
    link.download = "orcon-diagnose-" + out.exported.replace(/[:.]/g, "-") + ".json";
    link.click();
    state.textContent = "Diagnose geëxporteerd.";
};
load().catch(error => { state.textContent = error.message; });
</script></html>)HTML");
}
}

void earlyBegin() {
    if (loaded) return;
    loaded = true;
    // The allocator's failure hook first, so the count covers everything after it, the diagnostics' setup included.
    allocHook = heap_caps_register_failed_alloc_callback(allocFailed) == ESP_OK;
#if ORCON_MMDIAG
    mmdiag::setAllocHook(allocHook);
    mmdiag::begin();
#endif
#if ORCON_HAP || ORCON_MDNS_HOST
    mdns_host::keep("orcon15rf");   // M3: the web interface's name survives CHIP's Matter hostname
#endif
    Preferences prefs;
    if (prefs.begin(storage, true)) savedMask = prefs.getUChar("enabled", matterBit) & (matterBit | hapBit);
    else savedMask = matterBit;
    bootMask = savedMask & ((ORCON_MATTER ? matterBit : 0) | (ORCON_HAP ? hapBit : 0));
#if ORCON_TRIAL_HAP && ORCON_TRIAL_ONLY
    bootMask = matterBit | hapBit;   // this trial boot only; savedMask (beta 2's setting) is read, never written
#endif
    metrics("before-radio-and-network");
}

void afterEarlyBegin() { metrics("after-early-init"); }

bool integrationsConfigured() { return bootMask != 0; }
bool matterEnabled() {
#if ORCON_HAP
    if (adminboot::active()) return false;   // the management boot: HTTPS and HAP, Matter back at the next start
#endif
    return (bootMask & matterBit) && !updsvc::updateBoot();
}
// A trial boot of this image is confirmed only when what it must deliver runs (on top of ota_signed.cpp's WiFi, RX and
// owner key): HAP and Matter when enabled, and enough heap for the next OTA, so a confirmed image can always be updated.
bool otaConfirmReady() {
    if (updsvc::updateBoot()) return false;
#if ORCON_HAP
    if (adminboot::active()) return false;
#endif
    if (fwup::memoryOk(heap_caps_get_free_size(caps), heap_caps_get_largest_free_block(caps))) return false;
    if (!setupweb::ownerWebReady() || !webOk() || !otaSlotOk()) return false;
#if ORCON_MATTER
    if (matterEnabled() && !orcon_matter::matterReady()) return false;
#endif
#if ORCON_HAP
    return !(bootMask & hapBit) || hapRunning;
#else
    return true;
#endif
}

bool otaConfirmWebFresh() {
    // At confirmation, require a completed reply from this probe cycle, not an earlier cycle still in progress.
    return webOk() && webTest.load() == kWebOk && millis() - webOkAt <= 5000u;
}

bool confirmHapPairing() {
#if ORCON_HAP
    if (pairShown) { closeWindow(); return true; }
    if (!pairPending) return false;
    pairPending = false;
    char code[11]{};
    if (millis() - pairRequestedAt < confirmWindowMs && net::wifiConnected() &&
        !net::restartQueued() && !updsvc::busy() && orcon_hap::openPairWindow(code)) {
        pairShown = true;
        net::showHapPairCode(code);
        ownerkey::wipe(code, sizeof(code));
    } else {
        net::showHapPairPrompt(false);
    }
    return true;
#else
    return false;
#endif
}

void begin(WebServer& server) {
    web = &server;
    server.on("/native-probe", HTTP_GET, page);
    server.on("/api/native-probe", HTTP_GET, status);
    server.on("/api/native-probe", HTTP_POST, configure);
#if ORCON_MMDIAG
    server.on("/api/native-probe/memory", HTTP_GET, [] {
        size_t cap = 0;
        char* buf = setupweb::responseBuffer(cap);   // the server's one reply buffer: routes run one at a time
        if (setupweb::authorize(false)) mmdiag::serve(*web, buf, cap, allocFailures.load(), allocLastSize.load());
    });
#endif
#if ORCON_HAP
    server.on("/api/native-probe/hap-setup", HTTP_POST, provisionHap);
    server.on("/api/native-probe/hap-pair/open", HTTP_POST, pairOpen);
    server.on("/api/native-probe/hap-pair/close", HTTP_POST, pairClose);
    server.on("/api/native-probe/hap-reset", HTTP_POST, resetHap);
    server.on("/api/native-probe/admin-boot", HTTP_POST, requestAdminBoot);
    server.on("/api/native-probe/tls-root", HTTP_GET, tlsRoot);
#endif
    metrics("after-network");
}

void loop() {
    webProbeTick(millis());
#if ORCON_MMDIAG
    static uint32_t noted = 0;
    if (millis() - noted >= 1000) {   // the hourly history's outside counts (mmdiag::note)
        noted = millis();
        unsigned commands = 0, refused = 0;
        setupweb::cmdTotals(commands, refused);
#if ORCON_HAP
        const unsigned hapNow = hapRunning ? orcon_hap::connectionsNow() : 0;
#else
        const unsigned hapNow = 0;
#endif
        mmdiag::note(hapNow, unsigned(net::wifiOutages()), commands, refused, allocFailures.load());
    }
#endif
#if ORCON_MMDIAG
    // Phases of their own: Matter's server up (the subscription resumption follows it), then one per minute.
    static bool matterUp = false;
    static uint32_t minute = 0;
#if ORCON_MATTER
    if (!matterUp && orcon_matter::serverReadySeen()) { matterUp = true; mmdiag::phase("matter-ready"); }
#endif
    static const char* const minutes[] = {"minute-1", "minute-2", "minute-3", "minute-4", "minute-5", "minute-6",
        "minute-7", "minute-8", "minute-9", "minute-10", "minute-11", "minute-12", "minute-13", "minute-14",
        "after-14-min"};   // every minute of a 15-minute trial (mmdiag keeps 24 phases)
    constexpr uint32_t kMinutes = sizeof minutes / sizeof *minutes;
    if (minute < kMinutes && millis() >= (minute + 1) * 60000u) mmdiag::phase(minutes[minute++]);
#endif
#if ORCON_HAP
    if (updsvc::updateBoot()) return;
    // Before every early return below: the management boot always ends, also when HAP cannot start.
    if (adminboot::active()) adminLoop();
    if (!resetChecked) resumeHapReset();
    if (resetBlocked) return;
    if (!(bootMask & hapBit)) return;
    if (hapRestartWanted.exchange(false) && !hapRunning) hapAttempted = false;   // provisioned in the management boot
    if (!hapAttempted && net::wifiConnected() && !updsvc::updateBoot()) {
        hapAttempted = true;
        metrics("before-hap");
        uint8_t binding[32];
#if ORCON_TRIAL_HAP && ORCON_TRIAL_ONLY && !ORCON_TRIAL_PASSIVE
        // The owner approved this trial by installing it: set up HomeKit in its own storage (plus the hapEnrollment nonce
        // in the owner namespace, which beta 2 does not read). No web mutation, no restart, no PRG step.
        if (!ownerstore::hapOwnerBinding(binding, false) && ownerstore::hapOwnerBinding(binding, true))
            orcon_hap::provisionLocal(binding);
#endif
        const char* failure = ownerstore::hapOwnerBinding(binding, false)
            ? orcon_hap::start(false, binding) : "owner-enrollment-required";
        hapRunning = failure == nullptr;
        hapState = failure ? failure : "ready";
        metrics(hapRunning ? "hap-ready" : failure);
    }
    if (!hapRunning) return;
#if ORCON_TRIAL_HAP && ORCON_TRIAL_ONLY && !ORCON_TRIAL_PASSIVE
    {   // trial: the code on the OLED while no controller is paired (120 s windows; the trial lasts 300 s)
        static bool paired = false;
        orcon_hap::Controller one[1];
        if (!paired && orcon_hap::listControllers(one, 1) > 0) { paired = true; metrics("hap-paired"); }
        if (!paired && !pairShown && !pairPending && !orcon_hap::pairWindowOpen()) {
            pairPending = true; pairRequestedAt = millis();
            confirmHapPairing();
            if (pairShown) metrics("hap-window-open");
        }
    }
#endif
    if (pairPending && (millis() - pairRequestedAt >= confirmWindowMs || !net::wifiConnected())) closeWindow();
    if (pairShown && (!orcon_hap::pairWindowOpen() || !net::wifiConnected())) closeWindow();
    if (net::apMode()) {
        orcon_hap::stop();
        hapRunning = false;
        hapState = "stopped-for-setup-ap";
        metrics(hapState);
        return;
    }
    const uint8_t observed = unitIndex();
    orcon_hap::mirror(observed);
    uint8_t target = 0;
    switch (selection.step(orcon_hap::takeRequests(), millis(), observed, target)) {
    case Selection::Outcome::Wait: break;
    case Selection::Outcome::Conflict: ++conflicts; break;
    case Selection::Outcome::Duplicate: ++duplicates; break;
    case Selection::Outcome::Admit: {
        constexpr const char* keys[] = {"1", "2", "3", "auto", "away"};
        const char* error;
        uint32_t hold;
        ++admissions;
        admission = setupweb::homekitControl(keys[target], error, hold);
        if (admissions == 1) metrics("hap-first-admission");
        break;
    }
    }
#endif
}
}
