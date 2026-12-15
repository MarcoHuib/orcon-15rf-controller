#pragma once
// Memory diagnostics of the integration research (MATTER-MEMORY-INTEGRATION.md), ORCON_MMDIAG builds only. v3: it reads
// and never changes ESP-IDF's heap statistics (Codex R2-01), so every other caller keeps their exact meaning.
// Byte-addressable internal heap (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT):
//   free8        heap_caps_get_free_size at one moment
//   min8         ESP-IDF's minimum since boot: the SUM of each region's own lowest value, possibly reached at different
//                moments (a lower bound of the lowest free total; the earlier 24,088 B is this kind)
//   observed     the lowest free8 the 100 ms sampler saw (an upper bound of the lowest free total), per phase and overall
// Per phase: its observed low and largest-block low, and min8 at its start and end, so a new min8 low is attributed to
// the phase it fell in (resolution: one sample). Events from CHIP (sessions; subscriptions established, resumed, ended)
// carry free8 and min8 at that moment; they are completions, so they show correlation, not cause.
#include <stddef.h>
class WebServer;
namespace mmdiag {
// The allocator's failure hook: register it before begin() and report whether that worked (the summary's alloc_hook:
// a count of 0 means something only with the hook in place; Codex R3-09).
void setAllocHook(bool registered);
void begin(char test = 0);           // once, at the start of setup(); test: the QEMU fixture only ('d' tables in
                                     // DRAM, 'f' a failed setup)
void phase(const char* name);        // the loop task; name must be a string literal
// The loop task, about once a second: what the hourly history (part=hours) takes from outside the sampler: HomeKit
// connections now, and since boot the Wi-Fi outages, ventilation commands, refused commands and failed allocations.
void note(unsigned hapConnections, unsigned wifiOutages, unsigned commands, unsigned refused, unsigned allocFailures);
// GET /api/native-probe/memory[?part=phases|lows|events|line|hours&from=N]: one bounded JSON page, formatted into buf
// (the web server's shared response buffer in the firmware) and written to the socket under a 2 s deadline.
void serve(WebServer& web, char* buf, size_t cap, unsigned allocFailures, unsigned allocLastSize);
// The same page into buf without sending it (the QEMU fixture prints them in modes without a web server). part: ""
// (summary), phases, lows, events or line; next (optional): where the following page starts, 0 after the last one.
// Returns the length, 0 when the page does not fit.
size_t format(const char* part, unsigned from, char* buf, size_t cap, unsigned allocFailures, unsigned allocLastSize,
              unsigned* next);
// The bounded writer itself (one JSON reply of known length, 2 s absolute deadline; false: cut off and closed). Also
// the fixture's backpressure test with a body larger than TCP's send buffer.
bool sendJson(WebServer& web, int code, const char* body, size_t n);
}
