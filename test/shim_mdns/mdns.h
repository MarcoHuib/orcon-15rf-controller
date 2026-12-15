#pragma once
// Host stubs of the ESP-IDF mDNS API that mdns_host.cpp uses (test/test_mdns_host.cpp drives them).
#include "esp_netif.h"
struct mdns_ip_addr_t { esp_ip_addr_t addr; mdns_ip_addr_t* next; };
esp_err_t mdns_delegate_hostname_add(const char* hostname, const mdns_ip_addr_t* list);
esp_err_t mdns_delegate_hostname_set_address(const char* hostname, const mdns_ip_addr_t* list);
esp_err_t mdns_delegate_hostname_remove(const char* hostname);
bool mdns_hostname_exists(const char* hostname);
