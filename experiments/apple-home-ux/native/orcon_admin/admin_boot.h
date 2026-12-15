// The owner's temporary HTTPS management boot (RUNTIME-HARDENING-2.md, chapter 6): pure rules, host-tested
// (test_selection.cpp). The device runs in one of three states: normal Combined use, this management
// boot (HTTPS and HAP, Matter off) or the OTA maintenance boot. A management boot is requested once and
// always ends in a normal start: on the owner's exit, after inactivity, after a lost network connection,
// at its hard limit, and on any restart or power cut (the request lives in RTC memory, read once).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace adminboot {
constexpr uint32_t MAX_MS = 15u * 60u * 1000u;    // a management boot never lasts longer
constexpr uint32_t GRACE_MS = 2u * 60u * 1000u;   // a running Pair Setup or login may finish past MAX_MS
constexpr uint32_t IDLE_MS = 5u * 60u * 1000u;    // without an authenticated owner request
constexpr uint32_t LINK_MS = 60u * 1000u;         // without a network connection

enum class Leave : uint8_t { Stay, Cancelled, Idle, LinkLost, Expired };
inline const char* name(Leave leave) {
    switch (leave) {
    case Leave::Cancelled: return "cancelled";
    case Leave::Idle: return "idle";
    case Leave::LinkLost: return "link-lost";
    case Leave::Expired: return "expired";
    default: return "stay";
    }
}

// Signed: another task may stamp activity or link loss just after the caller read "now".
inline bool elapsed(uint32_t now, uint32_t since, uint32_t span) { return int32_t(now - since) >= int32_t(span); }

// now and activity: ms since boot. linkDownAt: when the connection was lost, 0 while it is up.
inline Leave leave(uint32_t now, uint32_t activity, uint32_t linkDownAt, bool cancelled, bool busy) {
    if (now >= MAX_MS + GRACE_MS) return Leave::Expired;
    if (busy) return Leave::Stay;
    if (cancelled) return Leave::Cancelled;
    if (now >= MAX_MS) return Leave::Expired;
    if (elapsed(now, activity, IDLE_MS)) return Leave::Idle;
    if (linkDownAt && elapsed(now, linkDownAt, LINK_MS)) return Leave::LinkLost;
    return Leave::Stay;
}

// Failed owner proofs: 1, 2, 4 ... s, at most 5 minutes, before the next attempt is accepted.
struct Throttle {
    uint32_t failures = 0, failedAt = 0;
    uint32_t waitMs(uint32_t now) const {
        if (!failures) return 0;
        const uint32_t wait = failures > 9 ? 300000u : 1000u << (failures - 1);
        return now - failedAt >= wait ? 0 : wait - (now - failedAt);
    }
    void failure(uint32_t now) { ++failures; failedAt = now; }
    void success() { failures = 0; }
};

// Owner sessions on the HTTPS listener, for this boot only: a 128-bit id in a Secure, HttpOnly,
// SameSite=Strict cookie, and a separate CSRF token for every mutation.
struct Sessions {
    struct Slot { char id[33]; char csrf[33]; uint32_t used; bool live; };
    Slot slot[2]{};
    using Random = void (*)(uint8_t* out, size_t n);

    static bool equal(const char* a, const char* b) {   // constant time for the 32-character values
        if (!a || !b || strlen(a) != 32 || strlen(b) != 32) return false;
        unsigned diff = 0;
        for (size_t i = 0; i < 32; ++i) diff |= unsigned(a[i] ^ b[i]);
        return diff == 0;
    }
    static void hex(Random random, char out[33]) {
        uint8_t bytes[16];
        random(bytes, sizeof(bytes));
        for (size_t i = 0; i < 16; ++i) {
            out[2 * i] = "0123456789abcdef"[bytes[i] >> 4];
            out[2 * i + 1] = "0123456789abcdef"[bytes[i] & 15];
        }
        out[32] = 0;
        memset(bytes, 0, sizeof(bytes));
    }
    const Slot& create(uint32_t now, Random random) {
        Slot* target = &slot[0];
        for (auto& s : slot) if (!s.live || now - s.used > now - target->used) target = &s;
        hex(random, target->id);
        hex(random, target->csrf);
        target->used = now;
        target->live = true;
        return *target;
    }
    Slot* find(const char* id, uint32_t now) {
        for (auto& s : slot) {
            if (s.live && now - s.used >= IDLE_MS) s = Slot{};
            if (s.live && equal(id, s.id)) { s.used = now; return &s; }
        }
        return nullptr;
    }
    void remove(const char* id) { for (auto& s : slot) if (s.live && equal(id, s.id)) s = Slot{}; }
    void clear() { for (auto& s : slot) s = Slot{}; }
};

// The orcon_admin=<32 hex> value from a Cookie header, or false.
inline bool cookieSession(const char* header, char out[33]) {
    if (!header) return false;
    for (const char* p = strstr(header, "orcon_admin="); p; p = strstr(p + 1, "orcon_admin=")) {
        if (p != header && p[-1] != ' ' && p[-1] != ';') continue;
        p += 12;
        size_t n = 0;
        while (n < 32 && ((p[n] >= '0' && p[n] <= '9') || (p[n] >= 'a' && p[n] <= 'f'))) ++n;
        if (n != 32 || (p[32] && p[32] != ';')) return false;
        memcpy(out, p, 32);
        out[32] = 0;
        return true;
    }
    return false;
}
}
