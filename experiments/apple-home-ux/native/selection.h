#pragma once
#include <stdint.h>

namespace integration_probe {
// The mask includes every On from the SDK until the Orcon loop can drain it.
class Selection {
public:
    enum class Outcome { Wait, Conflict, Duplicate, Admit };
    Outcome step(uint8_t mask, uint32_t now, uint8_t observed, uint8_t& target) {
        if (mask) { pending_ |= mask; last_ = now; }
        if (!pending_ || now - last_ < 500) return Outcome::Wait;
        const uint8_t batch = pending_;
        pending_ = 0;
        if (batch & (batch - 1)) return Outcome::Conflict;
        for (target = 0; target < 5; ++target) {
            if (batch == (1u << target))
                return target == observed ? Outcome::Duplicate : Outcome::Admit;
        }
        return Outcome::Conflict;
    }
private:
    uint8_t pending_ = 0;
    uint32_t last_ = 0;
};
}
