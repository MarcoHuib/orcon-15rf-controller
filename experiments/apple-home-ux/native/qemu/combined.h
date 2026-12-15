// Included by the existing Matter fixture to reuse Orcon admission, the fake
// unit, its Ethernet IPv6 startup and the exact native component entry points.
#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <driver/uart.h>
#include <esp_http_client.h>
#include <lwip/sockets.h>
#include <lwip/tcpip.h>
#include <lwip/priv/tcp_priv.h>
#include <mdns.h>
#include <sys/time.h>
#if CONFIG_HEAP_USE_HOOKS
#include <esp_memory_utils.h>
#endif

#include "orcon_hap.h"
#include "mdns_host.h"
#include <hap_platform_httpd.h>
#include "../selection.h"
#include "qemu_verifier.h"
#include "../../../../src/ota_prefix.h"
extern "C" bool orcon_hap_derive_verifier(const char code[11], const uint8_t salt[16], uint8_t output[384]);
#include "admin_fixture.h"
#if ORCON_MMDIAG
#include "mmdiag.h"
#endif

// The Matter library's normal boot hook uses this gate before telemetry.
namespace integration_probe {
static bool matterAtBoot;
// Matter stays off in the management boot: requested through RTC memory (adminboot) or forced by mask 8.
// Mask 8 is the fixture's stand-in for that one-shot request: consumed at boot (rewritten to 9), so a
// restart, crash or power cut afterwards starts normally, as on hardware.
static bool managementBoot() {
    static int8_t forced = -1;
    if (forced < 0) {
        forced = scenario() == '8';
        const auto* sp = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, nullptr);
        const uint8_t normal = '9';
        if (forced && sp && esp_partition_erase_range(sp, 0x80000, 4096) == ESP_OK) esp_partition_write(sp, 0x80000, &normal, 1);
    }
    return adminboot::active() || forced;
}
void earlyBegin() { const char mask = scenario(); matterAtBoot = (mask == '1' || mask == '3' || mask == '9' || mask == 'M') && !managementBoot(); }
bool matterEnabled() { return matterAtBoot; }
}

static bool combinedFixture;
static unsigned combinedMask;
static unsigned combinedCommits;
static uint32_t combinedAckAt;
static integration_probe::Selection combinedSelection;
static std::atomic<bool> tlsRunning{false};
static std::unique_ptr<WebServer> soakWeb;
static unsigned webServed;
static uint32_t loopMax;
static bool adminRunning;
// Without the extended heap monitor (M2) a failed allocation still leaves a trace (same as the firmware).
static std::atomic<unsigned> allocFailures{0}, allocLastSize{0};
static bool allocHook;   // the failure hook is in place (Codex R3-09)
static void allocFailed(size_t size, uint32_t, const char*) {
    ++allocFailures;
    allocLastSize = unsigned(size);
}
static uint32_t adminClock;    // fixture: 'j' moves the management boot's clock one minute forward
static uint32_t adminLinkDown; // fixture: 'l' toggles a simulated lost network connection

#if CONFIG_HEAP_USE_HOOKS
// Measurement build only (qemu/attribution.defaults): the task that allocated when the internal
// heap reached its lowest point, overall and per task. Changes timing slightly; never in firmware.
namespace attribution {
struct Low { char task[configMAX_TASK_NAME_LEN]; unsigned free, size; };
portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
Low overall{"", UINT32_MAX, 0}, perTask[16];
unsigned tasks;
void reset() {
    taskENTER_CRITICAL(&lock);
    overall = {"", UINT32_MAX, 0};
    tasks = 0;
    taskEXIT_CRITICAL(&lock);
}
void print() {
    Low copy[16], low;
    taskENTER_CRITICAL(&lock);
    const unsigned count = tasks;
    memcpy(copy, perTask, sizeof(copy));
    low = overall;
    taskEXIT_CRITICAL(&lock);
    printf("COMBINED lows overall=%u@%s:%u", low.free, low.task, low.size);
    for (unsigned i = 0; i < count; ++i) printf(" %s=%u:%u", copy[i].task, copy[i].free, copy[i].size);
    puts("");
}
}
extern "C" void esp_heap_trace_alloc_hook(void* ptr, size_t size, uint32_t) {
    if (!ptr || !esp_ptr_internal(ptr) || xPortInIsrContext() ||
        xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) return;
    const unsigned free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const char* name = pcTaskGetName(nullptr);
    using namespace attribution;
    taskENTER_CRITICAL(&lock);
    if (free < overall.free) {
        overall.free = free;
        overall.size = size;
        strlcpy(overall.task, name, sizeof(overall.task));
    }
    unsigned i = 0;
    while (i < tasks && strcmp(perTask[i].task, name)) ++i;
    if (i == tasks && tasks < 16) {
        strlcpy(perTask[tasks].task, name, sizeof(perTask[0].task));
        perTask[tasks++].free = UINT32_MAX;
    }
    if (i < tasks && free < perTask[i].free) {
        perTask[i].free = free;
        perTask[i].size = size;
    }
    taskEXIT_CRITICAL(&lock);
}
#endif

// Fixture only, for the deterministic post-removal test: hold the HAP server's queued HTTPD work
// (deferred session closes, notifications) until the test releases it, so the test decides whether a
// closed connection's session slot and socket number are reused before a deferred close runs.
// Released items run in their original order. Without 'q' every call passes straight through.
extern "C" esp_err_t __real_httpd_queue_work(httpd_handle_t, httpd_work_fn_t, void*);
namespace hold {
struct Item { httpd_work_fn_t fn; void* arg; };
std::atomic<bool> active{false};
std::atomic<int> failNext{0};   // 'f': the next HAP work item fails to queue, like a full control socket
portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
Item items[16];
unsigned count;
void release() {
    Item copy[16];
    taskENTER_CRITICAL(&lock);
    active = false;
    const unsigned n = count;
    memcpy(copy, items, sizeof(copy));
    count = 0;
    taskEXIT_CRITICAL(&lock);
    auto* server = hap_platform_httpd_get_handle();
    for (unsigned i = 0; i < n && server; ++i) __real_httpd_queue_work(*server, copy[i].fn, copy[i].arg);
    printf("COMBINED hold released=%u\n", n);
}
}
extern "C" esp_err_t __wrap_httpd_queue_work(httpd_handle_t handle, httpd_work_fn_t fn, void* arg) {
    auto* server = hap_platform_httpd_get_handle();
    if (server && handle == *server && hold::failNext.load() > 0) {
        --hold::failNext;
        return ESP_FAIL;
    }
    if (hold::active && server && handle == *server) {
        taskENTER_CRITICAL(&hold::lock);
        const bool kept = hold::active && hold::count < 16;
        if (kept) hold::items[hold::count++] = {fn, arg};
        taskEXIT_CRITICAL(&hold::lock);
        if (kept) return ESP_OK;
    }
    return __real_httpd_queue_work(handle, fn, arg);
}

// Observation only: lwIP's own view of the fixture's TCP ports, read under the core lock.
// unread = bytes lwIP holds that the application has not consumed yet.
static void tcpStates(bool detail) {
    unsigned listen = 0, pending = 0, tw = 0, total = 0, web[11]{}, hap[11]{}, unread = 0;
    LOCK_TCPIP_CORE();
    for (auto* l = tcp_listen_pcbs.listen_pcbs; l; l = l->next)
        if (l->local_port == 8080) { listen = l->backlog; pending = l->accepts_pending; }
    for (auto* list : {tcp_active_pcbs, tcp_tw_pcbs}) {
        for (auto* p = list; p; p = p->next) {
            ++total;
            if (p->state == TIME_WAIT) ++tw;
            if (p->local_port == 8080) {
                ++web[p->state];
                unread += TCP_WND - p->rcv_wnd;
                if (detail) printf("COMBINED pcb web remote=%u state=%u unread=%u sndq=%u\n", p->remote_port,
                                   unsigned(p->state), unsigned(TCP_WND - p->rcv_wnd), unsigned(p->snd_queuelen));
            }
            if (p->local_port == 51826) {
                ++hap[p->state];
                if (detail) printf("COMBINED pcb hap remote=%u state=%u unread=%u sndq=%u\n", p->remote_port,
                                   unsigned(p->state), unsigned(TCP_WND - p->rcv_wnd), unsigned(p->snd_queuelen));
            }
        }
    }
    UNLOCK_TCPIP_CORE();
    // lwIP states: 3 SYN_RCVD, 4 ESTABLISHED, 5/6 FIN_WAIT, 7 CLOSE_WAIT, 8 CLOSING, 9 LAST_ACK, 10 TIME_WAIT.
    printf("COMBINED tcp pcbs=%u tw=%u web_backlog=%u web_pending=%u web_syn=%u web_est=%u web_closewait=%u "
           "web_closing=%u web_tw=%u web_unread=%u hap_est=%u hap_closewait=%u served=%u loopmax=%u\n",
           total, tw, listen, pending, web[SYN_RCVD], web[ESTABLISHED], web[CLOSE_WAIT],
           web[FIN_WAIT_1] + web[FIN_WAIT_2] + web[CLOSING] + web[LAST_ACK], web[TIME_WAIT], unread,
           hap[ESTABLISHED], hap[CLOSE_WAIT], webServed, unsigned(loopMax));
}

static void combinedMetrics(const char* phase) {
#if ORCON_MMDIAG
    if (!strcmp(phase, "hap-ready") || !strcmp(phase, "ready")) mmdiag::phase(phase);   // the fixture's own steps
#endif
    constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    unsigned sockets = 0;
    for (int fd = LWIP_SOCKET_OFFSET; fd < LWIP_SOCKET_OFFSET + CONFIG_LWIP_MAX_SOCKETS; ++fd) {
        int type;
        socklen_t len = sizeof(type);
        if (lwip_getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) == 0) ++sockets;
    }
    multi_heap_info_t info;
    heap_caps_get_info(&info, caps);
    printf("COMBINED %s mask=%u internal=%u minimum=%u largest=%u sockets=%u tasks=%u commits=%u unit=%u "
           "blocks=%u free_blocks=%u alloc_failures=%u alloc_last_failed=%u\n",
           phase, combinedMask, unsigned(heap_caps_get_free_size(caps)), unsigned(heap_caps_get_minimum_free_size(caps)),
           unsigned(heap_caps_get_largest_free_block(caps)), sockets, unsigned(uxTaskGetNumberOfTasks()),
           combinedCommits, unsigned(sim::unit), unsigned(info.allocated_blocks), unsigned(info.free_blocks),
           allocFailures.load(), allocLastSize.load());
    static TaskStatus_t tasks[32];
    const unsigned count = uxTaskGetSystemState(tasks, sizeof(tasks) / sizeof(tasks[0]), nullptr);
    printf("COMBINED stacks");
    for (unsigned i = 0; i < count; ++i)
        printf(" %s:%u", tasks[i].pcTaskName, unsigned(tasks[i].usStackHighWaterMark));
    puts("");
    if (combinedMask & 2) {
        char status[240];
        orcon_hap::diagnostics(status, sizeof(status));
        printf("COMBINED hap %s\n", status);
    }
    if (soakWeb) {
        tcpStates(false);
        loopMax = 0;
    }
}

#if ORCON_MMDIAG
// The byte after the boot mode (spiffs + 0x80001, written by boot_metrics.py --mmdiag-test): 'd' puts mmdiag's tables in
// DRAM, 'f' fails its setup halfway. Anything else (erased flash): normal.
static char mmdiagTest() {
    const esp_partition_t* sp = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, nullptr);
    uint8_t b = 0xFF;
    if (sp) esp_partition_read(sp, 0x80001, &b, 1);
    return b == 'd' || b == 'f' ? char(b) : 0;
}

// Every mmdiag page on the console, one line each ("MMDIAG <part> <from> <json>"), after the metrics line it follows:
// the boot modes without a web server get the same pages as /api/memory. The buffer exists only meanwhile.
static void mmdiagDump() {
    std::unique_ptr<char[]> buf(new (std::nothrow) char[3072]);
    if (!buf) { puts("MMDIAG end no-buffer"); return; }
    for (const char* part : {"", "phases", "lows", "events", "line"}) {
        unsigned from = 0, next = 0;
        do {
            const size_t n = mmdiag::format(part, from, buf.get(), 3072, allocFailures.load(), allocLastSize.load(), &next);
            printf("MMDIAG %s %u %.*s\n", *part ? part : "summary", from, int(n), n ? buf.get() : "{\"error\":\"size\"}");
            from = next;
        } while (next);
    }
    puts("MMDIAG end");
}
#endif

static void startCombined(unsigned mask) {
    combinedFixture = true;
    allocHook = heap_caps_register_failed_alloc_callback(allocFailed) == ESP_OK;   // first: the count covers all after it
#if ORCON_MMDIAG
    mmdiag::setAllocHook(allocHook);
    mmdiag::begin(mmdiagTest());
#endif
    startEthernet();
    ESP_ERROR_CHECK(esp_netif_dhcpc_stop(g_netif));
    esp_netif_ip_info_t ipv4{};
    IP4_ADDR(&ipv4.ip, 192, 0, 2, 2);
    IP4_ADDR(&ipv4.netmask, 255, 255, 255, 0);
    ESP_ERROR_CHECK(esp_netif_set_ip_info(g_netif, &ipv4));
    puts("COMBINED link-configured");
    for (unsigned i = 0; i < 250 && !g_ip6Up; ++i) delay(100);
    if (!g_ip6Up) { puts("COMBINED failed: link"); return; }

    unitReports(4);
    const bool management = integration_probe::managementBoot();
    if (management) mask = 2;   // HAP with HTTPS management; Matter stays off this boot only
    const bool webLoad = mask == 9 || mask == 10;   // 10 (boot mode M): Matter without HomeKit, with the web server
    if (mask == 9) mask = 3;
    if (mask == 10) mask = 1;
    if (mask == 6) {
        // The integration preferences request both. Maintenance suppresses
        // initialization for this boot without changing that request.
        puts("COMBINED maintenance requested=3 runtime=0");
        mask = 0;
    }
    if (mask == 7) {
        const auto result = orcon_hap::checkResetRegion();
        if (result != ESP_OK) {
            printf("COMBINED failed: reset classification %s\n", esp_err_to_name(result));
            return;
        }
        ESP_ERROR_CHECK(orcon_hap::eraseResetRegion());
        puts("COMBINED HAP reset finished");
        mask = 0;
    }
    if (mask == 4 || mask == 5) {
        const uint8_t differentOwner[32]{2};
        const uint8_t currentOwner[32]{1};
        const char* refused = orcon_hap::start(true, mask == 4 ? differentOwner : currentOwner);
        printf("COMBINED storage-rejected=%s\n", refused ? refused : "NO");
        mask = 0;
    }
    if (mask & 3) {   // the firmware registers its name before Matter or HAP in both profiles (net.cpp MDNS.begin)
        ESP_ERROR_CHECK(mdns_init());
        mdns_host::keep("orcon-combined-fixture");   // M3: stays resolvable when CHIP shares this responder
        ESP_ERROR_CHECK(mdns_hostname_set("orcon-combined-fixture"));
    }
    if (mask & 2) {
        const uint8_t owner[32]{1};
        const auto stored = orcon_hap::storeSetup(qemuSetup, owner);
        if (stored != ESP_OK && stored != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(stored);
        if (const char* error = orcon_hap::start(true, owner)) {
            printf("COMBINED failed: HAP %s\n", error);
            return;
        }
        combinedMask |= 2;
        orcon_hap::mirror(3);
        combinedMetrics("hap-ready");
    }
    if (management) {
        orcon_hap::setFixtureCode(qemuCode);
        constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
        const unsigned before = heap_caps_get_free_size(caps);
        const esp_err_t admin = admin_fixture::start();
        adminRunning = admin == ESP_OK;
        printf("COMBINED admin start=%s cost=%d\n", esp_err_to_name(admin), int(before) - int(heap_caps_get_free_size(caps)));
    }
    if (mask & 1) {
        ESP_ERROR_CHECK(orcon_matter::matterNvsBegin());
        auto state = mid::load();
        if (state == mid::State::Absent) ESP_ERROR_CHECK(mid::generate());
        if (mid::state() != mid::State::Valid) { puts("COMBINED failed: identity"); return; }
        ESP_ERROR_CHECK(orcon_matter::createModel());
        orcon_matter::probeStarting();
        orcon_matter::setCredentialProviders();
        ESP_ERROR_CHECK(esp_matter::start(orcon_matter::onChipEvent));
        orcon_matter::probeHandedOver();
        combinedMask |= 1;
    }
    for (unsigned i = 0; (mask & 1) && i < 3000 && !orcon_matter::matterReady(); ++i) delay(10);
    if (mask & 1) {
        Lock lock;
        if (chip::Server::GetInstance().GetFabricTable().FabricCount() == 0 &&
            chip::Server::GetInstance().GetCommissioningWindowManager().OpenBasicCommissioningWindow(
                chip::System::Clock::Seconds32(900), chip::CommissioningWindowAdvertisement::kDnssdOnly) != CHIP_NO_ERROR) {
            puts("COMBINED failed: window");
            return;
        }
    }
    if (!uart_is_driver_installed(UART_NUM_0))
        ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 256, 0, 0, nullptr, 0));
    if (webLoad) {
        soakWeb.reset(new WebServer(8080));
        soakWeb->on("/api/soak", HTTP_GET, [] {
            char body[128];
            ++webServed;
            snprintf(body, sizeof(body), "{\"unit\":%u,\"commits\":%u}", unsigned(sim::unit), combinedCommits);
            soakWeb->send(200, "application/json", body);
        });
        // Same shape and size class as the firmware's owner status route (/api/native-probe).
#if ORCON_MMDIAG
        soakWeb->on("/api/memory", HTTP_GET, [] {   // a static reply buffer, as the firmware's shared response buffer
            static char buf[3072];
            mmdiag::serve(*soakWeb, buf, sizeof buf, allocFailures.load(), allocLastSize.load());
        });
        // mmdiag's bounded writer with a body larger than TCP's send buffer (Codex R3-03): partial sends, EAGAIN up to
        // the 2 s deadline, a reset in the middle. Test only: the firmware's pages stay below 3,072 B.
        soakWeb->on("/api/memory-backpressure", HTTP_GET, [] {
            const size_t bytes = std::min<size_t>(std::max(0L, soakWeb->arg("bytes").toInt()), 65536);
            std::unique_ptr<char[]> body(new (std::nothrow) char[bytes + 16]);
            if (!body || bytes < 16) { soakWeb->send(400, "application/json", "{}"); return; }
            memcpy(body.get(), "{\"pad\":\"", 8);
            memset(body.get() + 8, 'x', bytes - 10);
            memcpy(body.get() + bytes - 2, "\"}", 2);
            const int64_t t0 = esp_timer_get_time();
            const bool ok = mmdiag::sendJson(*soakWeb, 200, body.get(), bytes);
            printf("COMBINED backpressure bytes=%u ok=%d ms=%u\n", unsigned(bytes), int(ok),
                   unsigned((esp_timer_get_time() - t0) / 1000));
        });
#endif
        soakWeb->on("/api/diag", HTTP_GET, [] {
            constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
            char hap[240];
            orcon_hap::diagnostics(hap, sizeof(hap));
            char body[620];
            snprintf(body, sizeof(body), "{\"unit\":%u,\"commits\":%u,\"internal\":%u,\"minimum\":%u,\"largest\":%u,"
                     "\"tasks\":%u,\"loop_stack_free\":%u,\"served\":%u,%s}", unsigned(sim::unit), combinedCommits,
                     unsigned(heap_caps_get_free_size(caps)), unsigned(heap_caps_get_minimum_free_size(caps)),
                     unsigned(heap_caps_get_largest_free_block(caps)), unsigned(uxTaskGetNumberOfTasks()),
                     unsigned(uxTaskGetStackHighWaterMark(nullptr)), ++webServed, hap);
            soakWeb->sendHeader("Cache-Control", "no-store");
            soakWeb->send(200, "application/json", body);
        });
        // Fixture stand-in for the firmware's owner-only POST /api/native-probe/admin-boot (session + CSRF).
        soakWeb->on("/api/admin-boot", HTTP_POST, [] {
            adminboot::request();
            soakWeb->send(202, "application/json", "{\"restart\":\"management\"}");
            puts("COMBINED admin requested");
            fflush(stdout);
            delay(300);
            esp_restart();
        });
        soakWeb->begin();
    }
    printf("COMBINED management=%d\n", management);
    // The wait above can expire: readiness is stated, never implied by the ready line (Codex R2-09).
    printf("COMBINED matter=%s\n", !(mask & 1) ? "off" : orcon_matter::matterReady() ? "ready" : "timeout");
    combinedMetrics("ready");
}

static void combinedTls(void* operation) {
    // Test-only sector, written by the runner. It contains the private CA's
    // public certificate and a test clock. There is no flash writer here.
    constexpr uint32_t offset = 0x81000;
    const auto* part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, nullptr);
    uint32_t epoch = 0;
    static char cert[2048];
    if (part && esp_partition_read(part, offset, &epoch, sizeof(epoch)) == ESP_OK &&
        esp_partition_read(part, offset + sizeof(epoch), cert, sizeof(cert)) == ESP_OK &&
        epoch > 1700000000 && memchr(cert, '\0', sizeof(cert))) {
        timeval clock{time_t(epoch), 0};
        settimeofday(&clock, nullptr);
        esp_http_client_config_t config{};
        const char mode = static_cast<char>(reinterpret_cast<uintptr_t>(operation));
        config.url = (mode == 'w' || mode == 'v' || mode == 'p') ? "https://192.0.2.1:8443/image" : mode == 'x' ? "https://192.0.2.1:8443/truncated" :
            mode == 'b' ? "https://192.0.2.1:8443/damaged" : "https://192.0.2.1:8443/";
        config.cert_pem = cert;
        config.buffer_size = 4096;
        config.timeout_ms = 15000;
        struct Transfer {
            unsigned bytes = 0;
            esp_ota_handle_t writer = 0;
            esp_err_t write = ESP_OK;
            otap::StagedPrefix prefix;
            mbedtls_sha256_context sha;
        } transfer;
        struct ImageInfo { uint32_t size; uint8_t digest[32]; } image{};
        const auto* bootBefore = esp_ota_get_boot_partition();
        const auto* inactive = esp_ota_get_next_update_partition(nullptr);
        const bool flash = mode != 't';
        esp_err_t flashed = ESP_OK;
        config.user_data = &transfer;
        config.event_handler = [](esp_http_client_event_t* ev) -> esp_err_t {
            auto& data = *static_cast<Transfer*>(ev->user_data);
            if (ev->event_id == HTTP_EVENT_ON_DATA) {
                if (data.writer && data.write == ESP_OK) {
                    const auto* payload = static_cast<const uint8_t*>(ev->data);
                    if (!data.prefix.feed(data.bytes, payload, ev->data_len,
                            [&](size_t offset, const uint8_t* buf, size_t count) {
                                return esp_ota_write_with_offset(data.writer, buf, count, offset) == ESP_OK;
                            })) data.write = ESP_FAIL;
                    mbedtls_sha256_update(&data.sha, payload, ev->data_len);
                }
                data.bytes += ev->data_len;
            }
            return ESP_OK;
        };
        auto client = esp_http_client_init(&config);
        if (client) {
            if (flash) {
                mbedtls_sha256_init(&transfer.sha);
                mbedtls_sha256_starts(&transfer.sha, 0);
                if (!inactive || inactive == esp_ota_get_running_partition() ||
                    esp_partition_read(part, 0x82000, &image, sizeof(image)) != ESP_OK ||
                    image.size == 0 || image.size > inactive->size || !transfer.prefix.begin()) {
                    flashed = ESP_ERR_INVALID_STATE;
                } else flashed = esp_ota_begin(inactive, image.size, &transfer.writer);
            }
            const auto result = flashed == ESP_OK ? esp_http_client_perform(client) : flashed;
            printf("COMBINED tls result=%s status=%d bytes=%u stack=%u\n", esp_err_to_name(result),
                esp_http_client_get_status_code(client), transfer.bytes, unsigned(uxTaskGetStackHighWaterMark(nullptr)));
            if (transfer.writer) {
                const bool complete = result == ESP_OK && transfer.write == ESP_OK && transfer.bytes == image.size &&
                    esp_http_client_get_status_code(client) == 200 && esp_http_client_is_complete_data_received(client);
                if (complete && mode == 'p') {
                    puts("COMBINED power-cut-ready");
                    fflush(stdout);
                    for (;;) vTaskDelay(pdMS_TO_TICKS(100));
                }
                uint8_t sum[32];
                mbedtls_sha256_finish(&transfer.sha, sum);
                if (!complete) flashed = ESP_FAIL;
                else if (memcmp(sum, image.digest, sizeof(sum))) flashed = ESP_ERR_INVALID_CRC;
                else if (!transfer.prefix.publish(image.size, [&](size_t offset, const uint8_t* buf, size_t count) {
                        return esp_ota_write_with_offset(transfer.writer, buf, count, offset) == ESP_OK;
                    })) flashed = ESP_FAIL;
                if (flashed == ESP_OK) flashed = esp_ota_end(transfer.writer);
                else esp_ota_abort(transfer.writer);
                printf("COMBINED flash mode=%c result=%s selected_unchanged=%u\n", mode,
                    esp_err_to_name(flashed), bootBefore == esp_ota_get_boot_partition());
                if (mode == 'v' && flashed == ESP_OK) {
                    flashed = esp_ota_set_boot_partition(inactive);
                    printf("COMBINED trial result=%s address=%08lx\n", esp_err_to_name(flashed),
                        static_cast<unsigned long>(inactive->address));
                    if (flashed == ESP_OK) {
                        fflush(stdout);
                        vTaskDelay(pdMS_TO_TICKS(350));
                        esp_restart();
                    }
                }
            }
            if (flash) mbedtls_sha256_free(&transfer.sha);
            esp_http_client_cleanup(client);
        }
    }
    tlsRunning.store(false);
    vTaskDelete(nullptr);
}

static void loopCombined() {
    const uint32_t now = millis();
    if (soakWeb) soakWeb->handleClient();
    uint8_t command;
    if (uart_read_bytes(UART_NUM_0, &command, 1, 0) == 1) {
        if (command == 'P') {   // a new address, as after a WiFi reconnect with another lease (Codex R2-09)
            esp_netif_ip_info_t ipv4{};
            ESP_ERROR_CHECK(esp_netif_get_ip_info(g_netif, &ipv4));
            const unsigned last = esp_ip4_addr4(&ipv4.ip) == 2 ? 3 : 2;
            IP4_ADDR(&ipv4.ip, 192, 0, 2, last);
            ESP_ERROR_CHECK(esp_netif_set_ip_info(g_netif, &ipv4));
            if (combinedMask & 1) {   // what CHIP's WiFi platform posts for a new station address
                chip::DeviceLayer::ChipDeviceEvent event{};
                event.Type = chip::DeviceLayer::DeviceEventType::kInterfaceIpAddressChanged;
                event.InterfaceIpAddressChanged.Type = chip::DeviceLayer::InterfaceIpChangeType::kIpV4_Assigned;
                chip::DeviceLayer::PlatformMgr().PostEventOrDie(&event);
            }
            if (combinedMask & 3) mdns_hostname_set("orcon-combined-fixture");   // Orcon's own reconnect path
            delay(500);
            printf("COMBINED ip=192.0.2.%u alias=%d alias_failures=%u\n", last, int(mdns_host::delegatedNow()),
                   mdns_host::refreshFailures());
        }
#if ORCON_MMDIAG
        if (command == 'H' || command == 'G') {   // scarce heap on/off: hold blocks until about 32 KB (H: 8 KB above
            // mmdiag's 24 KB export floor: one full TCP send buffer of the previous page plus the request's own parsing;
            // at 27 KB a page was deferred mid-dump) or 20 KB (G, below it) (Codex R4-07)
            constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
            static void* held[24];
            static unsigned n = 0;
            if (n) { while (n) heap_caps_free(held[--n]); }
            else {
                const size_t keep = (command == 'H' ? 32 : 20) * 1024;
                while (n < 24) {
                    const size_t free8 = heap_caps_get_free_size(caps), largest = heap_caps_get_largest_free_block(caps);
                    if (free8 <= keep + 256) break;
                    const size_t want = std::min(largest, free8 - keep);
                    if (want < 128) break;
                    void* p = heap_caps_malloc(want > 64 ? want - 64 : want, caps);   // room for the block header
                    if (!p) break;
                    held[n++] = p;
                }
            }
            printf("COMBINED hold-heap=%u free8=%u\n", n, unsigned(heap_caps_get_free_size(caps)));
        }
        if (command == 'A') {   // one failed allocation on purpose: the hook must count it (Codex R3-09)
            void* p = heap_caps_malloc(8u << 20, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            printf("COMBINED alloc-test result=%d failures=%u last=%u hook=%d\n", p ? 1 : 0, allocFailures.load(),
                   allocLastSize.load(), int(allocHook));
            heap_caps_free(p);
        }
        if (command == 'D') {   // a controlled dip (Codex R2): a new low 8 KB below the last one, held 1 s in a phase
            constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
            mmdiag::phase("dip");
            const size_t size = heap_caps_get_free_size(caps) - heap_caps_get_minimum_free_size(caps) + 8192;
            void* block = heap_caps_malloc(size, caps);
            const unsigned during = unsigned(heap_caps_get_free_size(caps));
            delay(1000);
            heap_caps_free(block);
            mmdiag::phase("after-dip");
            printf("COMBINED dip=%u during=%u min8=%u\n", block ? unsigned(size) : 0u, during,
                   unsigned(heap_caps_get_minimum_free_size(caps)));
        }
#endif
        if (command == 'm') {
            combinedMetrics("requested");
#if ORCON_MMDIAG
            mmdiagDump();
#else
            puts("MMDIAG end none");
#endif
        }
        if (command == 'n' && soakWeb) tcpStates(true);
        if (command == 'q') { hold::active = true; puts("COMBINED hold=on"); }
        if (command == 'Q') hold::release();
        if (command == 'f') { hold::failNext = 1; puts("COMBINED fail-next=1"); }
        if (command == 'i' && adminRunning) admin_fixture::printPublic();
        if (command == 'j') { adminClock += 60000; printf("COMBINED admin clock=+%u\n", unsigned(adminClock / 1000)); }
        if (command == 'l') {
            adminLinkDown = adminLinkDown ? 0 : millis() + adminClock;
            printf("COMBINED admin link=%s\n", adminLinkDown ? "down" : "up");
        }
        if (command == 'R') { puts("COMBINED restart"); fflush(stdout); esp_restart(); }
        // CHIP's hourly "tOpHrs" timer stores the operational hours in NVS inside the timer task. The
        // same work, now, to measure that task's stack deterministically instead of once an hour.
        if (command == 'T' && (combinedMask & 1)) {
            const TaskHandle_t timers = xTimerGetTimerDaemonTaskHandle();
            const unsigned before = unsigned(uxTaskGetStackHighWaterMark(timers));
            xTimerPendFunctionCall([](void*, uint32_t) {
                uint32_t hours = 0;
                chip::DeviceLayer::ConfigurationMgr().GetTotalOperationalHours(hours);
                chip::DeviceLayer::ConfigurationMgr().StoreTotalOperationalHours(hours);
            }, nullptr, 0, pdMS_TO_TICKS(100));
            delay(500);
            printf("COMBINED timer-task before=%u after=%u\n", before, unsigned(uxTaskGetStackHighWaterMark(timers)));
        }
#if CONFIG_HEAP_USE_HOOKS
        if (command == 'a') attribution::print();
        if (command == 'r') { attribution::reset(); puts("COMBINED lows reset"); }
#endif
        if (command == 'k') {
            uint8_t verifier[384];
            const bool agree = orcon_hap_derive_verifier(qemuCode, qemuSetup.salt, verifier) &&
                memcmp(verifier, qemuSetup.verifier, sizeof(verifier)) == 0;
            printf("COMBINED SRP verifier=%s\n", agree ? "matches" : "FAILED");
        }
        if (command == 'o' && combinedMask & 2)
            printf("COMBINED window=%s\n", orcon_hap::openPairWindow() ? "open" : "denied");
        if (command == 'c' && combinedMask & 2) {
            orcon_hap::closePairWindow();
            puts("COMBINED window=closed");
        }
        if ((command == 't' || (!combinedMask && (command == 'w' || command == 'x' || command == 'b' ||
                command == 'v' || command == 'p'))) &&
            !tlsRunning.exchange(true) &&
            xTaskCreate(combinedTls, "probe-tls", 8192, reinterpret_cast<void*>(uintptr_t(command)),
                        2, nullptr) != pdPASS) tlsRunning.store(false);
    }
    if (adminRunning) {
        // The fixture's clock jumps ('j') apply to "now" and to the owner's last request alike.
        static uint32_t seen, seenClock;
        if (admin_https::lastActivity() != seen) { seen = admin_https::lastActivity(); seenClock = adminClock; }
        const auto leave = adminboot::leave(now + adminClock, seen + seenClock, adminLinkDown,
                                            admin_https::cancelled(), admin_https::busy());
        if (leave != adminboot::Leave::Stay) {
            printf("COMBINED admin leave=%s\n", adminboot::name(leave));
            admin_https::stop();
            adminRunning = false;
            fflush(stdout);
            delay(200);
            esp_restart();
        }
    }
    if (combinedMask & 1) orcon_matter::serviceControl(now);
    if (combinedMask & 2) {
        const uint8_t observed = sim::unit == 0 ? 4 : sim::unit - 1;
        orcon_hap::mirror(observed);
        uint8_t choice = 0;
        if (combinedSelection.step(orcon_hap::takeRequests(), now, observed, choice) ==
                integration_probe::Selection::Outcome::Admit) {
            constexpr const char* keys[] = {"1", "2", "3", "auto", "away"};
            // All writes go through the same fixture admission. Model the
            // existing Orcon busy check while a previous command awaits its unit report.
            if (!sim::txBusy) {
                const char* error;
                uint32_t hold;
                setupweb::matterControl(keys[choice], error, hold);
            }
        }
    }
    if (sim::txBusy) {
        if (!combinedAckAt) combinedAckAt = now + 400;
        if (int32_t(now - combinedAckAt) >= 0) {
            unitReports(unitStand(sim::lastKey));
            combinedAckAt = 0;
            ++combinedCommits;
        }
    }
    const uint32_t spent = millis() - now;
    if (spent > loopMax) loopMax = spent;
    static uint32_t last;
    if (now - last >= 2500) {
        last = now;
        combinedMetrics("sample");
    }
}
