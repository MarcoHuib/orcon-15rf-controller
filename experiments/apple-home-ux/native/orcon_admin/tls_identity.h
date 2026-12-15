#pragma once
#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>

// The device's HTTPS identity (RUNTIME-HARDENING-2.md, chapter 7): a server certificate for one hostname
// under a per-device root. The root's private key exists only while it signs that one certificate and is
// never stored, so a trusted Orcon root can never vouch for anything else, even on a client that ignores
// the root's nameConstraints or after someone reads the flash. Renewal therefore means a new root,
// delivered over the still-trusted old channel. Bound to the current owner enrollment: another owner
// (ownership transfer, factory reset) gets a new identity.
namespace tls_identity {
struct Identity {
    char root[900];   // PEM, public: what the owner installs as trusted
    char cert[900];   // PEM, the server certificate
    char key[260];    // PEM, the server key: only this device has it
};
// Existing identity for this owner and hostname, or ESP_ERR_NOT_FOUND.
esp_err_t load(const char* hostname, const uint8_t owner[32], Identity& out);
// A new root and server certificate, stored. outside: proof material for the QEMU test only (a certificate
// for bank.example from the same root); always nullptr in firmware.
esp_err_t issue(const char* hostname, const uint8_t owner[32], Identity& out, char* outside = nullptr, size_t outsideCap = 0);
esp_err_t erase();
// SHA-256 fingerprint of a PEM certificate, "AB:CD:..." (95 characters), as operating systems show it.
bool fingerprint(const char* pem, char out[96]);
}
