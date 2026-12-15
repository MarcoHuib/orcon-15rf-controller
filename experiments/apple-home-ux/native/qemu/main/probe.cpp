#include <atomic>
#include <cstdio>

#include <driver/uart.h>
#include <esp_eth.h>
#include <esp_eth_mac_openeth.h>
#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_netif.h>
#include <mdns.h>

#include "orcon_hap.h"
#include "../../selection.h"
#include "qemu_verifier.h"

namespace {
std::atomic<bool> ipReady{false};
constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;

void gotIp(void*, esp_event_base_t, int32_t, void*) { ipReady.store(true); }

void ethernet() {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_config_t cfg = ESP_NETIF_DEFAULT_ETH();
    auto* netif = esp_netif_new(&cfg);
    eth_mac_config_t mac = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy = ETH_PHY_DEFAULT_CONFIG();
    phy.autonego_timeout_ms = 100;
    esp_eth_config_t config = ETH_DEFAULT_CONFIG(esp_eth_mac_new_openeth(&mac), esp_eth_phy_new_dp83848(&phy));
    esp_eth_handle_t eth;
    ESP_ERROR_CHECK(esp_eth_driver_install(&config, &eth));
    ESP_ERROR_CHECK(esp_netif_attach(netif, esp_eth_new_netif_glue(eth)));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, gotIp, nullptr));
    ESP_ERROR_CHECK(esp_eth_start(eth));
}

void metric(const char* phase) {
    printf("[hap-qemu] %s internal=%u minimum=%u largest=%u tasks=%u app_stack_free=%u\n",
           phase, unsigned(heap_caps_get_free_size(caps)), unsigned(heap_caps_get_minimum_free_size(caps)),
           unsigned(heap_caps_get_largest_free_block(caps)), unsigned(uxTaskGetNumberOfTasks()),
           unsigned(uxTaskGetStackHighWaterMark(nullptr)));
}
}

extern "C" void app_main() {
    ethernet();
    for (int i = 0; i < 150 && !ipReady.load(); ++i) vTaskDelay(pdMS_TO_TICKS(100));
    if (!ipReady.load()) { puts("[hap-qemu] ethernet-timeout"); return; }
    ESP_ERROR_CHECK(mdns_init());
    ESP_ERROR_CHECK(mdns_hostname_set("orcon-hap-qemu"));
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 256, 0, 0, nullptr, 0));

    metric("without-hap");
    const esp_err_t stored = orcon_hap::storeSetup(qemuSetup);
    if (stored != ESP_OK && stored != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(stored);
    if (const char* err = orcon_hap::start(true)) { printf("[hap-qemu] startup-error %s\n", err); return; }
    orcon_hap::openPairWindow();   // the second boot is already paired
    uint8_t observed = 3;
    orcon_hap::mirror(observed);
    metric("hap-ready");
    integration_probe::Selection selection;
    bool running = true;
    unsigned commits = 0;
    for (;;) {
        uint8_t command;
        if (uart_read_bytes(UART_NUM_0, &command, 1, pdMS_TO_TICKS(50)) == 1) {
            if (command == 's' && running) {
                orcon_hap::stop();
                running = false;
                vTaskDelay(pdMS_TO_TICKS(500));
                metric("hap-stopped");
            } else if (command == 'm') {
                metric("sample");
                if (running) {
                    char stats[240];
                    orcon_hap::diagnostics(stats, sizeof(stats));
                    printf("[hap-qemu] %s commits=%u\n", stats, commits);
                }
            }
        }
        if (!running) continue;
        uint8_t target;
        const auto result = selection.step(orcon_hap::takeRequests(),
            xTaskGetTickCount() * portTICK_PERIOD_MS, observed, target);
        if (result == integration_probe::Selection::Outcome::Admit) {
            ++commits;
            observed = target; // The QEMU-only fake unit acknowledges the accepted selection.
            orcon_hap::mirror(observed);
            printf("[hap-qemu] simulated-selected=%u commits=%u\n", unsigned(observed), commits);
        }
    }
}
