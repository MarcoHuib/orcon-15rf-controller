#pragma once
// Host stubs of the ESP-IDF netif API that mdns_host.cpp uses (test/test_mdns_host.cpp drives them).
#include <cstdint>
#include <cstddef>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_NO_MEM 0x101
#define CONFIG_LWIP_IPV6_NUM_ADDRESSES 3
#define ESP_IPADDR_TYPE_V4 0
#define ESP_IPADDR_TYPE_V6 6
struct esp_ip4_addr_t { uint32_t addr; };
struct esp_ip6_addr_t { uint32_t addr[4]; uint8_t zone; };
struct esp_ip_addr_t { union { esp_ip6_addr_t ip6; esp_ip4_addr_t ip4; } u_addr; uint8_t type; };
struct esp_netif_ip_info_t { esp_ip4_addr_t ip, netmask, gw; };
struct esp_netif_t;
esp_netif_t* esp_netif_get_handle_from_ifkey(const char* key);
bool esp_netif_is_netif_up(esp_netif_t* netif);
esp_err_t esp_netif_get_ip_info(esp_netif_t* netif, esp_netif_ip_info_t* info);
int esp_netif_get_all_ip6(esp_netif_t* netif, esp_ip6_addr_t addr[]);
