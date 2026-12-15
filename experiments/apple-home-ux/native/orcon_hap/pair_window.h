#pragma once
#include <stdint.h>

namespace orcon_hap {
class PairWindow {
public:
    static constexpr uint32_t durationMs = 120000;
    static constexpr unsigned maxAttempts = 5;

    bool open(uint32_t now) {
        if (active(now) || attempts == maxAttempts) return false;
        openedAt = now;
        current = 0;
        armed = true;
        return true;
    }

    bool active(uint32_t now) const { return armed && now - openedAt < durationMs; }
    // The Pair Setup connection, named by its HAP connection token (never a bare socket number,
    // which a newer connection can own by the time the window closes). 0: none.
    uint32_t connection() const { return current; }

    uint32_t close() {
        armed = false;
        const uint32_t closing = current;
        current = 0;
        return closing;
    }

    bool permit(uint32_t now, uint32_t connection, bool continuing, bool otherInProgress) {
        if (!active(now) || !connection) return false;
        if (continuing) return connection == current;
        if (attempts == maxAttempts || otherInProgress) return false;
        ++attempts;
        current = connection;
        return true;
    }

private:
    uint32_t openedAt = 0;
    unsigned attempts = 0;
    uint32_t current = 0;
    bool armed = false;
};
}
