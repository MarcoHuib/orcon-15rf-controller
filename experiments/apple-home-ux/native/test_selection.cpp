#include "selection.h"
#include "orcon_hap/pair_window.h"
#include "orcon_admin/admin_boot.h"

#include <cassert>
#include <cstdint>

int main() {
    using integration_probe::Selection;
    using Outcome = Selection::Outcome;
    Selection selection;
    uint8_t target = 255;
    uint32_t now = 0xFFFFFF00u;
    assert(selection.step(1, now, 3, target) == Outcome::Wait);
    assert(selection.step(1, now += 499, 3, target) == Outcome::Wait);
    assert(selection.step(0, now + 499, 3, target) == Outcome::Wait);
    assert(selection.step(0, now += 500, 3, target) == Outcome::Admit && target == 0);
    assert(selection.step(1, now, 0, target) == Outcome::Wait);
    assert(selection.step(0, now += 500, 0, target) == Outcome::Duplicate);
    assert(selection.step(0x1f, now, 0, target) == Outcome::Wait);
    assert(selection.step(0, now += 500, 0, target) == Outcome::Conflict);
    assert(selection.step(2, now, 0, target) == Outcome::Wait);
    assert(selection.step(16, now += 499, 0, target) == Outcome::Wait);
    assert(selection.step(0, now += 500, 0, target) == Outcome::Conflict);
    assert(selection.step(0, now += 500, 0, target) == Outcome::Wait);
    for (uint8_t index = 0; index < 5; ++index) {
        assert(selection.step(1u << index, now, 255, target) == Outcome::Wait);
        assert(selection.step(0, now += 500, 255, target) == Outcome::Admit && target == index);
    }

    orcon_hap::PairWindow window;
    constexpr uint32_t start = 0xFFFFFF00;
    assert(!window.permit(start, 5, false, false));
    assert(window.open(start));
    assert(!window.open(start + 1));
    assert(!window.permit(start + 2, 0, false, false));
    assert(window.permit(start + 2, 5, false, false));
    assert(window.permit(start + 3, 5, true, false));
    assert(!window.permit(start + 4, 6, false, true));
    assert(!window.permit(start + 5, 6, true, false));
    assert(window.active(start + window.durationMs - 1));
    assert(!window.permit(start + window.durationMs, 5, true, false));
    assert(window.open(start + window.durationMs));
    assert(!window.permit(start + window.durationMs, 5, true, false));
    for (unsigned i = 1; i < window.maxAttempts; ++i)
        assert(window.permit(start + window.durationMs, 6, false, false));
    assert(!window.permit(start + window.durationMs, 6, false, false));
    assert(window.close() == 6);
    assert(!window.permit(start + window.durationMs, 6, true, false));
    assert(!window.open(start + window.durationMs));

    using adminboot::Leave;
    using adminboot::leave;
    constexpr uint32_t m = 60000;
    assert(leave(1000, 1000, 0, false, false) == Leave::Stay);
    assert(leave(4 * m, 0, 0, false, false) == Leave::Stay);
    assert(leave(5 * m, 0, 0, false, false) == Leave::Idle);
    assert(leave(5 * m, 0, 0, false, true) == Leave::Stay);            // a running pairing finishes first
    assert(leave(3 * m, 2 * m, 0, true, false) == Leave::Cancelled);
    assert(leave(3 * m, 2 * m, 0, true, true) == Leave::Stay);
    assert(leave(3 * m, 2 * m + 59999, 2 * m + 1, false, false) == Leave::Stay);
    assert(leave(3 * m + 1, 3 * m, 2 * m + 1, false, false) == Leave::LinkLost);
    assert(leave(15 * m, 15 * m, 0, false, false) == Leave::Expired);
    assert(leave(15 * m, 15 * m, 0, false, true) == Leave::Stay);
    assert(leave(17 * m, 17 * m, 0, false, true) == Leave::Expired);   // never longer than 17 minutes
    assert(leave(2 * m, 2 * m + 5, 0, false, false) == Leave::Stay);   // activity stamped just after "now"
    assert(leave(2 * m, 0 + 2 * m - 1000, 2 * m + 3, false, false) == Leave::Stay);   // link lost just after "now"
    adminboot::Throttle throttle;
    assert(throttle.waitMs(5) == 0);
    throttle.failure(100);
    assert(throttle.waitMs(100) == 1000 && throttle.waitMs(1100) == 0);
    for (int i = 0; i < 20; ++i) throttle.failure(200);
    assert(throttle.waitMs(200) == 300000);
    throttle.success();
    assert(throttle.waitMs(200) == 0);
    adminboot::Sessions sessions;
    static uint8_t counter = 0;
    auto random = [](uint8_t* out, size_t n) { for (size_t i = 0; i < n; ++i) out[i] = ++counter; };
    const auto first = sessions.create(0, random);
    char id[33];
    memcpy(id, first.id, sizeof(id));
    assert(sessions.find(id, 1000) && !sessions.find("0123456789abcdef0123456789abcdef", 1000));
    assert(!sessions.find(id, 1000 + adminboot::IDLE_MS));                // idle sessions expire
    char cookie[33];
    assert(adminboot::cookieSession("a=1; orcon_admin=0123456789abcdef0123456789abcdef; b=2", cookie) &&
           !strcmp(cookie, "0123456789abcdef0123456789abcdef"));
    assert(!adminboot::cookieSession("xorcon_admin=0123456789abcdef0123456789abcdef", cookie));
    assert(!adminboot::cookieSession("orcon_admin=0123456789ABCDEF0123456789abcdef", cookie));
    assert(!adminboot::cookieSession("orcon_admin=0123456789abcdef0123456789abcdef0", cookie));
}
