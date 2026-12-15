#pragma once
// The controller list of GET /api/admin/state (admin_https.cpp), here so it is host-tested (test_admin_json.cpp).
#include <cstddef>
#include <cstdio>

namespace adminjson {
// Appends {"id":..,"admin":..} per controller at out+at and returns the new length (<= 0 or >= cap: did not fit).
// HAP pairing identifiers are UUID-like ASCII; anything that would need escaping is left out. Separators follow the
// entries written, so a skipped first entry leaves no leading comma (Codex review 06-12).
template <class Entry>
int appendControllers(char* out, size_t cap, int at, const Entry* list, int count) {
    int shown = 0;
    for (int i = 0; i < count && at > 0 && size_t(at) < cap; ++i) {
        bool plain = true;
        for (const char* c = list[i].id; *c; ++c) plain = plain && *c >= 0x20 && *c != '"' && *c != '\\';
        if (plain) at += snprintf(out + at, cap - at, "%s{\"id\":\"%s\",\"admin\":%s}", shown++ ? "," : "",
                                  list[i].id, list[i].admin ? "true" : "false");
    }
    return at;
}
}  // namespace adminjson
