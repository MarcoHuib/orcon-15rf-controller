#pragma once
#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>

namespace orcon_hap {
struct Setup {
    char id[5];
    uint8_t salt[16];
    uint8_t verifier[384];
};
esp_err_t storeSetup(const Setup& setup, const uint8_t* ownerBinding = nullptr);
esp_err_t provisionLocal(const uint8_t ownerBinding[32]);
esp_err_t checkResetRegion();
// Call at boot before opening HAP, after reading a durable owner reset intent.
esp_err_t eraseResetRegion();
const char* start(bool virtualEthernet = false, const uint8_t* ownerBinding = nullptr);
constexpr uint32_t pairingWindowMs = 120000;
bool openPairWindow(char displayCode[11] = nullptr);
// The X-HM:// setup payload (QR code) for this accessory's setup ID and the given code.
bool setupPayload(const char code[11], char* out, size_t capacity);
// Disposable Ethernet fixture only: its throwaway verifier's code, shown like the firmware's local code.
void setFixtureCode(const char code[11]);
void closePairWindow();
bool pairWindowOpen();
void stop();
void mirror(uint8_t index);
uint8_t takeRequests();
void diagnostics(char* out, size_t capacity);
unsigned connectionsNow();   // controllers connected now (beta 3's hourly history)
// The owner's device-side pairing administration (management boot). Any task except HAP's HTTPD task;
// the SDK changes pairings in that task only (hap-sdk.patch).
struct Controller { char id[64]; bool admin; };
int listControllers(Controller* out, int max);   // number copied, or -1
bool removeController(const char* id);           // HAP Remove Pairing effects; false: unknown or not running
}
