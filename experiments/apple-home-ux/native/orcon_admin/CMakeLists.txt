# The owner's temporary HTTPS management boot (RUNTIME-HARDENING-2.md, chapter 6). Combined builds only.
idf_component_register(SRCS "admin_https.cpp" "tls_identity.cpp" "admin_rtc.cpp" INCLUDE_DIRS "."
    PRIV_REQUIRES orcon_hap esp_hap_core esp_https_server esp_timer mbedtls nvs_flash espressif__qrcode)
