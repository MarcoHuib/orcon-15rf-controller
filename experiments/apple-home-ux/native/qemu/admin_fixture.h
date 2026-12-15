// Fixture side of the management boot (orcon_admin): the owner key proof with the firmware's own key
// file parser (src/owner_key.cpp) on the same mbedTLS primitives as src/owner_store.cpp, and the
// registered owner public key that the runner writes to a test sector (instead of the owner store).
#include <mbedtls/aes.h>
#include <mbedtls/ecp.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/sha256.h>
#include <nvs_flash.h>

#include "admin_boot.h"
#include "admin_https.h"
#include "admin_rtc.h"
#include "tls_identity.h"
#include "../../../../src/owner_key.h"

namespace admin_fixture {
constexpr char hostname[] = "orcon-combined-fixture.local";
constexpr uint8_t owner[32]{1};
char* outside;   // heap, first management boot only: a bank.example certificate from the since destroyed root key

int rng(void*, unsigned char* out, size_t n) { esp_fill_random(out, n); return 0; }
void rnd(uint8_t* out, size_t n) { esp_fill_random(out, n); }
bool pbkdf2(const uint8_t* pw, size_t n, const uint8_t* salt, size_t sn, uint32_t it, uint8_t out[32]) {
    return mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA256, pw, n, salt, sn, it, 32, out) == 0;
}
bool aes(bool enc, const uint8_t key[32], const uint8_t iv[16], const uint8_t* in, size_t n, uint8_t* out) {
    if (n % 16) return false;
    mbedtls_aes_context c;
    mbedtls_aes_init(&c);
    uint8_t v[16];
    memcpy(v, iv, sizeof(v));
    const bool ok = (enc ? mbedtls_aes_setkey_enc(&c, key, 256) : mbedtls_aes_setkey_dec(&c, key, 256)) == 0 &&
                    mbedtls_aes_crypt_cbc(&c, enc ? MBEDTLS_AES_ENCRYPT : MBEDTLS_AES_DECRYPT, n, v, in, out) == 0;
    mbedtls_aes_free(&c);
    ownerkey::wipe(v, sizeof(v));
    return ok;
}
bool pub(const uint8_t d[32], uint8_t q[65]) {
    mbedtls_ecp_group g;
    mbedtls_mpi k;
    mbedtls_ecp_point p;
    mbedtls_ecp_group_init(&g);
    mbedtls_mpi_init(&k);
    mbedtls_ecp_point_init(&p);
    size_t n = 0;
    const bool ok = mbedtls_ecp_group_load(&g, MBEDTLS_ECP_DP_SECP256R1) == 0 && mbedtls_mpi_read_binary(&k, d, 32) == 0 &&
                    mbedtls_ecp_check_privkey(&g, &k) == 0 && mbedtls_ecp_mul(&g, &p, &k, &g.G, rng, nullptr) == 0 &&
                    mbedtls_ecp_point_write_binary(&g, &p, MBEDTLS_ECP_PF_UNCOMPRESSED, &n, q, 65) == 0 && n == 65;
    mbedtls_ecp_point_free(&p);
    mbedtls_mpi_free(&k);
    mbedtls_ecp_group_free(&g);
    return ok;
}
void sha(const uint8_t* in, size_t n, uint8_t out[32]) { mbedtls_sha256(in, n, out, 0); }
const ownerkey::Crypto crypto{pbkdf2, aes, rnd, pub, sha};

bool ownerProof(const char* pem, const char* passphrase) {
    const auto* part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, nullptr);
    uint8_t registered[65], d[32], q[65];
    const bool ok = part && esp_partition_read(part, 0x83000, registered, sizeof(registered)) == ESP_OK &&
                    registered[0] == 4 && !ownerkey::decryptPem(pem, passphrase, crypto, d, q) &&
                    ownerkey::samePub(q, registered);
    ownerkey::wipe(d, sizeof(d));
    return ok;
}
const char* hapState() { return "ready"; }
const char* provision() { return "already-provisioned"; }
const char* reset() {
    puts("COMBINED admin homekit-reset-intent");   // the firmware stores the owner-bound intent here
    return nullptr;
}

// The fixture's test clock (the runner writes it next to the private CA), for certificate validity.
void setClock() {
    const auto* part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, nullptr);
    uint32_t epoch = 0;
    if (part && esp_partition_read(part, 0x81000, &epoch, sizeof(epoch)) == ESP_OK && epoch > 1700000000) {
        timeval clock{time_t(epoch), 0};
        settimeofday(&clock, nullptr);
    }
}

esp_err_t start() {
    setClock();
    const esp_err_t nvs = nvs_flash_init();
    if (nvs != ESP_OK && nvs != ESP_ERR_NVS_NO_FREE_PAGES) return nvs;
    // First management boot: the identity, plus test proof material that the firmware never creates.
    auto* id = new (std::nothrow) tls_identity::Identity;
    if (!id) return ESP_ERR_NO_MEM;
    esp_err_t issued = tls_identity::load(hostname, owner, *id);
    if (issued != ESP_OK && (outside = static_cast<char*>(calloc(1, 900))))
        issued = tls_identity::issue(hostname, owner, *id, outside, 900);
    delete id;
    if (issued != ESP_OK) return issued;
    static const admin_https::Host host{hostname, owner, ownerProof, hapState, provision, reset};
    return admin_https::start(host);
}

void printPublic() {
    auto* id = new (std::nothrow) tls_identity::Identity;
    if (!id || tls_identity::load(hostname, owner, *id) != ESP_OK) { delete id; return; }
    for (const char* pem : {static_cast<const char*>(id->root), static_cast<const char*>(outside ? outside : "")}) {
        for (const char* p = pem; *p; ++p) putchar(*p == '\n' ? '|' : *p);
        putchar('\n');
    }
    mbedtls_platform_zeroize(id, sizeof(*id));
    delete id;
}
}
