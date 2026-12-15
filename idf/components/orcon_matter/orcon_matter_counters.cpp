// CHIP's live counts and events for the memory diagnostics of the native probe (experiments/apple-home-ux/native/
// mmdiag.cpp, ORCON_MMDIAG builds). Read-only towards CHIP. Without a sink (every other build) nothing is registered.
#include "orcon_matter.h"

#include <algorithm>
#include <atomic>

#include <app/InteractionModelEngine.h>
#include <app/ReadHandler.h>
#include <app/server/Server.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <lib/support/DefaultStorageKeyAllocator.h>
#include <platform/CHIPDeviceEvent.h>
#include <platform/KeyValueStoreManager.h>
#include <platform/PlatformManager.h>

namespace orcon_matter {
namespace {
std::atomic<DiagSink> g_sink{nullptr};
portMUX_TYPE g_resumeMux = portMUX_INITIALIZER_UNLOCKED;
ResumeInfo g_resume{};
bool g_resumeRead = false;
std::atomic<uint32_t> g_resumeAsked{0};

uint32_t nowMs() { return uint32_t(esp_timer_get_time() / 1000); }

void readResume(intptr_t) {   // CHIP task: key presence and size only (ESP32 KVS, null buffer, read-only; NVS opens a handle)
#if CHIP_CONFIG_PERSIST_SUBSCRIPTIONS
    ResumeInfo r{};
    for (size_t i = 0; i < CHIP_IM_MAX_NUM_SUBSCRIPTIONS; ++i) {   // SimpleSubscriptionResumptionStorage's index keys
        size_t size = 0;
        if (chip::DeviceLayer::PersistedStorage::KeyValueStoreMgr().Get(
                chip::DefaultStorageKeyAllocator::SubscriptionResumption(i).KeyName(), nullptr, 0, &size) != CHIP_NO_ERROR)
            continue;
        if (r.stored < 255) ++r.stored;
        r.bytes = uint16_t(std::min<size_t>(size_t(r.bytes) + size, 65535));
    }
    r.readMs = nowMs();
    taskENTER_CRITICAL(&g_resumeMux);
    g_resume = r;
    g_resumeRead = true;
    taskEXIT_CRITICAL(&g_resumeMux);
#endif
}

uint8_t subscriptions() {   // CHIP task, stack locked
    return uint8_t(chip::app::InteractionModelEngine::GetInstance()->GetNumActiveReadHandlers(
        chip::app::ReadHandler::InteractionType::Subscribe));
}

// The one application callback of CHIP's read handlers (nothing else in esp-matter or Orcon registers one). Only the
// two notifications are used; OnSubscriptionRequested keeps its default (no change to the negotiated intervals).
// OnSubscriptionEstablished also runs for a subscription CHIP resumes after a restart (ReadHandler::OnSubscriptionResumed).
// The fabric of a read handler is private in this CHIP version: subscription events carry 0 there (sessions have it).
class SubscriptionTap final : public chip::app::ReadHandler::ApplicationCallback {
    void OnSubscriptionEstablished(chip::app::ReadHandler&) override {
        if (DiagSink s = g_sink.load()) s(2, subscriptions(), 0);
    }
    void OnSubscriptionTerminated(chip::app::ReadHandler&) override {
        if (DiagSink s = g_sink.load()) s(3, subscriptions(), 0);
    }
} g_tap;
}  // namespace

void setDiagSink(DiagSink sink) { g_sink = sink; }

void diagChipEvent(const chip::DeviceLayer::ChipDeviceEvent* e) {   // CHIP task, stack locked
    DiagSink s = g_sink.load();
    if (!s) return;
    if (e->Type == chip::DeviceLayer::DeviceEventType::kSecureSessionEstablished) {
        s(1, e->SecureSessionEstablished.SecureSessionType, e->SecureSessionEstablished.FabricIndex);   // 1 PASE, 2 CASE
    } else if (e->Type == chip::DeviceLayer::DeviceEventType::kServerReady) {
        chip::app::InteractionModelEngine::GetInstance()->RegisterReadHandlerAppCallback(&g_tap);
        readResume(0);
        s(4, subscriptions(), 0);
    }
}

bool resumeInfo(ResumeInfo& r) {
    taskENTER_CRITICAL(&g_resumeMux);
    r = g_resume;
    const bool read = g_resumeRead;
    taskEXIT_CRITICAL(&g_resumeMux);
    return read;
}

void refreshResumeInfo() {
    if (!g_sink.load() || !serverReadySeen()) return;
    const uint32_t now = nowMs(), last = g_resumeAsked.load();
    if (last && now - last < 10000) return;
    g_resumeAsked = now;
    (void)chip::DeviceLayer::PlatformMgr().ScheduleWork(readResume, 0);
}

bool chipCounters(ChipCounters& c) {
    if (!serverReadySeen()) return false;   // before kServerReady the stack lock may not exist yet
    if (!chip::DeviceLayer::PlatformMgr().TryLockChipStack()) return false;   // never waits: CHIP keeps priority
    auto& server = chip::Server::GetInstance();
    c = {};
    c.fabrics = server.GetFabricTable().FabricCount();
    auto* im = chip::app::InteractionModelEngine::GetInstance();
    c.subscriptions = uint8_t(im->GetNumActiveReadHandlers(chip::app::ReadHandler::InteractionType::Subscribe));
    c.reads = uint8_t(im->GetNumActiveReadHandlers(chip::app::ReadHandler::InteractionType::Read));
    server.GetSecureSessionManager().GetSecureSessions().ForEachSession([&c](chip::Transport::SecureSession* s) {
        if (s->IsPASESession()) ++c.pase;
        else if (s->IsEstablishing()) ++c.caseEstablishing;
        else if (s->IsActiveSession()) ++c.caseActive;
        else ++c.caseOther;   // defunct or pending eviction: still holds its pool slot
        return chip::Loop::Continue;
    });
    chip::DeviceLayer::PlatformMgr().UnlockChipStack();
    return true;
}
}  // namespace orcon_matter
