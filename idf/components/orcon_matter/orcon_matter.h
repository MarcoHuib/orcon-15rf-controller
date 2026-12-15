#pragma once
#include <stdint.h>
#include <esp_err.h>
#include <sdkconfig.h>   // CONFIG_ORCON_PROBE_CONTROL below
#include "orcon_matter_out.h"
namespace chip { namespace DeviceLayer { struct ChipDeviceEvent; } }
namespace orcon_matter {
void earlyBegin();   // once, at the start of Orcon's setup(): the Matter mailbox and the telemetry task (+ heap monitor)
esp_err_t begin();   // called once, right after Orcon's net::begin(); never blocks the Orcon loop
// The pieces begin() uses, also for a QEMU probe that runs Matter over Ethernet without Orcon:
esp_err_t createModel();   // the bridged fan "Orcon ventilator" (CONFIG_ORCON_MATTER_BRIDGE), or five switches
void onChipEvent(const chip::DeviceLayer::ChipDeviceEvent* e, intptr_t);   // the esp_matter::start() event callback
bool serverReadySeen();   // CHIP posted kServerReady (server and DNS-SD up) this boot
void memWebPublish(const char* line);   // B1-web: the telemetry task's last [mem] line for GET /api/mem
// Running Matter, its state and its identity
bool matterReady();                     // Matter runs: CHIP's server is up and Wi-Fi is Orcon's
const char* matterStateName();          // waiting | starting | ready | failed
void stateJson(Out& o);                 // public GET /api/connect/state: state, step, err, confirm refusals
void setCredentialProviders();          // this controller's own DAC and setup data (orcon_matter_creds.cpp)
bool identityPresent();                 // false: built with the placeholder identity, Matter stays off
const char* manualCode();               // its pairing codes, for the owner's /matter page only
const char* qrCode();
// Orcon's loop task only: Matter requests to Orcon's admission, the unit's own state back to Matter
void serviceControl(uint32_t nowMs);
void controlJson(Out& o);               // the last request and its result, for the owner's GET /api/connect
void pairingEvent(const chip::DeviceLayer::ChipDeviceEvent& event);  // CHIP task
void liveFanJson(Out& o);              // CHIP stack lock held, owner's diagnostic snapshot
void fanCheckJson(Out& o);              // the fan endpoint's first look this boot (new endpoint, stale On/Off)
// The root NodeLabel default, once and only while no label is stored (CHIP task, stack locked; at kServerReady)
const char* applyDefaultNodeLabel();
// Live CHIP counts for the native probe's memory diagnostics (orcon_matter_counters.cpp). Any task; never waits for
// the CHIP stack lock: false when CHIP is busy or not up yet (the caller keeps its last reading).
struct ChipCounters { uint8_t fabrics, subscriptions, reads, caseActive, caseEstablishing, caseOther, pase; };
bool chipCounters(ChipCounters& c);
// The subscriptions persisted for CHIP to resume after a restart: how many keys exist and their total size, nothing
// decoded (CHIP's own iterator deletes an entry it fails to load, even on low memory). Read at kServerReady and again on
// request (refreshResumeInfo: any task, schedules the read on the CHIP task, at most every 10 s).
struct ResumeInfo { uint8_t stored; uint16_t bytes; uint32_t readMs; };
bool resumeInfo(ResumeInfo& r);   // false before the first read
void refreshResumeInfo();
// Event sink of the same diagnostics (nullptr: off, nothing registered). Called in the CHIP task. kind 1: a secure
// session came up (arg: 1 PASE, 2 CASE; both roles, also the device's own CASE for subscription resumption), 2: a
// subscription established or resumed (arg: active subscriptions now), 3: one terminated, 4: kServerReady.
using DiagSink = void (*)(uint8_t kind, uint8_t arg, uint8_t fabric);
void setDiagSink(DiagSink sink);                                     // before esp_matter::start()
void diagChipEvent(const chip::DeviceLayer::ChipDeviceEvent* e);    // from onChipEvent
#if CONFIG_ORCON_PROBE_CONTROL
void probeStarting();                   // QEMU probe only: begin()'s Matter state steps (orcon_matter.cpp)
void probeHandedOver();
#endif
}
class WebServer;
namespace orcon_matter {
void pairingWebBegin(WebServer& s);     // /connect and /api/connect* (orcon_matter_pairing.cpp)
void activationService();               // Orcon's loop task: restart once the owner's activation made an identity
}
