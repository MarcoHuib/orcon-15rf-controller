if(DEFINED ENV{ORCON_COMBINED_FIXTURE})
    list(APPEND combined_requires orcon_hap orcon_admin esp_hap_core esp_hap_platform esp_https_server mdns lwip esp_http_client esp_driver_uart)
endif()
idf_component_register(SRCS "probe.cpp" INCLUDE_DIRS "."
                       REQUIRES arduino esp_matter orcon_matter
                       PRIV_REQUIRES esp_eth esp_netif nvs_flash app_update espressif__network_provisioning ${combined_requires})
if(DEFINED ENV{ORCON_COMBINED_FIXTURE})
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ORCON_COMBINED_FIXTURE=1)
    target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_BINARY_DIR}")
    # Fixture only: the deterministic post-removal test holds HAP's queued HTTPD work (combined.h).
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=httpd_queue_work")
    # The firmware's owner key file parser, for the management boot's owner proof (admin_fixture.h).
    target_sources(${COMPONENT_LIB} PRIVATE "../../../../src/owner_key.cpp")
endif()
if(DEFINED ENV{ORCON_COMBINED_FIXTURE} AND DEFINED ENV{ORCON_MMDIAG})
    # The firmware's memory diagnostics in the fixture (experiments/matter-memory/build-fixture.sh, feature mmdiag), so
    # the exact code runs under QEMU before it runs on the board: GET :8080/api/memory in the web-load mode (mask 9).
    target_sources(${COMPONENT_LIB} PRIVATE "../../../../experiments/apple-home-ux/native/mmdiag.cpp")
    target_include_directories(${COMPONENT_LIB} PRIVATE "../../../../experiments/apple-home-ux/native")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ORCON_MMDIAG=1 ORCON_MATTER=1 "ORCON_MM_VARIANT=\"$ENV{ORCON_MM_VARIANT}\"")
endif()
if(DEFINED ENV{ORCON_RTMEM})
    # Runtime-memory research (CLAUDE-RUNTIME-MEMORY.md): the IRAM-first mbedTLS allocator, with the single-core layer.
    target_sources(${COMPONENT_LIB} PRIVATE "../../../../experiments/runtime-memory/rtmem/rtmem_alloc.c")
    idf_component_get_property(mbedtls_lib mbedtls COMPONENT_LIB)
    target_link_libraries(${COMPONENT_LIB} PRIVATE ${mbedtls_lib})
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-u rtmem_alloc_link")
endif()
