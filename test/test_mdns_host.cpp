// Host test of mdns_host.cpp (Codex R3-07, R4-05): Orcon's name stays an alias of the device's current addresses next
// to CHIP's hostname, also after all addresses go (nothing is removed, so no queued removal can race an update), when
// the responder loses the alias itself, and after a refused update.
#include "mdns_host.h"
#include <mdns.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
int failed = 0;
void check(bool ok, const char* what) { std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what); if (!ok) ++failed; }

std::string realHost;                       // the responder's own hostname
bool aliasPresent = false;                  // the responder's delegated list holds Orcon's name
std::vector<uint32_t> aliasV4;              // the IPv4 addresses that alias carries
std::vector<std::string> calls;             // add / set / remove, in order
esp_err_t nextRefusal = ESP_OK;             // the next delegate call returns this (the responder refuses)
bool up = true;
std::vector<uint32_t> v4;                   // the interface's IPv4 addresses (0 or 1 here)

esp_err_t refuse() { const esp_err_t r = nextRefusal; nextRefusal = ESP_OK; return r; }
void take(const mdns_ip_addr_t* l) { aliasV4.clear(); for (; l; l = l->next) if (l->addr.type == ESP_IPADDR_TYPE_V4) aliasV4.push_back(l->addr.u_addr.ip4.addr); }
}  // namespace

extern "C" esp_err_t __real_mdns_hostname_set(const char* h) { realHost = h; return ESP_OK; }
extern "C" esp_err_t __wrap_mdns_hostname_set(const char* hostname);
esp_netif_t* esp_netif_get_handle_from_ifkey(const char* key) { return std::strcmp(key, "WIFI_STA_DEF") ? nullptr : reinterpret_cast<esp_netif_t*>(1); }
bool esp_netif_is_netif_up(esp_netif_t*) { return up; }
esp_err_t esp_netif_get_ip_info(esp_netif_t*, esp_netif_ip_info_t* info) { *info = {}; if (!v4.empty()) info->ip.addr = v4[0]; return ESP_OK; }
int esp_netif_get_all_ip6(esp_netif_t*, esp_ip6_addr_t*) { return 0; }
esp_err_t mdns_delegate_hostname_add(const char* h, const mdns_ip_addr_t* l) {
    calls.push_back(std::string("add ") + h);
    if (const esp_err_t r = refuse()) return r;
    if (!aliasPresent) { aliasPresent = true; take(l); }   // like the responder: an existing name is not added again
    return ESP_OK;
}
esp_err_t mdns_delegate_hostname_set_address(const char* h, const mdns_ip_addr_t* l) {
    calls.push_back(std::string("set ") + h);
    if (const esp_err_t r = refuse()) return r;
    if (aliasPresent) take(l);
    return ESP_OK;
}
esp_err_t mdns_delegate_hostname_remove(const char* h) {
    calls.push_back(std::string("remove ") + h);
    if (const esp_err_t r = refuse()) return r;
    aliasPresent = false; aliasV4.clear();
    return ESP_OK;
}
bool mdns_hostname_exists(const char* h) { return realHost == h || (aliasPresent && std::strcmp(h, "orcon15rf") == 0); }

int main() {
    v4 = {0x0200000a};
    mdns_host::keep("orcon15rf");
    __wrap_mdns_hostname_set("orcon15rf");                      // Orcon first: its own name is the responder's
    check(realHost == "orcon15rf" && calls.empty() && !mdns_host::delegatedNow(), "Orcon's name first: the responder's own, no alias");
    __wrap_mdns_hostname_set("AABBCCDDEEFF");                   // CHIP's Matter hostname
    check(realHost == "AABBCCDDEEFF" && aliasPresent && aliasV4 == std::vector<uint32_t>{0x0200000a} && calls.back() == "add orcon15rf",
          "CHIP's name: Orcon's becomes an alias with the current address");
    check(mdns_host::delegatedNow(), "delegatedNow reads the responder");
    const size_t before = calls.size();
    __wrap_mdns_hostname_set("AABBCCDDEEFF");
    check(calls.size() == before, "the same addresses again: nothing re-announced");
    v4 = {0x0300000a};
    __wrap_mdns_hostname_set("AABBCCDDEEFF");
    check(calls.back() == "set orcon15rf" && aliasV4 == std::vector<uint32_t>{0x0300000a}, "a new address: the alias is updated");
    v4.clear();
    const size_t n0 = calls.size();
    __wrap_mdns_hostname_set("AABBCCDDEEFF");
    check(calls.size() == n0 && aliasPresent, "every address gone: nothing queued (no removal that a later update could race)");
    v4 = {0x0300000a};
    __wrap_mdns_hostname_set("AABBCCDDEEFF");
    check(calls.back() == "set orcon15rf" && aliasV4 == std::vector<uint32_t>{0x0300000a},
          "the same address back after a loss: the alias is announced again (nothing was marked published)");
    v4.clear();
    __wrap_mdns_hostname_set("AABBCCDDEEFF");
    v4 = {0x0400000a};
    __wrap_mdns_hostname_set("AABBCCDDEEFF");
    check(calls.back() == "set orcon15rf" && aliasV4 == std::vector<uint32_t>{0x0400000a}, "a new address after a loss: the alias follows it");
    aliasPresent = false; aliasV4.clear();   // the responder lost the alias by itself (or a queued change failed in it)
    v4 = {0x0600000a};
    __wrap_mdns_hostname_set("AABBCCDDEEFF");
    check(calls.back() == "add orcon15rf" && aliasPresent && aliasV4 == std::vector<uint32_t>{0x0600000a},
          "an alias the responder no longer holds is added again, not updated");
    nextRefusal = ESP_ERR_NO_MEM; v4 = {0x0500000a};
    __wrap_mdns_hostname_set("AABBCCDDEEFF");
    check(mdns_host::refreshFailures() == 1 && aliasV4 == std::vector<uint32_t>{0x0600000a}, "a refused update is counted");
    __wrap_mdns_hostname_set("AABBCCDDEEFF");
    check(calls.back() == "set orcon15rf" && aliasV4 == std::vector<uint32_t>{0x0500000a}, "and the next call tries it again");
    std::printf("%s\n", failed ? "mdns_host test FAILED" : "mdns_host test OK");
    return failed ? 1 : 0;
}
