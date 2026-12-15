#pragma once

// One shared mDNS responder (mdns_host.cpp, RUNTIME-HARDENING-2.md, chapter 3).
namespace mdns_host {
// Orcon's hostname (for example "orcon15rf"), before anything sets a hostname. It stays resolvable
// when CHIP gives the responder its own Matter hostname.
void keep(const char* hostname);
bool delegatedNow();   // Orcon's name is served as a delegated hostname right now
unsigned refreshFailures();   // address updates of that name the responder refused, this boot
}
