idf_component_register(SRCS "orcon_hap.cpp" "srp_verifier.c" "mdns_host.cpp" INCLUDE_DIRS "."
    PRIV_INCLUDE_DIRS "../../../../idf/components/orcon_matter"
    PRIV_REQUIRES esp_hap_core esp_hap_apple_profiles esp_hap_platform esp_partition esp_rom esp_timer
        nvs_flash espressif__mdns esp_http_server esp_netif mbedtls mu_srp)
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=hap_mdns_init" "-Wl,--wrap=hap_mdns_deinit"
    "-Wl,--wrap=hap_platform_keystore_init_partition" "-Wl,--wrap=httpd_register_uri_handler"
    "-Wl,--wrap=mdns_hostname_set")
