// mmdiag.cpp (v3): see mmdiag.h. One esp_timer callback every 100 ms (the esp_timer task, no task of its own). It never
// waits: a sample is skipped and counted while the loop task holds the lock, CHIP's counts are read only when CHIP's
// stack lock is free (every 300 ms), the largest-block walk runs at most every 200 ms. It only reads ESP-IDF's heap
// statistics. Static RAM below 1 KB; the tables (about 6.9 KB) are 32-bit words in IRAM, unused by the dual-core
// firmware (DRAM only if that allocation fails: "tables" in the summary).
#include "mmdiag.h"

#include <Arduino.h>
#include <WebServer.h>
#include <algorithm>
#include <errno.h>
#include <atomic>
#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#if ORCON_MATTER
#include "orcon_matter.h"
#endif

namespace mmdiag {
namespace {
constexpr uint32_t k8 = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
constexpr unsigned kCores = portNUM_PROCESSORS;
constexpr unsigned kPhases = 24;   // boot steps plus every minute of a 15-minute trial
constexpr unsigned kLows = 32, kLowW = 9;     // ring: the last 32 logged lows, i.e. the deepest ones
constexpr unsigned kEvents = 64, kEvW = 4;    // the first 64 CHIP events: the boot window matters most
constexpr unsigned kLine = 480, kLineW = 2;   // every 500 ms: the first 240 s
constexpr uint32_t kLowStep = 512;            // a low is logged once min8 lies this far below the last logged one
// Entries per reply page, each page well below the 3,072 B response buffer.
constexpr unsigned kHours = 48, kHourW = 7;   // ring: the last 48 whole hours of daily use (beta 3, owner 12-14)
constexpr unsigned kPhasePage = 8, kLowPage = 12, kEventPage = 32, kLinePage = 100, kHourPage = 16;
constexpr uint32_t kSendMs = 2000;            // the most one reply may take of the loop task (its watch restarts at 20 s)
// Below this much free 8-bit heap the export waits (Codex R4-07): its reply needs lwIP buffers. The QEMU fixture showed
// every page complete just above it (fixture command H); a deferred page is told apart from a missing one (503).
constexpr uint32_t kExportFloor = 24 * 1024;

// 32-bit words only (no memcpy/memset on them): the dual-core ESP32 takes no byte or half-word access to IRAM.
struct Table {
    volatile uint32_t* w = nullptr;
    bool iram = false;
    bool alloc(size_t words, char test) {   // test (fixture only): 'd' no IRAM, 'f' no memory at all
        // IRAM only where such a block exists: the expected fallback to DRAM is never a failed allocation, so the
        // allocator's failure count stays about real failures (Codex R3-09)
        constexpr uint32_t ic = MALLOC_CAP_EXEC | MALLOC_CAP_32BIT;
        void* p = test || heap_caps_get_largest_free_block(ic) < words * 4 ? nullptr : heap_caps_malloc(words * 4, ic);
        iram = p != nullptr;
        if (!p && test != 'f') p = heap_caps_malloc(words * 4, k8);
        w = static_cast<volatile uint32_t*>(p);
        for (size_t i = 0; w && i < words; ++i) w[i] = 0;
        return w != nullptr;
    }
};

struct Counters { uint8_t fabrics, subs, reads, caseActive, caseEst, caseOther, pase; };
struct Phase {
    const char* name;
    uint32_t t0, t1, observedLow, largestLow, min8Start, min8End;
    uint16_t cpuMax[2], cpuAvg[2];
};

SemaphoreHandle_t g_lock;              // the timer (try-lock only) and the loop task (phase changes, replies)
esp_timer_handle_t g_timer;
std::atomic<bool> g_on{false};
const char* g_fail = "not-started";
Phase g_phase[kPhases];                // under g_lock
std::atomic<unsigned> g_phases{0};     // also read by the CHIP task (the phase of an event)
unsigned g_ignored;                    // boundaries after the 16th phase (the last one stays open)
Table g_low, g_ev, g_line, g_hour;
// The hour being collected (under g_lock): lowest free8 (every sample), lowest largest block (a walk every 10 s), CPU
// average and peak (per second), CHIP sessions and subscriptions, HomeKit connections (pushed by note()).
struct Hour { uint32_t start, freeLow, largestLow, cpuSum, cpuN; uint16_t cpuMax; uint8_t caseMax, subsMax, hapMax; };
Hour g_h{0, UINT32_MAX, UINT32_MAX, 0, 0, 0, 0, 0, 0};
unsigned g_hours;                      // completed hours (under g_lock)
std::atomic<uint32_t> g_noteHap{0}, g_noteWifi{0}, g_noteCmds{0}, g_noteRefused{0}, g_noteAlloc{0};
unsigned g_lows;                       // under g_lock
uint32_t g_deepest[kLowW];             // under g_lock: the sample at the lowest min8 seen
uint32_t g_lastLogged = UINT32_MAX, g_observed = UINT32_MAX, g_lastWalkMs, g_lastLargest;
std::atomic<unsigned> g_lineCount{0};  // published after the slot's words
std::atomic<unsigned> g_events{0};     // single producer (the CHIP task): published after the slot's words
std::atomic<uint32_t> g_evDropped{0}, g_tick{0}, g_skipped{0}, g_chipWait{0}, g_chipMiss{0}, g_cbMaxUs{0};
std::atomic<uint32_t> g_cbHist[4];     // callback durations: < 1 ms, < 10 ms, < 100 ms, longer (the sampling period)
uint32_t g_fmtMaxUs, g_sendMaxUs, g_sendFailed, g_replies, g_deferred;   // the loop task only (serve)
int g_allocHook = -1;                  // the allocator's failure hook: -1 not reported, 0 refused, 1 registered
Counters g_now, g_max;                 // under g_lock
uint32_t g_nowMs;
bool g_have;
uint16_t g_cpu[2];                     // permille, the last whole second (under g_lock)
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
uint64_t g_cpuT, g_phaseSpan, g_phaseIdle[2];
uint32_t g_idle[2];
#endif
char g_elf[17];                        // the first 16 hex of this image's ELF SHA-256 (esp_app_desc)

uint32_t min8() { return uint32_t(heap_caps_get_minimum_free_size(k8)); }

void cpuSecond(Phase& p) {   // lock held
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    const uint64_t t = esp_timer_get_time();
    const uint64_t span = t - g_cpuT;
    for (unsigned i = 0; i < kCores; ++i) {
        const uint32_t idle = uint32_t(ulTaskGetIdleRunTimeCounterForCore(BaseType_t(i)));
        const uint32_t d = idle - g_idle[i];   // 32-bit microseconds wrap every 71 min: the difference does not
        g_idle[i] = idle;
        if (g_cpuT && span) {
            g_cpu[i] = uint16_t(d >= span ? 0 : 1000 - uint64_t(d) * 1000 / span);
            g_phaseIdle[i] += d;
            p.cpuMax[i] = std::max(p.cpuMax[i], g_cpu[i]);
        }
    }
    if (g_cpuT) g_phaseSpan += span;
    g_cpuT = t;
#else
    (void)p;
#endif
}

uint8_t ageDs(uint32_t now) { return !g_have ? 255 : uint8_t(std::min<uint32_t>((now - g_nowMs) / 100, 254)); }

void sample(void*) {
    const int64_t start = esp_timer_get_time();
    if (xSemaphoreTake(g_lock, 0) != pdTRUE) { g_skipped.fetch_add(1, std::memory_order_relaxed); return; }
    const uint32_t now = millis();
    const uint32_t tick = g_tick.fetch_add(1, std::memory_order_relaxed) + 1;
    Phase& p = g_phase[g_phases.load(std::memory_order_relaxed) - 1];
    const uint32_t free8 = heap_caps_get_free_size(k8);
    g_observed = std::min(g_observed, free8);
    p.observedLow = std::min(p.observedLow, free8);
#if ORCON_MATTER
    if (tick % 3 == 0) {
        orcon_matter::ChipCounters c;
        if (!orcon_matter::serverReadySeen()) {
            g_chipWait.fetch_add(1, std::memory_order_relaxed);   // Matter's server not up yet: nothing to count
        } else if (orcon_matter::chipCounters(c)) {
            g_now = {c.fabrics, c.subscriptions, c.reads, c.caseActive, c.caseEstablishing, c.caseOther, c.pase};
            g_nowMs = now; g_have = true;
            uint8_t* m = &g_max.fabrics; const uint8_t* v = &g_now.fabrics;
            for (unsigned i = 0; i < sizeof(Counters); ++i) m[i] = std::max(m[i], v[i]);
        } else {
            g_chipMiss.fetch_add(1, std::memory_order_relaxed);   // CHIP held its lock: skipped, never waited for
        }
    }
#endif
    if (tick % 10 == 0) cpuSecond(p);
    g_h.freeLow = std::min(g_h.freeLow, free8);
    if (tick % 10 == 0) {   // the hour: once a second
        unsigned busy = 0;
        for (unsigned i = 0; i < kCores; ++i) busy += g_cpu[i];
        busy /= kCores;
        g_h.cpuSum += busy; ++g_h.cpuN; g_h.cpuMax = std::max<uint16_t>(g_h.cpuMax, uint16_t(busy));
        g_h.caseMax = std::max(g_h.caseMax, g_now.caseActive); g_h.subsMax = std::max(g_h.subsMax, g_now.subs);
        g_h.hapMax = std::max<uint8_t>(g_h.hapMax, uint8_t(std::min<uint32_t>(g_noteHap.load(std::memory_order_relaxed), 255)));
        if (tick % 100 == 0) g_h.largestLow = std::min<uint32_t>(g_h.largestLow, heap_caps_get_largest_free_block(k8));
        if (now - g_h.start >= 3600000u) {   // a whole hour: into the ring (32-bit words), then a new one
            const auto c16 = [](std::atomic<uint32_t>& a) { return std::min<uint32_t>(a.load(std::memory_order_relaxed), 0xffff); };
            const uint32_t avg = g_h.cpuN ? g_h.cpuSum / g_h.cpuN : 0;
            const uint32_t e[kHourW] = {g_hours + 1, g_h.freeLow, g_h.largestLow == UINT32_MAX ? 0 : g_h.largestLow,
                (avg & 0xfff) | uint32_t(g_h.cpuMax & 0xfff) << 12 | uint32_t(g_h.caseMax) << 24,
                uint32_t(g_h.subsMax) | uint32_t(g_h.hapMax) << 8 | c16(g_noteWifi) << 16,
                c16(g_noteCmds) | c16(g_noteRefused) << 16, g_noteAlloc.load(std::memory_order_relaxed)};
            volatile uint32_t* r = g_hour.w + (g_hours % kHours) * kHourW;
            for (unsigned i = 0; i < kHourW; ++i) r[i] = e[i];
            ++g_hours;
            g_h = {g_h.start + 3600000u, free8, UINT32_MAX, 0, 0, 0, 0, 0, 0};
        }
    }
    const uint32_t low = min8();
    const bool deeper = !g_deepest[0] || low < g_deepest[1];
    const bool lowDue = low + kLowStep <= g_lastLogged;
    const unsigned lineCount = g_lineCount.load(std::memory_order_relaxed);
    const bool lineDue = tick % 5 == 0 && lineCount < kLine;
    if (lineDue || ((deeper || lowDue) && now - g_lastWalkMs >= 200)) {
        g_lastLargest = heap_caps_get_largest_free_block(k8);
        g_lastWalkMs = now;
        p.largestLow = std::min(p.largestLow, g_lastLargest);
    }
    if (lineDue) {
        volatile uint32_t* e = g_line.w + lineCount * kLineW;
        e[0] = now;
        e[1] = std::min<uint32_t>(free8 / 4, 0xffff) | std::min<uint32_t>(g_lastLargest / 4, 0xffff) << 16;
        g_lineCount.store(lineCount + 1, std::memory_order_release);
    }
    if (deeper || lowDue) {
        const uint32_t e[kLowW] = {now, low, free8, g_lastLargest, now - g_lastWalkMs,
            uint32_t(g_now.fabrics) | uint32_t(g_now.subs) << 8 | uint32_t(g_now.reads) << 16 | uint32_t(g_now.caseActive) << 24,
            uint32_t(g_now.caseEst) | uint32_t(g_now.caseOther) << 8 | uint32_t(g_now.pase) << 16 | uint32_t(ageDs(now)) << 24,
            uint32_t(g_phases.load(std::memory_order_relaxed) - 1) | uint32_t(g_cpu[0] & 0xfff) << 8 | uint32_t(g_cpu[1] & 0xfff) << 20,
            g_observed};
        if (deeper) memcpy(g_deepest, e, sizeof e);   // DRAM
        if (lowDue) {
            volatile uint32_t* r = g_low.w + (g_lows % kLows) * kLowW;
            for (unsigned i = 0; i < kLowW; ++i) r[i] = e[i];
            ++g_lows;
            g_lastLogged = low;
        }
    }
    xSemaphoreGive(g_lock);
    const uint32_t us = uint32_t(esp_timer_get_time() - start);
    g_cbHist[us < 1000 ? 0 : us < 10000 ? 1 : us < 100000 ? 2 : 3].fetch_add(1, std::memory_order_relaxed);
    uint32_t prev = g_cbMaxUs.load(std::memory_order_relaxed);
    while (us > prev && !g_cbMaxUs.compare_exchange_weak(prev, us, std::memory_order_relaxed)) {}
}

void chipEvent(uint8_t kind, uint8_t arg, uint8_t fabric) {   // the CHIP task only (orcon_matter::setDiagSink)
    if (!g_on.load(std::memory_order_acquire)) return;
    const unsigned i = g_events.load(std::memory_order_relaxed);   // one producer: no other writer of g_events
    if (i >= kEvents) { g_evDropped.fetch_add(1, std::memory_order_relaxed); return; }
    volatile uint32_t* e = g_ev.w + i * kEvW;
    e[0] = millis();
    e[1] = uint32_t(kind) | uint32_t(arg) << 8 | uint32_t(fabric) << 16 |
           uint32_t(g_phases.load(std::memory_order_relaxed) - 1) << 24;
    e[2] = heap_caps_get_free_size(k8);
    e[3] = min8();
    g_events.store(i + 1, std::memory_order_release);   // published only now
}

// One bounded JSON page in the caller's buffer: any overflow turns the reply into a 500, never a truncated body.
struct Out {
    char* b;
    size_t cap, n = 0;
    bool ok = true;
    void f(const char* fmt, ...) __attribute__((format(printf, 2, 3))) {
        if (!ok) return;
        va_list a; va_start(a, fmt);
        const int k = vsnprintf(b + n, cap - n, fmt, a);
        va_end(a);
        if (k < 0 || size_t(k) >= cap - n) ok = false; else n += size_t(k);
    }
};

void counters(Out& o, const Counters& c) {
    o.f("{\"fabrics\":%u,\"subs\":%u,\"reads\":%u,\"case\":%u,\"case_est\":%u,\"case_other\":%u,\"pase\":%u}", c.fabrics,
        c.subs, c.reads, c.caseActive, c.caseEst, c.caseOther, c.pase);
}
void caps(Out& o, const char* name, uint32_t cap, bool last) {
    o.f("\"%s\":{\"free\":%u,\"largest\":%u,\"total\":%u}%s", name, unsigned(heap_caps_get_free_size(cap)),
        unsigned(heap_caps_get_largest_free_block(cap)), unsigned(heap_caps_get_total_size(cap)), last ? "" : ",");
}
constexpr const char* kLowFields = "ms,min8,free8,largest,largest_age_ms,fabrics,subs,reads,case,case_est,case_other,"
                                   "pase,counts_age_ds,phase,cpu0,cpu1,observed_low";
void low(Out& o, const uint32_t (&e)[kLowW]) {
    o.f("[%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u]", unsigned(e[0]), unsigned(e[1]), unsigned(e[2]),
        unsigned(e[3]), unsigned(e[4]), unsigned(e[5] & 0xff), unsigned(e[5] >> 8 & 0xff), unsigned(e[5] >> 16 & 0xff),
        unsigned(e[5] >> 24), unsigned(e[6] & 0xff), unsigned(e[6] >> 8 & 0xff), unsigned(e[6] >> 16 & 0xff),
        unsigned(e[6] >> 24), unsigned(e[7] & 0xff), unsigned(e[7] >> 8 & 0xfff), unsigned(e[7] >> 20), unsigned(e[8]));
}

void summary(Out& o, unsigned allocFailures, unsigned allocLastSize) {
    xSemaphoreTake(g_lock, portMAX_DELAY);   // one consistent copy of the small state
    const uint32_t now = millis();
    const Counters cnow = g_now, cmax = g_max;
    const int age = g_have ? int(now - std::min(now, g_nowMs)) : -1;
    const uint16_t cpu0 = g_cpu[0], cpu1 = g_cpu[1];
    const uint32_t observed = g_observed;
    const unsigned lows = g_lows, ignored = g_ignored;
    uint32_t deepest[kLowW];
    memcpy(deepest, g_deepest, sizeof deepest);
    xSemaphoreGive(g_lock);
    o.f("{\"v\":3,\"variant\":\"%s\",\"elf\":\"%s\",\"on\":%s,\"fail\":\"%s\",\"uptime_ms\":%u,\"cores\":%u,"
        "\"tables\":{\"lows\":\"%s\",\"events\":\"%s\",\"line\":\"%s\"},", ORCON_MM_VARIANT, g_elf,
        g_on.load() ? "true" : "false", g_fail, unsigned(now), kCores, g_low.iram ? "iram" : "dram",
        g_ev.iram ? "iram" : "dram", g_line.iram ? "iram" : "dram");
    o.f("\"min8_is\":\"sum of regional lows since boot (ESP-IDF, unchanged)\",\"free8\":%u,\"min8\":%u,\"observed_low\":%u,"
        "\"largest8\":%u,\"alloc_failures\":%u,\"alloc_last_failed\":%u,\"alloc_hook\":%d,\"caps\":{", unsigned(heap_caps_get_free_size(k8)),
        unsigned(min8()), unsigned(observed), unsigned(heap_caps_get_largest_free_block(k8)), allocFailures, allocLastSize, g_allocHook);
    caps(o, "dram8", k8, false);
    caps(o, "internal", MALLOC_CAP_INTERNAL, false);
    caps(o, "iram32", MALLOC_CAP_INTERNAL | MALLOC_CAP_EXEC, false);
    caps(o, "dma", MALLOC_CAP_DMA, false);
    caps(o, "rtc", MALLOC_CAP_RTCRAM, true);
    o.f("},\"timer\":{\"ticks\":%u,\"skipped\":%u,\"chip_wait\":%u,\"chip_miss\":%u,\"cb_max_us\":%u,\"cb_hist\":[%u,%u,%u,%u]},"
        "\"reply\":{\"count\":%u,\"format_max_us\":%u,\"send_max_us\":%u,\"send_failed\":%u,\"send_limit_ms\":%u,"
        "\"deferred\":%u,\"floor\":%u},"
        "\"chip_age_ms\":%d,\"chip\":", unsigned(g_tick.load()), unsigned(g_skipped.load()), unsigned(g_chipWait.load()), unsigned(g_chipMiss.load()),
        unsigned(g_cbMaxUs.load()), unsigned(g_cbHist[0].load()), unsigned(g_cbHist[1].load()), unsigned(g_cbHist[2].load()),
        unsigned(g_cbHist[3].load()), unsigned(g_replies), unsigned(g_fmtMaxUs), unsigned(g_sendMaxUs), unsigned(g_sendFailed),
        unsigned(kSendMs), unsigned(g_deferred), unsigned(kExportFloor), age);
    counters(o, cnow);
    o.f(",\"chip_max\":");
    counters(o, cmax);
    o.f(",\"cpu\":[%u,%u],\"phases\":%u,\"phases_ignored\":%u,\"lows_logged\":%u,\"events\":%u,\"events_dropped\":%u,"
        "\"line_count\":%u,\"low_fields\":\"%s\",\"deepest\":", cpu0, cpu1, g_phases.load(), ignored, lows,
        std::min(g_events.load(std::memory_order_acquire), kEvents), unsigned(g_evDropped.load()),
        g_lineCount.load(std::memory_order_acquire), kLowFields);
    low(o, deepest);
    o.f(",\"stacks\":{");
    // Only tasks no other task can end while this reply (the loop task) reads them (Codex R2-04), checked on the linked
    // image (every caller of vTaskDelete, mdns_free, esp_wifi_deinit, esp_timer_deinit, esp_event_loop_delete* and
    // StopEventLoopTask): none of these can end after startup, except CHIP, which esp_matter::start's error paths stop
    // (read only after the server came up). Left out: hap-loop and httpd (hap_stop lets them delete themselves after it
    // returned), mdns (freed by hap_stop), wifi (WiFiGenericClass::mode deinitialises it), arduino_events (ends itself
    // without its queue) and uart_event_task.
    static const char* const tasks[] = {"loopTask", "IDLE0", "IDLE1", "ipc0", "ipc1", "esp_timer", "Tmr Svc", "sys_evt",
        "tiT", "CHIP", "orcon_mtr", "ramses_rx", "loop_watch"};
    constexpr size_t kTasks = sizeof tasks / sizeof *tasks;
    TaskHandle_t handles[kTasks] = {};
    for (size_t i = 0; i < kTasks; ++i)
#if ORCON_MATTER
        if (strcmp(tasks[i], "CHIP") || orcon_matter::serverReadySeen())
#endif
        handles[i] = xTaskGetHandle(tasks[i]);
    bool any = false;
    for (size_t i = 0; i < kTasks; ++i)
        if (handles[i]) {
            o.f("%s\"%s\":%u", any ? "," : "", tasks[i], unsigned(uxTaskGetStackHighWaterMark(handles[i])));
            any = true;
        }
    o.f("}");
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS && CONFIG_FREERTOS_USE_TRACE_FACILITY
    // CPU time of the same tasks since boot (esp_timer microseconds, a 32-bit counter: wraps after 71.6 min)
    o.f(",\"run_ms\":{");
    any = false;
    for (size_t i = 0; i < kTasks; ++i)
        if (handles[i]) {
            TaskStatus_t s;
            vTaskGetInfo(handles[i], &s, pdFALSE, eRunning);   // a given state is not looked up
            o.f("%s\"%s\":%u", any ? "," : "", tasks[i], unsigned(s.ulRunTimeCounter / 1000));
            any = true;
        }
    o.f("}");
#endif
#if ORCON_MATTER
    orcon_matter::refreshResumeInfo();
    orcon_matter::ResumeInfo r;
    if (orcon_matter::resumeInfo(r))
        o.f(",\"resume\":{\"stored\":%u,\"bytes\":%u,\"age_ms\":%u}", r.stored, r.bytes,
            unsigned(now - std::min(now, r.readMs)));
#endif
    o.f(",\"tasks\":%u}", unsigned(uxTaskGetNumberOfTasks()));
}

void phasesPart(Out& o, unsigned from, unsigned& next) {
    const unsigned total = g_phases.load(), end = std::min(total, from + kPhasePage);
    next = end < total ? end : 0;
    o.f("{\"total\":%u,\"from\":%u,\"phases\":[", total, from);
    for (unsigned i = from; i < end; ++i) {
        xSemaphoreTake(g_lock, portMAX_DELAY);
        Phase p = g_phase[i];
        if (!p.t1) p.min8End = min8();   // the open phase: min8 so far
        xSemaphoreGive(g_lock);
        o.f("%s{\"p\":\"%s\",\"t0\":%u,\"t1\":%u,\"observed_low\":%u,\"largest_low\":%u,\"min8_start\":%u,\"min8_end\":%u,"
            "\"cpu_max\":[%u,%u],\"cpu_avg\":[%u,%u]}", i > from ? "," : "", p.name, unsigned(p.t0), unsigned(p.t1),
            unsigned(p.observedLow), unsigned(p.largestLow), unsigned(p.min8Start), unsigned(p.min8End), p.cpuMax[0],
            p.cpuMax[1], p.cpuAvg[0], p.cpuAvg[1]);
    }
    o.f("]}");
}

void lowsPart(Out& o, unsigned from, unsigned& next) {
    xSemaphoreTake(g_lock, portMAX_DELAY);
    const unsigned lows = g_lows;
    xSemaphoreGive(g_lock);
    const unsigned first = lows > kLows ? lows - kLows : 0, start = std::max(first, from), end = std::min(lows, start + kLowPage);
    next = end < lows ? end : 0;
    o.f("{\"total\":%u,\"first_kept\":%u,\"from\":%u,\"fields\":\"%s\",\"lows\":[", lows, first, start, kLowFields);
    bool any = false;
    for (unsigned i = start; i < end; ++i) {
        uint32_t e[kLowW];
        xSemaphoreTake(g_lock, portMAX_DELAY);
        const bool kept = g_lows - i <= kLows;   // not overwritten by a newer low meanwhile
        for (unsigned k = 0; k < kLowW; ++k) e[k] = g_low.w[(i % kLows) * kLowW + k];
        xSemaphoreGive(g_lock);
        if (!kept) continue;
        if (any) o.f(",");
        low(o, e);
        any = true;
    }
    o.f("]}");
}

void eventsPart(Out& o, unsigned from, unsigned& next) {
    const unsigned total = std::min(g_events.load(std::memory_order_acquire), kEvents);
    const unsigned end = std::min(total, from + kEventPage);
    next = end < total ? end : 0;
    o.f("{\"total\":%u,\"dropped\":%u,\"from\":%u,\"fields\":\"ms,kind,arg,fabric,phase,free8,min8\",\"kinds\":\"1 session up "
        "(arg 1 PASE, 2 CASE), 2 subscription established or resumed (arg active now), 3 subscription ended (arg active "
        "now), 4 Matter server ready\",\"events\":[", total, unsigned(g_evDropped.load()), from);
    for (unsigned i = from; i < end; ++i) {
        const volatile uint32_t* e = g_ev.w + i * kEvW;
        const uint32_t ms = e[0], a = e[1], free8 = e[2], low = e[3];
        o.f("%s[%u,%u,%u,%u,%u,%u,%u]", i > from ? "," : "", unsigned(ms), unsigned(a & 0xff), unsigned(a >> 8 & 0xff),
            unsigned(a >> 16 & 0xff), unsigned(a >> 24), unsigned(free8), unsigned(low));
    }
    o.f("]}");
}

void linePart(Out& o, unsigned from, unsigned& next) {
    const unsigned total = g_lineCount.load(std::memory_order_acquire), end = std::min(total, from + kLinePage);
    next = end < total ? end : 0;
    o.f("{\"total\":%u,\"from\":%u,\"fields\":\"ms,free8,largest\",\"line\":[", total, from);
    for (unsigned i = from; i < end; ++i) {
        const volatile uint32_t* e = g_line.w + i * kLineW;
        const uint32_t ms = e[0], v = e[1];
        o.f("%s[%u,%u,%u]", i > from ? "," : "", unsigned(ms), unsigned(v & 0xffff) * 4u, unsigned(v >> 16) * 4u);
    }
    o.f("]}");
}
}  // namespace

// A failed setup keeps nothing: "on" stays false, the reply names the step, the firmware runs as without diagnostics.
// The last 48 whole hours, oldest first, and the hour so far. Cumulative since boot: wifi outages, commands, refusals,
// allocation failures (a difference between two rows is that hour's count).
void hoursPart(Out& o, unsigned from, unsigned& next) {
    xSemaphoreTake(g_lock, portMAX_DELAY);
    const unsigned hours = g_hours;
    const Hour h = g_h;
    xSemaphoreGive(g_lock);
    const unsigned first = hours > kHours ? hours - kHours : 0, start = std::max(first, from), end = std::min(hours, start + kHourPage);
    next = end < hours ? end : 0;
    o.f("{\"total\":%u,\"first_kept\":%u,\"from\":%u,\"fields\":\"hour,free8_low,largest_low,cpu_avg,cpu_max,case_max,"
        "subs_max,hap_max,wifi_outages,commands,refused,alloc_failures\",\"now\":[%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u],\"hours\":[",
        hours, first, start, hours + 1, unsigned(h.freeLow), unsigned(h.largestLow == UINT32_MAX ? 0 : h.largestLow),
        unsigned(h.cpuN ? h.cpuSum / h.cpuN : 0), unsigned(h.cpuMax), unsigned(h.caseMax), unsigned(h.subsMax), unsigned(h.hapMax),
        unsigned(g_noteWifi.load()), unsigned(g_noteCmds.load()), unsigned(g_noteRefused.load()), unsigned(g_noteAlloc.load()));
    for (unsigned i = start; i < end; ++i) {
        uint32_t w[kHourW];
        xSemaphoreTake(g_lock, portMAX_DELAY);
        const volatile uint32_t* r = g_hour.w + (i % kHours) * kHourW;
        for (unsigned k = 0; k < kHourW; ++k) w[k] = r[k];
        xSemaphoreGive(g_lock);
        o.f("%s[%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u]", i > start ? "," : "", unsigned(w[0]), unsigned(w[1]), unsigned(w[2]),
            unsigned(w[3] & 0xfff), unsigned(w[3] >> 12 & 0xfff), unsigned(w[3] >> 24), unsigned(w[4] & 0xff),
            unsigned(w[4] >> 8 & 0xff), unsigned(w[4] >> 16), unsigned(w[5] & 0xffff), unsigned(w[5] >> 16), unsigned(w[6]));
    }
    o.f("]}");
}

void release(const char* step) {
    for (Table* t : {&g_low, &g_ev, &g_line, &g_hour}) { heap_caps_free(const_cast<uint32_t*>(t->w)); t->w = nullptr; t->iram = false; }
    if (g_lock) vSemaphoreDelete(g_lock);
    g_lock = nullptr;
    g_fail = step;
}

// Header and body straight from the caller's buffer under one absolute deadline (Codex R2-04, R3-03), checked before
// every send, also after a partial one: the loop task spends at most kSendMs plus one non-blocking send and one 10 ms
// wait here. No String copy of the body (about 3 KB of heap at the moment of measuring). A reply cut off by the
// deadline or an error closes the connection, so the reader sees a short body, never a wrong one.
bool sendJson(WebServer& web, int code, const char* body, size_t n) {
    char head[160];
    const int h = snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\nContent-Length: %u\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n", code, code == 200 ? "OK" : "Error", unsigned(n));
    NetworkClient& c = web.client();
    const int fd = c.fd();
    const int64_t t0 = esp_timer_get_time(), until = t0 + int64_t(kSendMs) * 1000;
    bool ok = fd >= 0 && h > 0 && size_t(h) < sizeof head;
    const char* part[2] = {head, body};
    size_t left[2] = {ok ? size_t(h) : 0, ok ? n : 0};
    for (unsigned i = 0; ok && i < 2; ++i)
        while (left[i]) {
            if (esp_timer_get_time() >= until) { ok = false; break; }
            const int r = ::send(fd, part[i], left[i], MSG_DONTWAIT);
            if (r > 0) { part[i] += r; left[i] -= size_t(r); continue; }
            if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) { ok = false; break; }
            vTaskDelay(pdMS_TO_TICKS(10));   // nothing taken now (0, EAGAIN, EINTR): again, until the deadline
        }
    if (!ok) { ++g_sendFailed; c.stop(); }
    g_sendMaxUs = std::max(g_sendMaxUs, uint32_t(esp_timer_get_time() - t0));
    ++g_replies;
    return ok;
}

void setAllocHook(bool registered) { g_allocHook = registered ? 1 : 0; }
void note(unsigned hapConnections, unsigned wifiOutages, unsigned commands, unsigned refused, unsigned allocFailures) {
    g_noteHap.store(hapConnections, std::memory_order_relaxed); g_noteWifi.store(wifiOutages, std::memory_order_relaxed);
    g_noteCmds.store(commands, std::memory_order_relaxed); g_noteRefused.store(refused, std::memory_order_relaxed);
    g_noteAlloc.store(allocFailures, std::memory_order_relaxed);
}

void begin(char test) {
    const esp_app_desc_t* d = esp_app_get_description();
    for (unsigned i = 0; i < 8; ++i) snprintf(g_elf + 2 * i, 3, "%02x", d->app_elf_sha256[i]);
    if (!(g_lock = xSemaphoreCreateMutex())) return release("mutex");
    if (!g_low.alloc(kLows * kLowW, test == 'f' ? 'd' : test) || !g_ev.alloc(kEvents * kEvW, test) ||
        !g_line.alloc(kLine * kLineW, test) || !g_hour.alloc(kHours * kHourW, test))
        return release("tables");
    const esp_timer_create_args_t args{sample, nullptr, ESP_TIMER_TASK, "mmdiag", true};
    if (esp_timer_create(&args, &g_timer) != ESP_OK) return release("timer");
    const uint32_t now = millis(), low = min8(), free8 = heap_caps_get_free_size(k8);
    g_phase[0] = {"boot", now, 0, free8, uint32_t(heap_caps_get_largest_free_block(k8)), low, 0, {0, 0}, {0, 0}};
    g_phases.store(1);
    g_observed = free8;
    g_h.start = now;
    if (esp_timer_start_periodic(g_timer, 100 * 1000) != ESP_OK) { esp_timer_delete(g_timer); return release("timer-start"); }
    g_fail = "";
    g_on.store(true, std::memory_order_release);
#if ORCON_MATTER
    orcon_matter::setDiagSink(chipEvent);
#endif
}

void phase(const char* name) {
    if (!g_on.load()) return;
    xSemaphoreTake(g_lock, portMAX_DELAY);
    const unsigned n = g_phases.load(std::memory_order_relaxed);
    if (n == kPhases) {
        ++g_ignored;                    // the last phase stays open
    } else {
        const uint32_t now = millis(), low = min8(), free8 = heap_caps_get_free_size(k8);
        const uint32_t largest = heap_caps_get_largest_free_block(k8);
        Phase& p = g_phase[n - 1];
        p.t1 = now;
        p.min8End = low;
        p.observedLow = std::min(p.observedLow, free8);
        p.largestLow = std::min(p.largestLow, largest);
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
        for (unsigned i = 0; i < kCores; ++i)
            p.cpuAvg[i] = uint16_t(g_phaseSpan && g_phaseIdle[i] < g_phaseSpan ? 1000 - g_phaseIdle[i] * 1000 / g_phaseSpan : 0);
        g_phaseSpan = 0; g_phaseIdle[0] = g_phaseIdle[1] = 0;
#endif
        g_phase[n] = {name, now, 0, free8, largest, low, 0, {0, 0}, {0, 0}};
        g_phases.store(n + 1, std::memory_order_relaxed);
    }
    xSemaphoreGive(g_lock);
}

size_t format(const char* part, unsigned from, char* buf, size_t cap, unsigned allocFailures, unsigned allocLastSize,
              unsigned* next) {
    Out o{buf, cap};
    unsigned n = 0;
    if (!g_on.load()) o.f("{\"v\":3,\"on\":false,\"fail\":\"%s\"}", g_fail);
    else if (!strcmp(part, "phases")) phasesPart(o, from, n);
    else if (!strcmp(part, "lows")) lowsPart(o, from, n);
    else if (!strcmp(part, "events")) eventsPart(o, from, n);
    else if (!strcmp(part, "line")) linePart(o, from, n);
    else if (!strcmp(part, "hours")) hoursPart(o, from, n);
    else summary(o, allocFailures, allocLastSize);
    if (next) *next = n;
    return o.ok ? o.n : 0;
}

void serve(WebServer& web, char* buf, size_t cap, unsigned allocFailures, unsigned allocLastSize) {
    if (heap_caps_get_free_size(k8) < kExportFloor) {   // R4-07: wait for headroom, say so
        static const char kLow[] = "{\"error\":\"deferred-low-heap\"}";
        ++g_deferred;
        sendJson(web, 503, kLow, sizeof kLow - 1);
        return;
    }
    const int64_t t0 = esp_timer_get_time();
    const String part = web.arg("part");
    const size_t n = format(part.c_str(), unsigned(std::max(0L, web.arg("from").toInt())), buf, cap, allocFailures,
                            allocLastSize, nullptr);
    g_fmtMaxUs = std::max(g_fmtMaxUs, uint32_t(esp_timer_get_time() - t0));
    static const char kTooBig[] = "{\"error\":\"diagnostic-size\"}";
    if (n) sendJson(web, 200, buf, n); else sendJson(web, 500, kTooBig, sizeof kTooBig - 1);
}
}  // namespace mmdiag
