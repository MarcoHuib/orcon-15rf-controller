#include "tls_identity.h"

#include <cstdio>
#include <cstring>
#include <ctime>

#include <esp_random.h>
#include <mbedtls/asn1write.h>
#include <mbedtls/ecp.h>
#include <mbedtls/oid.h>
#include <mbedtls/pem.h>
#include <mbedtls/pk.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>
#include <mbedtls/x509_crt.h>
#include <nvs.h>
extern "C" {
#include <mbedtls/constant_time.h>   // no C++ guards in this mbedTLS version
}

namespace tls_identity {
namespace {
constexpr char space[] = "orcontls";
// Crypto agility: the stored identity names its algorithms. A later suite (for example ML-DSA certificates
// once ESP-IDF 6 and ESP-PQC are adopted; RUNTIME-HARDENING-2.md, chapter 11) is a new label and a new issue()
// branch beside this one: load() refuses an unknown label, the caller issues anew, nothing else changes.
constexpr char suite[] = "p256-ecdsa-sha256/1";
constexpr uint32_t validityDays = 824;   // Apple accepts at most 825 days for a TLS server certificate

int rng(void*, unsigned char* out, size_t n) {
    esp_fill_random(out, n);
    return 0;
}

bool newKey(mbedtls_pk_context& key) {
    return mbedtls_pk_setup(&key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) == 0 &&
           mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(key), rng, nullptr) == 0;
}

// nameConstraints: permitted dNSName <host>; every IPv4 and IPv6 address excluded. Defence in depth: the
// root key is gone after issue(), so these only matter on clients that enforce them anyway.
size_t constraints(uint8_t* out, const char* name) {
    const size_t n = strlen(name);
    const uint8_t permitted[] = {0x30, uint8_t(n + 6), 0xa0, uint8_t(n + 4), 0x30, uint8_t(n + 2), 0x82, uint8_t(n)};
    size_t at = sizeof(permitted);
    memcpy(out, permitted, at);
    memcpy(out + at, name, n);
    at += n;
    static const uint8_t excluded[] = {0xa1, 0x30, 0x30, 0x0a, 0x87, 0x08, 0, 0, 0, 0, 0, 0, 0, 0,
                                       0x30, 0x22, 0x87, 0x20, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                       0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    memcpy(out + at, excluded, sizeof(excluded));
    at += sizeof(excluded);
    out[1] = uint8_t(at - 2);
    return at;
}

struct Window { char from[15], to[15]; };
Window validity() {
    // The device clock once set (SNTP, or the fixture's test clock), otherwise this firmware's build day.
    time_t now = time(nullptr);
    if (now < 1767225600) {   // before 2026-01-01: not set
        struct tm built{};
        strptime(__DATE__, "%b %d %Y", &built);
        now = mktime(&built);
    }
    const time_t from = now - 86400, to = from + time_t(validityDays) * 86400;
    Window w{};
    struct tm t{};
    gmtime_r(&from, &t);
    strftime(w.from, sizeof(w.from), "%Y%m%d%H%M%S", &t);
    gmtime_r(&to, &t);
    strftime(w.to, sizeof(w.to), "%Y%m%d%H%M%S", &t);
    return w;
}

bool certificate(mbedtls_pk_context& subject, mbedtls_pk_context& issuer, const char* rootName, const char* name,
                 bool ca, const Window& w, char* pem, size_t capacity) {
    mbedtls_x509write_cert crt;
    mbedtls_x509write_crt_init(&crt);
    uint8_t serial[16];
    esp_fill_random(serial, sizeof(serial));
    serial[0] &= 0x7f;
    char subjectName[96];
    snprintf(subjectName, sizeof(subjectName), "CN=%s", ca ? rootName : name);
    char issuerName[96];
    snprintf(issuerName, sizeof(issuerName), "CN=%s", rootName);
    mbedtls_x509_san_list san{};
    san.node.type = MBEDTLS_X509_SAN_DNS_NAME;
    san.node.san.unstructured_name.p = reinterpret_cast<unsigned char*>(const_cast<char*>(name));
    san.node.san.unstructured_name.len = strlen(name);
    mbedtls_asn1_sequence serverAuth{};
    serverAuth.buf.tag = MBEDTLS_ASN1_OID;
    serverAuth.buf.p = reinterpret_cast<unsigned char*>(const_cast<char*>(MBEDTLS_OID_SERVER_AUTH));
    serverAuth.buf.len = MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH);
    uint8_t nc[128];
    const size_t ncLen = constraints(nc, name);
    mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&crt, &subject);
    mbedtls_x509write_crt_set_issuer_key(&crt, &issuer);
    const bool ok =
        mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof(serial)) == 0 &&
        mbedtls_x509write_crt_set_validity(&crt, w.from, w.to) == 0 &&
        mbedtls_x509write_crt_set_subject_name(&crt, subjectName) == 0 &&
        mbedtls_x509write_crt_set_issuer_name(&crt, issuerName) == 0 &&
        mbedtls_x509write_crt_set_basic_constraints(&crt, ca, 0) == 0 &&
        mbedtls_x509write_crt_set_subject_key_identifier(&crt) == 0 &&
        mbedtls_x509write_crt_set_authority_key_identifier(&crt) == 0 &&
        mbedtls_x509write_crt_set_key_usage(&crt, ca ? MBEDTLS_X509_KU_KEY_CERT_SIGN : MBEDTLS_X509_KU_DIGITAL_SIGNATURE) == 0 &&
        (ca ? mbedtls_x509write_crt_set_extension(&crt, MBEDTLS_OID_NAME_CONSTRAINTS,
                                                  MBEDTLS_OID_SIZE(MBEDTLS_OID_NAME_CONSTRAINTS), 1, nc, ncLen) == 0
            : mbedtls_x509write_crt_set_subject_alternative_name(&crt, &san) == 0 &&
              mbedtls_x509write_crt_set_ext_key_usage(&crt, &serverAuth) == 0) &&
        mbedtls_x509write_crt_pem(&crt, reinterpret_cast<unsigned char*>(pem), capacity, rng, nullptr) == 0;
    mbedtls_x509write_crt_free(&crt);
    return ok;
}

esp_err_t store(const char* hostname, const uint8_t owner[32], const Identity& id) {
    nvs_handle_t h;
    esp_err_t e = nvs_open(space, NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    e = nvs_erase_all(h);
    if (e == ESP_OK) e = nvs_set_str(h, "suite", suite);
    if (e == ESP_OK) e = nvs_set_blob(h, "owner", owner, 32);
    if (e == ESP_OK) e = nvs_set_str(h, "host", hostname);
    if (e == ESP_OK) e = nvs_set_str(h, "root", id.root);
    if (e == ESP_OK) e = nvs_set_str(h, "cert", id.cert);
    if (e == ESP_OK) e = nvs_set_str(h, "key", id.key);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}
}

esp_err_t load(const char* hostname, const uint8_t owner[32], Identity& out) {
    nvs_handle_t h;
    if (nvs_open(space, NVS_READONLY, &h) != ESP_OK) return ESP_ERR_NOT_FOUND;
    uint8_t stored[32];
    char host[64], label[32];
    size_t n = sizeof(stored), hn = sizeof(host), ln = sizeof(label), rn = sizeof(out.root), cn = sizeof(out.cert), kn = sizeof(out.key);
    const bool ok = nvs_get_str(h, "suite", label, &ln) == ESP_OK && !strcmp(label, suite) &&
        nvs_get_blob(h, "owner", stored, &n) == ESP_OK && n == sizeof(stored) &&
        !mbedtls_ct_memcmp(stored, owner, sizeof(stored)) && nvs_get_str(h, "host", host, &hn) == ESP_OK &&
        !strcmp(host, hostname) && nvs_get_str(h, "root", out.root, &rn) == ESP_OK &&
        nvs_get_str(h, "cert", out.cert, &cn) == ESP_OK && nvs_get_str(h, "key", out.key, &kn) == ESP_OK;
    nvs_close(h);
    if (!ok) mbedtls_platform_zeroize(&out, sizeof(out));
    return ok ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t issue(const char* hostname, const uint8_t owner[32], Identity& out, char* outside, size_t outsideCap) {
    if (strlen(hostname) > 63) return ESP_ERR_INVALID_ARG;
    mbedtls_pk_context root, leaf;
    mbedtls_pk_init(&root);
    mbedtls_pk_init(&leaf);
    uint8_t tag[3];
    esp_fill_random(tag, sizeof(tag));
    char rootName[64];
    snprintf(rootName, sizeof(rootName), "Orcon apparaat-root %02X%02X%02X", tag[0], tag[1], tag[2]);
    const Window w = validity();
    bool ok = newKey(root) && newKey(leaf) &&
        certificate(root, root, rootName, hostname, true, w, out.root, sizeof(out.root)) &&
        certificate(leaf, root, rootName, hostname, false, w, out.cert, sizeof(out.cert)) &&
        (!outside || certificate(leaf, root, rootName, "bank.example", false, w, outside, outsideCap));
    // The root key ends here: it is never written anywhere.
    mbedtls_pk_free(&root);
    ok = ok && mbedtls_pk_write_key_pem(&leaf, reinterpret_cast<unsigned char*>(out.key), sizeof(out.key)) == 0;
    mbedtls_pk_free(&leaf);
    const esp_err_t stored = ok ? store(hostname, owner, out) : ESP_FAIL;
    if (stored != ESP_OK) mbedtls_platform_zeroize(&out, sizeof(out));
    return stored;
}

esp_err_t erase() {
    nvs_handle_t h;
    esp_err_t e = nvs_open(space, NVS_READWRITE, &h);
    if (e == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (e != ESP_OK) return e;
    e = nvs_erase_all(h);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

bool fingerprint(const char* pem, char out[96]) {
    // Over the DER of the PEM block, without parsing: mbedTLS 3.6 rejects the root's critical nameConstraints.
    mbedtls_pem_context ctx;
    mbedtls_pem_init(&ctx);
    size_t used = 0, length = 0;
    uint8_t sum[32];
    bool ok = mbedtls_pem_read_buffer(&ctx, "-----BEGIN CERTIFICATE-----", "-----END CERTIFICATE-----",
                                      reinterpret_cast<const unsigned char*>(pem), nullptr, 0, &used) == 0;
    const unsigned char* der = ok ? mbedtls_pem_get_buffer(&ctx, &length) : nullptr;
    ok = der && mbedtls_sha256(der, length, sum, 0) == 0;
    mbedtls_pem_free(&ctx);
    if (!ok) return false;
    for (size_t i = 0; i < 32; ++i) snprintf(out + 3 * i, 4, i < 31 ? "%02X:" : "%02X", sum[i]);
    return true;
}
}
