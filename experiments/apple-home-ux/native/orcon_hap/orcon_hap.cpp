#include "orcon_hap.h"
#include "pair_window.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <mutex>

#include <esp_heap_caps.h>
#include <esp_mac.h>
#include <esp_partition.h>
#include <esp_random.h>
#include <esp_rom_crc.h>
#include <esp_timer.h>
#include <mbedtls/platform_util.h>
#include <mdns.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

extern "C" {
#include <hap.h>
#include <hap_apple_chars.h>
#include <hap_apple_servs.h>
#include <hap_platform_httpd.h>
}
extern "C" bool orcon_hap_derive_verifier(const char code[11], const uint8_t salt[16], uint8_t output[384]);
#include "orcon_matter_wipe.h"

// The Orcon network layer owns the shared IDF mDNS responder. The SDK's service
// start/stop still adds/removes _hap._tcp on that responder.
extern "C" int __wrap_hap_mdns_init() { return HAP_SUCCESS; }
extern "C" int __wrap_hap_mdns_deinit() { return HAP_SUCCESS; }
// openRegion() already initialized this flash range. The SDK's default
// initializer can erase a full partition, which a probe must never do.
extern "C" int __wrap_hap_platform_keystore_init_partition(const char* name, bool) {
    return strcmp(name, "hapkvs") == 0 ? HAP_SUCCESS : HAP_FAIL;
}

namespace orcon_hap {
namespace {
constexpr char partition[] = "hapkvs";
constexpr char storage[] = "orcon-hap";
constexpr uint32_t matterSize = orcon_matter::kMatterNvsSize;
constexpr uint32_t hapSize = 0xc000;
constexpr uint32_t sentinelSize = 0x2000;
constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
static_assert(pairingWindowMs == PairWindow::durationMs);
std::mutex pairMutex;
PairWindow pairWindow;
esp_err_t (*sdkPairSetup)(httpd_req_t*) = nullptr;
char localCode[11]{};
char setupId[5]{};
bool running = false, inFixture = false;
struct BoundSetup {
    Setup setup;
    uint8_t owner[32];
};
constexpr const char* names[] = {"Stand 1", "Stand 2", "Stand 3", "Auto", "Afwezig"};
constexpr const char* nameKeys[] = {"stand1", "stand2", "stand3", "auto", "away"};
struct Outlet {   // one stand button: a HomeKit Switch service (an Outlet before beta 3; inUse stays null)
    unsigned index;
    hap_char_t* on;
    hap_char_t* inUse;
    hap_char_t* name;
};
Outlet outlets[5]{};
esp_partition_t region{};
bool storageOpen = false;
std::atomic<unsigned> requests{0}, connections{0}, pairStarted{0}, pairAborted{0}, pairHeap{0};
std::atomic<unsigned> active{255};

bool namespaceAllowed(const char* name) {
    return !strcmp(name, storage) || !strcmp(name, "hap_main") || !strcmp(name, "hap_ctrl");
}

bool locateRegion(esp_partition_t& out) {
    const esp_partition_t* sp = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, nullptr);
    if (!sp || sp->encrypted || sp->address != 0x670000 || sp->size < matterSize + hapSize + sentinelSize) return false;
    out = *sp;
    out.address += matterSize;
    out.size = hapSize;
    out.subtype = ESP_PARTITION_SUBTYPE_DATA_NVS;
    strcpy(out.label, partition);
    return true;
}

esp_err_t checkRegion(const esp_partition_t& candidate) {
    orcon_matter::RegionCheck check;
    std::unique_ptr<uint8_t[]> page(new (std::nothrow) uint8_t[orcon_matter::kNvsPageSize]);
    if (!page) return ESP_ERR_NO_MEM;
    for (uint32_t offset = 0; offset < hapSize; offset += orcon_matter::kNvsPageSize) {
        const esp_err_t error = esp_partition_read(&candidate, offset, page.get(), orcon_matter::kNvsPageSize);
        if (error != ESP_OK) return error;
        check.addPage(page.get(), esp_rom_crc32_le, namespaceAllowed);
    }
    return check.ok() && !check.unknown ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t openRegion() {
    if (storageOpen) return ESP_OK;
    if (!locateRegion(region)) return ESP_ERR_INVALID_STATE;
    const esp_err_t checked = checkRegion(region);
    if (checked != ESP_OK) return checked;
    const esp_err_t error = nvs_flash_init_partition_ptr(&region);
    storageOpen = error == ESP_OK;
    return error;
}

uint32_t pairClock() { return uint32_t(esp_timer_get_time() / 1000); }

esp_err_t gatedPairSetup(httpd_req_t* request) {
    std::lock_guard<std::mutex> lock(pairMutex);
    // HTTPD task: connection tokens are exact here (hap-sdk.patch).
    const int fd = httpd_req_to_sockfd(request);
    const uint32_t connection = hap_platform_httpd_conn_token(fd);
    const int previous = hap_platform_httpd_conn_fd(pairWindow.connection());
    const bool continuing = httpd_sess_get_ctx(request->handle, fd) != nullptr;
    const bool other = previous >= 0 && previous != fd && httpd_sess_get_ctx(request->handle, previous);
    if (hap_get_paired_controller_count() || !pairWindow.permit(pairClock(), connection, continuing, other)) {
        httpd_resp_set_status(request, "503 Service Unavailable");
        httpd_resp_send(request, nullptr, 0);
        // Drop only an unfinished unpaired exchange. Pair Verify and all
        // authenticated characteristics and Pairings use the SDK unchanged.
        return ESP_FAIL;
    }
    return sdkPairSetup(request);
}

bool generateVerifier(Setup& setup, char code[11]) {
    // Sample 10^8 uniformly. HAP reserves repetitive and ascending/descending codes.
    uint32_t number;
    char digits[9];
    for (;;) {
        do { number = esp_random(); } while (number >= 4200000000U);
        number %= 100000000;
        snprintf(digits, sizeof(digits), "%08u", unsigned(number));
        if (strspn(digits, digits + 7) != 8 && number != 12345678 && number != 87654321) break;
    }
    snprintf(code, 11, "%.3s-%.2s-%.3s", digits, digits + 3, digits + 5);
    esp_fill_random(setup.salt, sizeof(setup.salt));
    const bool ok = orcon_hap_derive_verifier(code, setup.salt, setup.verifier);
    mbedtls_platform_zeroize(digits, sizeof(digits));
    if (!ok) mbedtls_platform_zeroize(code, 11);
    return ok;
}

esp_err_t saveName(unsigned index, const char* name) {
    nvs_handle_t handle;
    esp_err_t result = nvs_open_from_partition(partition, storage, NVS_READWRITE, &handle);
    if (result != ESP_OK) return result;
    result = nvs_set_str(handle, nameKeys[index], name);
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    return result;
}

int write(hap_write_data_t* entries, int count, void* context, void* request) {
    auto& outlet = *static_cast<Outlet*>(context);
    int result = HAP_SUCCESS;
    for (int i = 0; i < count; ++i) {
        auto& entry = entries[i];
        hap_status_t status = HAP_STATUS_RES_ABSENT;
        if (entry.hc == outlet.on) {
            if (entry.val.b) requests.fetch_or(1u << outlet.index);
            status = entry.val.b || active.load() != outlet.index ? HAP_STATUS_SUCCESS : HAP_STATUS_VAL_INVALID;
        } else if (entry.hc == outlet.name) {
            status = HAP_STATUS_NO_PRIVILEGE;
            if (hap_is_req_admin(request)) {
                status = HAP_STATUS_VAL_INVALID;
                if (entry.val.s && strnlen(entry.val.s, 65) <= 64) {
                    char previous[65]{};
                    const auto* stored = hap_char_get_val(entry.hc);
                    if (stored && stored->s) strlcpy(previous, stored->s, sizeof(previous));
                    if (hap_char_update_val(entry.hc, &entry.val) == HAP_SUCCESS) {
                        status = HAP_STATUS_SUCCESS;
                        if (saveName(outlet.index, entry.val.s) != ESP_OK) {
                            hap_val_t restore{};
                            restore.s = previous;
                            hap_char_update_val(entry.hc, &restore);
                            status = HAP_STATUS_COMM_ERR;
                        }
                    }
                }
            }
        }
        *entry.status = status;
        if (status != HAP_STATUS_SUCCESS) result = HAP_FAIL;
    }
    return result;
}

void event(hap_event_t kind, void*) {
    if (kind == HAP_EVENT_CTRL_CONNECTED) ++connections;
    if (kind == HAP_EVENT_CTRL_DISCONNECTED) {
        unsigned count = connections.load();
        while (count && !connections.compare_exchange_weak(count, count - 1)) {}
    }
    if (kind == HAP_EVENT_PAIRING_STARTED) {
        ++pairStarted;
        pairHeap.store(heap_caps_get_free_size(caps));
    }
    if (kind == HAP_EVENT_PAIRING_ABORTED) ++pairAborted;
}

bool addOutlets(hap_acc_t* accessory, nvs_handle_t handle) {
    for (unsigned index = 0; index < 5; ++index) {
        hap_serv_t* service = hap_serv_switch_create(false);   // shown as a switch in Woning (owner, 12-14)
        if (!service) return false;
        char saved[65]{};
        size_t length = sizeof(saved);
        const char* name = nvs_get_str(handle, nameKeys[index], saved, &length) == ESP_OK ? saved : names[index];
        hap_char_t* fixed = hap_char_name_create(const_cast<char*>(names[index]));
        hap_char_t* configured = hap_char_string_create(const_cast<char*>("E3"),
            HAP_CHAR_PERM_PR | HAP_CHAR_PERM_PW | HAP_CHAR_PERM_EV, const_cast<char*>(name));
        if (!fixed || !configured || hap_serv_add_char(service, fixed) != HAP_SUCCESS ||
            hap_serv_add_char(service, configured) != HAP_SUCCESS) return false;
        auto& outlet = outlets[index];
        outlet = {index, hap_serv_get_char_by_uuid(service, HAP_CHAR_UUID_ON), nullptr, configured};
        if (!outlet.on) return false;
        hap_serv_set_priv(service, &outlet);
        hap_serv_set_write_cb(service, write);
        if (hap_acc_add_serv(accessory, service) != HAP_SUCCESS) return false;
    }
    return true;
}
}

extern "C" esp_err_t __real_httpd_register_uri_handler(httpd_handle_t http, const httpd_uri_t* uri);
extern "C" esp_err_t __wrap_httpd_register_uri_handler(httpd_handle_t http, const httpd_uri_t* uri) {
    if (!uri || uri->method != HTTP_POST || strcmp(uri->uri, "/pair-setup") != 0)
        return __real_httpd_register_uri_handler(http, uri);
    sdkPairSetup = uri->handler;
    httpd_uri_t protectedUri = *uri;
    protectedUri.handler = gatedPairSetup;
    return __real_httpd_register_uri_handler(http, &protectedUri);
}

esp_err_t checkResetRegion() {
    esp_partition_t candidate{};
    return locateRegion(candidate) ? checkRegion(candidate) : ESP_ERR_INVALID_STATE;
}

esp_err_t eraseResetRegion() {
    if (running || storageOpen) return ESP_ERR_INVALID_STATE;
    esp_partition_t candidate{};
    if (!locateRegion(candidate)) return ESP_ERR_INVALID_STATE;
    return esp_partition_erase_range(&candidate, 0, candidate.size);
}

esp_err_t provisionLocal(const uint8_t ownerBinding[32]) {
    Setup setup{};
    constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (unsigned i = 0; i < 4; ++i) setup.id[i] = alphabet[esp_random() % (sizeof(alphabet) - 1)];
    char code[11]{};
    const bool generated = generateVerifier(setup, code);
    mbedtls_platform_zeroize(code, sizeof(code));
    const esp_err_t result = generated ? storeSetup(setup, ownerBinding) : ESP_FAIL;
    mbedtls_platform_zeroize(&setup, sizeof(setup));
    return result;
}

esp_err_t storeSetup(const Setup& setup, const uint8_t* ownerBinding) {
    esp_err_t result = openRegion();
    if (result != ESP_OK) return result;
    nvs_handle_t handle;
    result = nvs_open_from_partition(partition, storage, NVS_READWRITE, &handle);
    if (result != ESP_OK) return result;
    size_t bytes = 0;
    result = nvs_get_blob(handle, "setup", nullptr, &bytes);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        if (ownerBinding) {
            BoundSetup record{setup, {}};
            memcpy(record.owner, ownerBinding, sizeof(record.owner));
            result = nvs_set_blob(handle, "setup", &record, sizeof(record));
        } else {
            // Disposable Ethernet fixture only. Firmware requires its owner binding.
            result = nvs_set_blob(handle, "setup", &setup, sizeof(setup));
        }
        if (result == ESP_OK) result = nvs_commit(handle);
    } else if (result == ESP_OK) result = ESP_ERR_INVALID_STATE;
    nvs_close(handle);
    return result;
}

const char* start(bool virtualEthernet, const uint8_t* ownerBinding) {
    if (!virtualEthernet && !ownerBinding) return "owner-required";
    if (openRegion() != ESP_OK) return "storage";
    nvs_handle_t handle;
    if (nvs_open_from_partition(partition, storage, NVS_READONLY, &handle) != ESP_OK) return "setup-required";
    BoundSetup record{};
    size_t bytes = ownerBinding ? sizeof(record) : sizeof(record.setup);
    const size_t expected = bytes;
    if (nvs_get_blob(handle, "setup", &record, &bytes) != ESP_OK || bytes != expected ||
        (ownerBinding && memcmp(record.owner, ownerBinding, sizeof(record.owner)) != 0)) {
        nvs_close(handle);
        return "setup-or-owner-mismatch";
    }
    Setup& setup = record.setup;
    hap_acc_cfg_t config{};
    config.name = const_cast<char*>("Orcon ventilator");
    config.manufacturer = const_cast<char*>("Orcon");
    config.model = const_cast<char*>("15RF controller");
    // 0.0.2: the stand buttons became switches. A new revision makes the SDK raise the configuration number once
    // (hap_check_fw_version), so Woning reads the changed accessory again; the pairing stays.
    config.fw_rev = const_cast<char*>("0.0.2");
    config.pv = const_cast<char*>("1.1.0");
    config.cid = HAP_CID_SWITCH;

    hap_set_debug_level(HAP_DEBUG_LEVEL_ERR);
    if (hap_init(virtualEthernet ? HAP_TRANSPORT_ETHERNET : HAP_TRANSPORT_WIFI) != HAP_SUCCESS) { nvs_close(handle); return "init"; }
    inFixture = virtualEthernet;
    if (!virtualEthernet && !hap_get_paired_controller_count() && !generateVerifier(setup, localCode)) {
        nvs_close(handle);
        return "setup-crypto";
    }
    uint8_t mac[6];
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) { nvs_close(handle); return "identity"; }
    char serial[13];
    snprintf(serial, sizeof(serial), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    config.serial_num = serial;
    hap_acc_t* accessory = hap_acc_create(&config);
    const bool services = accessory && addOutlets(accessory, handle);
    nvs_close(handle);
    if (!services) {
        if (accessory) hap_acc_delete(accessory);
        return "model";
    }
    hap_add_accessory(accessory);
    hap_setup_info_t verifier{};
    memcpy(verifier.salt, setup.salt, sizeof(verifier.salt));
    memcpy(verifier.verifier, setup.verifier, sizeof(verifier.verifier));
    const bool setupOk = hap_set_setup_id(setup.id) == HAP_SUCCESS && hap_set_setup_info(&verifier) == HAP_SUCCESS;
    memcpy(setupId, setup.id, sizeof(setupId));
    mbedtls_platform_zeroize(&record, sizeof(record));
    mbedtls_platform_zeroize(&verifier, sizeof(verifier));
    if (!setupOk) return "setup";
    hap_register_event_handler(event);
    if (hap_start() == HAP_SUCCESS) {
        running = true;
        if (!hap_get_paired_controller_count()) mdns_service_remove("_hap", "_tcp");
        return nullptr;
    }
    // SDK hap_stop() is a no-op until hap_start() has finished. Close a
    // partially started listener and detach only our advertisement on failure.
    if (auto* http = hap_platform_httpd_get_handle()) hap_platform_httpd_stop(http);
    mdns_service_remove("_hap", "_tcp");
    return "start";
}

namespace {
// One pairing administration call, run in HAP's HTTPD task. The caller waits a bounded time; a call
// it gave up on is freed by the work itself when it finally runs, so neither side touches freed memory.
struct AdminCall {
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    std::atomic<int> state{0};   // 0 waiting, 1 finished, 2 abandoned by the caller
    enum Kind : uint8_t { List, Remove, Verifier } kind = List;
    int result = -1;
    int max = 0;
    char id[64]{};
    hap_paired_controller_t list[16]{};
    hap_setup_info_t verifier{};
};
void finish(AdminCall* call) {
    if (call->done) vSemaphoreDelete(call->done);
    delete call;
}
void adminWork(void* arg) {
    auto* call = static_cast<AdminCall*>(arg);
    switch (call->kind) {
    case AdminCall::List: call->result = hap_get_paired_controllers(call->list, call->max); break;
    case AdminCall::Remove: call->result = hap_remove_paired_controller(call->id) == HAP_SUCCESS; break;
    // Pair Setup keeps pointers into the current setup info, so it is only replaced in this task.
    case AdminCall::Verifier: call->result = hap_set_setup_info(&call->verifier) == HAP_SUCCESS; break;
    }
    mbedtls_platform_zeroize(&call->verifier, sizeof(call->verifier));
    int waiting = 0;
    if (call->state.compare_exchange_strong(waiting, 1)) xSemaphoreGive(call->done);
    else finish(call);
}
// true: finished, and the caller now owns and finishes the call.
bool runAdmin(AdminCall* call) {
    auto* http = hap_platform_httpd_get_handle();
    if (!call->done || !running || !http || httpd_queue_work(*http, adminWork, call) != ESP_OK) {
        finish(call);
        return false;
    }
    if (xSemaphoreTake(call->done, pdMS_TO_TICKS(5000)) == pdTRUE) return true;
    int waiting = 0;
    // shortcut: a call abandoned while HAP stops never runs and leaks its 1.1 KB; only on leaving the management boot.
    if (call->state.compare_exchange_strong(waiting, 2)) return false;
    xSemaphoreTake(call->done, portMAX_DELAY);   // it finished between the timeout and the exchange
    return true;
}
}

// Firmware: every pairing window gets a new setup code and SRP verifier, generated here and installed in
// HAP's HTTPD task (also after the last pairing was removed in this boot). Before the window opens, so
// no Pair Setup can be using the previous one; outside pairMutex, which that task's Pair Setup gate takes.
bool freshVerifier() {
    if (inFixture) return true;   // the disposable fixture keeps its build-time code
    Setup setup{};
    char code[11]{};
    auto* call = new (std::nothrow) AdminCall;
    bool ok = call && generateVerifier(setup, code);
    if (ok) {
        call->kind = AdminCall::Verifier;
        memcpy(call->verifier.salt, setup.salt, sizeof(call->verifier.salt));
        memcpy(call->verifier.verifier, setup.verifier, sizeof(call->verifier.verifier));
        ok = runAdmin(call);
        call = ok ? call : nullptr;   // runAdmin finished or released it
        ok = ok && call->result == 1;
        if (call) finish(call);
    } else if (call) finish(call);
    if (ok) {
        std::lock_guard<std::mutex> lock(pairMutex);
        memcpy(localCode, code, sizeof(localCode));
    }
    mbedtls_platform_zeroize(&setup, sizeof(setup));
    mbedtls_platform_zeroize(code, sizeof(code));
    return ok;
}

bool openPairWindow(char displayCode[11]) {
    // One window request at a time (PRG in the loop task, the HTTPS admin task): otherwise both pass the first check,
    // and one can install its verifier after the other already published its code (Codex review 06-12).
    static std::mutex windowMutex;
    std::lock_guard<std::mutex> one(windowMutex);
    if (!running || hap_get_paired_controller_count() || pairWindowOpen() || !freshVerifier()) return false;
    std::lock_guard<std::mutex> lock(pairMutex);
    if (!running || hap_get_paired_controller_count() || (!inFixture && !localCode[0])) return false;
    const uint32_t previous = pairWindow.connection();
    if (!pairWindow.open(pairClock())) return false;
    // Closes only that connection, and only while it is still open (hap-sdk.patch).
    if (previous) hap_platform_httpd_close_conn(previous);
    if (displayCode) memcpy(displayCode, localCode, sizeof(localCode));
    hap_pair_setup_re_enable();
    return true;
}

bool setupPayload(const char code[11], char* out, size_t capacity) {
    if (!running || !setupId[0] || strnlen(code, 11) != 10) return false;
    char codeCopy[11], idCopy[5];
    memcpy(codeCopy, code, sizeof(codeCopy));
    memcpy(idCopy, setupId, sizeof(idCopy));
    char* payload = esp_hap_get_setup_payload(codeCopy, idCopy, false, HAP_CID_SWITCH);
    mbedtls_platform_zeroize(codeCopy, sizeof(codeCopy));
    const bool ok = payload && strlcpy(out, payload, capacity) < capacity;
    free(payload);
    return ok;
}

void setFixtureCode(const char code[11]) {
    if (inFixture) memcpy(localCode, code, sizeof(localCode));
}

void closePairWindow() {
    std::lock_guard<std::mutex> lock(pairMutex);
    const uint32_t connection = pairWindow.close();
    if (!running || hap_get_paired_controller_count()) return;
    if (connection) hap_platform_httpd_close_conn(connection);
    mdns_service_remove("_hap", "_tcp");
}

bool pairWindowOpen() {
    std::lock_guard<std::mutex> lock(pairMutex);
    return running && !hap_get_paired_controller_count() && pairWindow.active(pairClock());
}

void stop() {
    closePairWindow();
    hap_stop();
    running = false;
    mbedtls_platform_zeroize(localCode, sizeof(localCode));
    requests.store(0);
    connections.store(0);
}

uint8_t takeRequests() { return static_cast<uint8_t>(requests.exchange(0)); }
unsigned connectionsNow() { return connections.load(); }

// Bonjour shows the accessory only while it is paired or its pairing window is open (hap-sdk.patch
// re-adds the service when the window opens). Loop task, at most once a second.
void syncAdvertisement() {
    static uint32_t last;
    const uint32_t now = pairClock();
    if (!running || now - last < 1000) return;
    last = now;
    bool hide;
    {
        std::lock_guard<std::mutex> lock(pairMutex);
        hide = !hap_get_paired_controller_count() && !pairWindow.active(now);
    }
    if (hide && mdns_service_exists("_hap", "_tcp", nullptr)) mdns_service_remove("_hap", "_tcp");
}

void mirror(uint8_t index) {
    syncAdvertisement();
    if (active.exchange(index) == index) return;
    auto report = [](Outlet& outlet, bool on) {
        hap_val_t value{};
        value.b = on;
        hap_char_update_val(outlet.on, &value);
        if (outlet.inUse) hap_char_update_val(outlet.inUse, &value);
    };
    for (auto& outlet : outlets) if (outlet.index != index) report(outlet, false);
    if (index < 5) report(outlets[index], true);
}

int listControllers(Controller* out, int max) {
    auto* call = new (std::nothrow) AdminCall;
    if (!call) return -1;
    call->max = max < 16 ? max : 16;
    if (!runAdmin(call)) return -1;
    const int count = call->result;
    for (int i = 0; i < count; ++i) {
        strlcpy(out[i].id, call->list[i].id, sizeof(out[i].id));
        out[i].admin = call->list[i].admin;
    }
    finish(call);
    return count;
}

bool removeController(const char* id) {
    if (!id || !*id || strlen(id) >= 64) return false;
    auto* call = new (std::nothrow) AdminCall;
    if (!call) return false;
    call->kind = AdminCall::Remove;
    strlcpy(call->id, id, sizeof(call->id));
    if (!runAdmin(call)) return false;
    const bool removed = call->result == 1;
    finish(call);
    return removed;
}

void diagnostics(char* out, size_t capacity) {
    auto stack = [](const char* name) {
        const auto task = xTaskGetHandle(name);
        return task ? unsigned(uxTaskGetStackHighWaterMark(task)) : 0u;
    };
    snprintf(out, capacity, "\"hap_pairs\":%d,\"hap_connections\":%u,\"hap_pair_started\":%u,"
        "\"hap_pair_aborted\":%u,\"hap_pair_entry_heap\":%u,\"hap_loop_stack\":%u,\"hap_http_stack\":%u,"
        "\"hap_close_queue_failures\":%u",
        hap_get_paired_controller_count(), connections.load(), pairStarted.load(), pairAborted.load(), pairHeap.load(),
        stack("hap-loop"), stack("httpd"), unsigned(hap_platform_httpd_close_failures()));
}
}
