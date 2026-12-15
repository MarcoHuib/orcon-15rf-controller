#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha512.h>
#include <mu_srp.h>

// Reuse the pinned SDK's SRP group. Only the verifier is stored by Orcon.
bool orcon_hap_derive_verifier(const char code[11], const uint8_t salt[16], uint8_t output[384]) {
    uint8_t input[16 + 64], hash[64];
    char material[21] = "Pair-Setup:";
    memcpy(material + 11, code, 10);
    memcpy(input, salt, 16);
    mu_srp_handle_t group = {0};
    mbedtls_mpi exponent, verifier;
    mbedtls_mpi_init(&exponent);
    mbedtls_mpi_init(&verifier);
    bool ok = mu_srp_init(&group, MU_NG_3072) == 0 &&
        mbedtls_sha512((const uint8_t*)material, sizeof(material), input + 16, 0) == 0 &&
        mbedtls_sha512(input, sizeof(input), hash, 0) == 0 &&
        mbedtls_mpi_read_binary(&exponent, hash, sizeof(hash)) == 0 &&
        mbedtls_mpi_exp_mod(&verifier, group.g, &exponent, group.n, group.ctx) == 0 &&
        mbedtls_mpi_write_binary(&verifier, output, 384) == 0;
    mbedtls_mpi_free(&exponent);
    mbedtls_mpi_free(&verifier);
    mu_srp_free(&group);
    mbedtls_platform_zeroize(input, sizeof(input));
    mbedtls_platform_zeroize(hash, sizeof(hash));
    mbedtls_platform_zeroize(material, sizeof(material));
    return ok;
}
