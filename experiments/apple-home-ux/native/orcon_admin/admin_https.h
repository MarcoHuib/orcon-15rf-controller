#pragma once
#include <stdint.h>
#include <esp_err.h>

// The owner's HTTPS listener of the management boot (RUNTIME-HARDENING-2.md, chapter 6). Only in that boot:
// it is started after HAP and stopped by the restart that ends the boot. The owner signs in with the
// owner key file and its passphrase, never with the web password that the normal HTTP interface uses.
namespace admin_https {
struct Host {
    const char* hostname;   // the certificate's name and the only accepted Host and Origin
    const uint8_t* owner;   // 32-byte owner binding of the TLS identity
    // The owner key file opens with this passphrase and holds the registered owner key. Slow by design.
    bool (*ownerProof)(const char* pem, const char* passphrase);
    const char* (*hapState)();            // "ready", "setup-required", ... for the page
    const char* (*provisionHomeKit)();    // nullptr: a new setup code and verifier were created on the device
    const char* (*resetHomeKit)();        // nullptr: the owner-bound HomeKit reset runs at the next start
};
esp_err_t start(const Host& host);
void stop();
uint32_t lastActivity();   // ms since boot of the last authenticated owner request (start counts as one)
bool cancelled();          // the owner chose "back to normal", or a HomeKit reset needs the restart
bool busy();               // a login proof or an open pairing window: do not restart now
}
