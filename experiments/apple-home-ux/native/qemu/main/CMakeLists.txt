idf_component_register(SRCS "probe.cpp" INCLUDE_DIRS "."
    PRIV_REQUIRES orcon_hap esp_eth esp_netif esp_event esp_driver_uart mdns)
target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_BINARY_DIR}")
