// M3 (RUNTIME-HARDENING-2.md, chapter 3): one ESP-IDF mDNS responder for Orcon, HAP and Matter, without losing
// Orcon's hostname. CHIP's platform DNS-SD (CONFIG_USE_MINIMAL_MDNS=n) sets the responder's hostname
// to its MAC-based Matter name before each service it publishes, as the Matter specification asks.
// The hostname Orcon registered here then stays resolvable as a delegated hostname that carries this
// device's own current IPv4 and IPv6 addresses. Every later call refreshes those addresses: CHIP
// republishes after each address change, Orcon after each reconnect.
#include "mdns_host.h"

#include <cstring>
#include <initializer_list>
#include <mutex>

#include <esp_netif.h>
#include <mdns.h>

extern "C" esp_err_t __real_mdns_hostname_set(const char* hostname);

namespace mdns_host {
namespace {
std::mutex lock;
char owner[33];     // the name Orcon's web interface is reached by
char primary[65];   // the responder's own hostname now
esp_ip_addr_t published[2 * (1 + CONFIG_LWIP_IPV6_NUM_ADDRESSES)];   // what the delegated name carries now
size_t publishedCount = 0;
unsigned failures = 0;   // refreshes the responder refused (Codex R2-09: never silent)

size_t collect(mdns_ip_addr_t* out, size_t max) {
    size_t n = 0;
    for (const char* key : {"WIFI_STA_DEF", "ETH_DEF"}) {
        esp_netif_t* netif = esp_netif_get_handle_from_ifkey(key);
        if (!netif || !esp_netif_is_netif_up(netif)) continue;
        esp_netif_ip_info_t v4{};
        if (n < max && esp_netif_get_ip_info(netif, &v4) == ESP_OK && v4.ip.addr) {
            out[n] = {};
            out[n].addr.type = ESP_IPADDR_TYPE_V4;
            out[n++].addr.u_addr.ip4 = v4.ip;
        }
        esp_ip6_addr_t v6[CONFIG_LWIP_IPV6_NUM_ADDRESSES];
        const int count = esp_netif_get_all_ip6(netif, v6);
        for (int i = 0; i < count && n < max; ++i) {
            out[n] = {};
            out[n].addr.type = ESP_IPADDR_TYPE_V6;
            out[n++].addr.u_addr.ip6 = v6[i];
        }
    }
    for (size_t i = 0; i < n; ++i) out[i].next = i + 1 < n ? &out[i + 1] : nullptr;
    return n;
}

// The responder's hostname belongs to another name: keep Orcon's as a delegated hostname.
// Only a real address change is re-announced: CHIP calls once per service it publishes.
// The responder's own list decides between adding and updating (Codex R3-07), and nothing is ever removed (R4-05):
// its calls are queued, so a removal still pending when the next address arrives would take that address's update
// with it. Without any address the interface is down and the responder answers nothing on it; when an address comes
// back, nothing is marked published, so the alias is updated with it. A refused call leaves nothing marked published
// either: the next call (CHIP per service and address change, Orcon at each reconnect) tries again.
void refresh() {
    mdns_ip_addr_t list[2 * (1 + CONFIG_LWIP_IPV6_NUM_ADDRESSES)];
    const size_t n = collect(list, sizeof(list) / sizeof(list[0]));
    if (!n) { publishedCount = 0; return; }
    const bool present = mdns_hostname_exists(owner);
    bool same = present && n == publishedCount;
    for (size_t i = 0; same && i < n; ++i) same = !memcmp(&list[i].addr, &published[i], sizeof(published[i]));
    if (same) return;
    const esp_err_t result = present ? mdns_delegate_hostname_set_address(owner, list) : mdns_delegate_hostname_add(owner, list);
    if (result != ESP_OK) { ++failures; publishedCount = 0; return; }
    for (size_t i = 0; i < n; ++i) published[i] = list[i].addr;
    publishedCount = n;
}
}

void keep(const char* hostname) {
    std::lock_guard<std::mutex> guard(lock);
    strlcpy(owner, hostname, sizeof(owner));
}

bool delegatedNow() {
    std::lock_guard<std::mutex> guard(lock);
    return owner[0] && primary[0] && strcmp(primary, owner) != 0 && mdns_hostname_exists(owner);
}

unsigned refreshFailures() {
    std::lock_guard<std::mutex> guard(lock);
    return failures;
}
}

extern "C" esp_err_t __wrap_mdns_hostname_set(const char* hostname) {
    using namespace mdns_host;
    std::lock_guard<std::mutex> guard(lock);
    if (!hostname || !owner[0]) return __real_mdns_hostname_set(hostname);
    const bool own = strcmp(hostname, owner) == 0;
    if (own && (!primary[0] || strcmp(primary, owner) == 0)) {
        const esp_err_t result = __real_mdns_hostname_set(hostname);
        if (result == ESP_OK) strlcpy(primary, hostname, sizeof(primary));
        return result;
    }
    esp_err_t result = ESP_OK;
    if (!own && strcmp(primary, hostname) != 0) {
        result = __real_mdns_hostname_set(hostname);   // first: Orcon's name must not be the own hostname then
        if (result != ESP_OK) return result;
        strlcpy(primary, hostname, sizeof(primary));
    }
    refresh();
    return result;
}
