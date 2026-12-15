# QEMU memory and behaviour test of the Matter component (tools/qemu_memtest.sh, docs/MATTER.md): the real
# idf/components/orcon_matter with the real CHIP clusters, Matter over QEMU's emulated Ethernet, and Orcon's admission
# and unit simulated in main/probe.cpp. Built with the firmware's own configuration layers plus qemu.defaults.
cmake_minimum_required(VERSION 3.16)
if(NOT DEFINED ENV{ESP_MATTER_PATH})
    set(ENV{ESP_MATTER_PATH} "/opt/espressif/esp-matter")
endif()
set(ESP_MATTER_PATH $ENV{ESP_MATTER_PATH})
set(MATTER_SDK_PATH ${ESP_MATTER_PATH}/connectedhomeip/connectedhomeip)
set(PROJECT_VER "qemu-memtest")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
include(${ESP_MATTER_PATH}/examples/common/cmake_common/components_include.cmake)
list(APPEND EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../../../idf/components"   # orcon_matter and the fetched libraries (tools/fetch_idf_deps.sh)
    "${MATTER_SDK_PATH}/config/esp32/components"
    "${ESP_MATTER_PATH}/components")
if(ORCON_COMBINED_FIXTURE)
    foreach(component esp_hap_core esp_hap_apple_profiles esp_hap_platform hkdf-sha mu_srp)
        list(APPEND EXTRA_COMPONENT_DIRS "$ENV{ORCON_HAP_SDK}/components/homekit/${component}")
    endforeach()
    list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../../experiments/apple-home-ux/native/orcon_hap"
                                     "${CMAKE_CURRENT_LIST_DIR}/../../../experiments/apple-home-ux/native/orcon_admin")
    idf_build_set_property(DEPENDENCIES_LOCK "${CMAKE_BINARY_DIR}/dependencies.lock")
endif()
project(orcon_qemu_memtest)
if(ORCON_COMBINED_FIXTURE)
    # QEMU-only Ethernet (OpenETH): its IRAM interrupt handler logs a dropped RX frame with ESP_EARLY_LOGW, whose
    # format string lives in flash. During a flash write (cache disabled) that panics the fixture
    # (RUNTIME-HARDENING-2.md, chapter 4). The firmware has no OpenETH; compile those warnings out here only.
    idf_component_get_property(eth_lib esp_eth COMPONENT_LIB)
    target_compile_definitions(${eth_lib} PRIVATE "LOG_LOCAL_LEVEL=ESP_LOG_ERROR")
endif()

# The same global flags as the firmware (idf/CMakeLists.txt) and the esp-matter examples.
idf_build_set_property(CXX_COMPILE_OPTIONS "-std=gnu++17;-Os;-DCHIP_HAVE_CONFIG_H;-Wno-overloaded-virtual" APPEND)
idf_build_set_property(C_COMPILE_OPTIONS "-Os" APPEND)
idf_build_set_property(COMPILE_OPTIONS "-Wno-format-nonliteral;-Wno-format-security" APPEND)
