// cmd_log.h — the last ventilation commands and the unit's own changes, for long-term diagnostics (beta 3).
// Pure C++, host-tested in test/test_cmd_log.cpp. Fixed storage in RAM, no heap, no flash; texts are string literals
// (key and refusal names), never IDs or addresses. Each entry: when, from where (web page, Siri, Matter, HomeKit, the
// physical remote heard on RF, or the unit itself), which stand, the admission's HTTP code and refusal, and for an
// accepted command its outcome (confirmed by the unit, not confirmed, ...) and the time to it.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>

namespace cmdlog {

struct Put {   // one bounded JSON text: any overflow makes it unusable, never truncated
    char* b; size_t cap, n = 0; bool ok = true;
    Put(char* buf, size_t size) : b(buf), cap(size) {}   // C++11 (PlatformIO): no aggregate init with default members
    void operator()(const char* fmt, ...) __attribute__((format(printf, 2, 3))) {
        if (!ok) return;
        va_list a; va_start(a, fmt);
        const int k = vsnprintf(b + n, cap - n, fmt, a);
        va_end(a);
        if (k < 0 || size_t(k) >= cap - n) ok = false; else n += size_t(k);
    }
};

enum Src : uint8_t { WEB, SIRI, MATTER, HOMEKIT, REMOTE, UNIT, SRC_N };
inline const char* srcName(uint8_t s) {
    static const char* const n[SRC_N] = {"web", "siri", "matter", "homekit", "remote", "unit"};
    return s < SRC_N ? n[s] : "?";
}

struct Entry { uint32_t ms = 0, doneMs = 0; uint8_t src = 0; int16_t code = 0; const char* key = ""; const char* err = ""; const char* out = ""; };

class Log {
public:
    static const unsigned N = 32;
    // A command and its admission (202 accepted: its outcome follows through finish(); otherwise refused).
    void add(uint32_t now, uint8_t src, const char* key, int code, const char* err) {
        Entry& e = next(now, src, key);
        e.code = int16_t(code);
        e.err = code == 200 || code == 202 ? "" : (err ? err : "");
        e.out = code == 202 ? "pending" : code == 200 ? "duplicate" : "refused";
        unsigned (&c)[4] = count_[e.src];
        ++c[0];
        if (code == 202) { ++c[1]; pending_ = int((total_ - 1) % N); } else if (code != 200) ++c[3];
    }
    // Something observed, no command of ours: the unit's new stand, a press of the physical remote.
    void observe(uint32_t now, uint8_t src, const char* key) {
        Entry& e = next(now, src, key);
        e.out = "observed"; e.doneMs = now;
        ++count_[e.src][0];
    }
    bool pending() const { return pending_ >= 0; }
    // The pending command's outcome, once known (literal: confirmed, not_confirmed, unchanged, ambiguous, ...).
    void finish(uint32_t now, const char* out) {
        if (pending_ < 0) return;
        Entry& e = e_[pending_];
        e.out = out ? out : "?"; e.doneMs = now;
        if (out && out[0] == 'c') ++count_[e.src][2];   // "confirmed"
        pending_ = -1;
    }
    uint32_t total() const { return total_; }
    unsigned refused() const { unsigned n = 0; for (const auto& c : count_) n += c[3]; return n; }
    // {"total":T,"counts":{"web":[cmds,accepted,confirmed,refused],..},"ev":[{"t","src","key","code","err","out","ms"},..]}
    // oldest first; "ms" is the time from the command to its outcome (-1 while pending). Returns the length, 0 if it
    // did not fit.
    size_t json(char* out, size_t cap, uint32_t now) const {
        Put put{out, cap};
        put("{\"now\":%lu,\"total\":%lu,\"counts\":{", (unsigned long)now, (unsigned long)total_);
        for (unsigned s = 0; s < SRC_N; ++s)
            put("%s\"%s\":[%u,%u,%u,%u]", s ? "," : "", srcName(uint8_t(s)), count_[s][0], count_[s][1], count_[s][2], count_[s][3]);
        put("},\"ev\":[");
        const uint32_t first = total_ > N ? total_ - N : 0;
        for (uint32_t i = first; i < total_; ++i) {
            const Entry& e = e_[i % N];
            const long ms = int(i % N) == pending_ ? -1L : long(e.doneMs - e.ms);
            put("%s{\"t\":%lu,\"src\":\"%s\",\"key\":\"%s\",\"code\":%d,\"err\":\"%s\",\"out\":\"%s\",\"ms\":%ld}", i > first ? "," : "",
                (unsigned long)e.ms, srcName(e.src), e.key, int(e.code), e.err, e.out, ms);
        }
        put("]}");
        return put.ok ? put.n : 0;
    }
private:
    Entry& next(uint32_t now, uint8_t src, const char* key) {   // the slot of the oldest entry, cleared
        const int slot = int(total_ % N);
        if (pending_ == slot) pending_ = -1;   // its outcome never came within N entries: it stays "pending"
        Entry& e = e_[slot];
        e = Entry();
        e.ms = now; e.src = src < SRC_N ? src : uint8_t(SRC_N - 1); e.key = key ? key : "";
        ++total_;
        return e;
    }
    Entry e_[N];
    uint32_t total_ = 0;
    int pending_ = -1;
    unsigned count_[SRC_N][4] = {};
};

} // namespace cmdlog
