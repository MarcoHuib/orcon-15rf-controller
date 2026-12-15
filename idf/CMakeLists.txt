# The Orcon firmware on ESP-IDF 5.5 with arduino-esp32 3.3.12 as a component, optionally with ESP-Matter (on-network
# commissioning, BLE off): the same sources as the PlatformIO build (../src, never copied), see docs/MATTER.md.
#   tools/build_idf.sh                 Orcon + Matter, in the pinned ESP-Matter container
#   tools/build_idf.sh --no-matter     the same Orcon build without Matter (the toolchain-migration baseline)
# PlatformIO (platformio.ini) stays the build of the official v1.x releases.
cmake_minimum_required(VERSION 3.16)
if(NOT DEFINED ORCON_MATTER)
    set(ORCON_MATTER 1)
endif()
option(ORCON_NATIVE_PROBE "Build a local no-RF integration probe" OFF)
option(ORCON_HAP "Link the public ESP HomeKit SDK into the probe" OFF)
# A probe that can never confirm itself or stay running (experiments/apple-home-ux/native/trial_guard.cpp): the only
# kind of probe that may carry a release number, so the running firmware's update process (v2 manifest) accepts it.
option(ORCON_TRIAL_ONLY "Build a dry-run probe that always returns to the previous image" OFF)
# Trial only: HomeKit runs next to Matter for this boot without touching the saved integration setting (release/ALPHA1-HK.md).
option(ORCON_TRIAL_HAP "Start HomeKit in a trial-only dry run" OFF)
# Memory diagnostics of the integration research (MATTER-MEMORY-INTEGRATION.md): GET /api/native-probe/memory.
option(ORCON_MMDIAG "Phase minima, low-water log with CHIP counts, CPU load (native probe only)" OFF)
set(ORCON_MM_VARIANT "" CACHE STRING "The integration variant <tag>:<features> this image reports (mmdiag)")
option(ORCON_RTMEM "Runtime-memory research layout (CLAUDE-RUNTIME-MEMORY.md); needs the single-core layer" OFF)
option(ORCON_TLS_IRAM "IRAM-first mbedTLS allocator; needs ORCON_RTMEM and the tls-iram layer" OFF)
# Trial-only images: seconds until the return to the previous image, and RF starts allowed per trial boot.
set(ORCON_TRIAL_ROLLBACK_S 300 CACHE STRING "Trial-only image: software rollback after this many seconds")
set(ORCON_TRIAL_RF_STARTS 1 CACHE STRING "Trial-only image: RF starts allowed per boot")
option(ORCON_TRIAL_WEB_CONTROL "Trial-only image: web RF commands pass the read-only filter" OFF)
option(ORCON_TRIAL_HK_PAIR "Trial-only image: HomeKit may set up and pair (not passive)" OFF)
if((ORCON_TRIAL_WEB_CONTROL OR ORCON_TRIAL_HK_PAIR) AND NOT ORCON_TRIAL_ONLY)
    message(FATAL_ERROR "ORCON_TRIAL_WEB_CONTROL / ORCON_TRIAL_HK_PAIR are trial-only switches")
endif()
if(ORCON_TLS_IRAM AND NOT ORCON_RTMEM)
    message(FATAL_ERROR "ORCON_TLS_IRAM needs ORCON_RTMEM (IRAM as 8-bit memory)")
endif()
# RF transmit in an integration probe (owner decision 2026-12-11): beta 2's control-matter set, the same admission.
option(ORCON_MM_TX "Integration probe with beta 2's RF transmit (control-matter)" OFF)
option(ORCON_NATIVE_RELEASE "The confirmable Matter + HomeKit image with RF control as a numbered release (beta 3, owner 12-14)" OFF)
if(ORCON_NATIVE_RELEASE AND NOT (ORCON_NATIVE_PROBE AND ORCON_MATTER AND ORCON_HAP AND ORCON_MM_TX AND NOT ORCON_TRIAL_ONLY))
    message(FATAL_ERROR "ORCON_NATIVE_RELEASE is only the confirmable Matter + HomeKit image with RF control")
endif()
if(ORCON_MM_TX AND NOT (ORCON_NATIVE_PROBE AND ORCON_MATTER))
    message(FATAL_ERROR "ORCON_MM_TX is a property of the Matter integration probe (beta 2 builds transmit already)")
endif()
if(ORCON_TRIAL_HAP AND NOT (ORCON_TRIAL_ONLY AND ORCON_HAP))
    message(FATAL_ERROR "ORCON_TRIAL_HAP needs ORCON_TRIAL_ONLY and ORCON_HAP")
endif()
if(ORCON_HAP AND NOT ORCON_NATIVE_PROBE)
    message(FATAL_ERROR "HAP is available only in the no-RF native integration probe")
endif()
if(ORCON_TRIAL_ONLY AND NOT ORCON_NATIVE_PROBE)
    message(FATAL_ERROR "ORCON_TRIAL_ONLY is a property of the no-RF native integration probe")
endif()
if(ORCON_MATTER)
    if(NOT DEFINED ENV{ESP_MATTER_PATH})
        set(ENV{ESP_MATTER_PATH} "/opt/espressif/esp-matter")
    endif()
    set(ESP_MATTER_PATH $ENV{ESP_MATTER_PATH})
    set(MATTER_SDK_PATH ${ESP_MATTER_PATH}/connectedhomeip/connectedhomeip)
endif()
# FW_VERSION: the 40-hex commit of the sources (the field Orcon's OTA image check looks for), passed in by
# tools/build_idf.sh. PROJECT_VER (esp_app_desc, boot log, Matter's SoftwareVersionString) names a development build;
# never a release number (ORCON_RELEASE_VERSION stays 0: the official v1.x releases still come from PlatformIO).
string(LENGTH "${ORCON_FW_VERSION}" _idlen)
if(NOT _idlen EQUAL 40 OR NOT ORCON_FW_VERSION MATCHES "^[0-9a-f]+$")
    message(FATAL_ERROR "ORCON_FW_VERSION (the 40-hex source commit) is required: build with tools/build_idf.sh")
endif()
# A release build's number and beta (tools/build_idf.sh --release N [--pre P], as the PlatformIO release); 0 = a dev build
set(ORCON_RELEASE 0 CACHE STRING "release number (semver as one number, 1.2.3 = 1002003); 0 = dev")
set(ORCON_PRE 0 CACHE STRING "beta number 1..99 of ORCON_RELEASE; 0 = stable")
if(ORCON_NATIVE_PROBE AND NOT ORCON_TRIAL_ONLY AND NOT ORCON_NATIVE_RELEASE AND NOT ORCON_RELEASE STREQUAL "0")
    message(FATAL_ERROR "Integration probes cannot be marked as a release (only a trial-only dry-run probe)")
endif()
if(NOT ORCON_RELEASE MATCHES "^[0-9]+$" OR NOT ORCON_PRE MATCHES "^[0-9]+$" OR ORCON_PRE GREATER 99 OR (ORCON_PRE GREATER 0 AND ORCON_RELEASE EQUAL 0))
    message(FATAL_ERROR "ORCON_RELEASE / ORCON_PRE: a release number, and a beta 1..99 only of a release")
endif()
string(SUBSTRING "${ORCON_FW_VERSION}" 0 7 _id7)
if(ORCON_MATTER)
    set(PROJECT_VER "matter-dev-${_id7}${ORCON_DIRTY}")
else()
    set(PROJECT_VER "idf5-dev-${_id7}${ORCON_DIRTY}")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
if(ORCON_NATIVE_PROBE)
    idf_build_set_property(DEPENDENCIES_LOCK "${CMAKE_BINARY_DIR}/dependencies.lock")
endif()
if(ORCON_HAP)
    if(NOT EXISTS "$ENV{ORCON_HAP_SDK}/components/homekit/esp_hap_core/CMakeLists.txt")
        message(FATAL_ERROR "Set ORCON_HAP_SDK to the pinned public ESP HomeKit SDK")
    endif()
    foreach(component esp_hap_core esp_hap_apple_profiles esp_hap_platform hkdf-sha mu_srp)
        list(APPEND EXTRA_COMPONENT_DIRS "$ENV{ORCON_HAP_SDK}/components/homekit/${component}")
    endforeach()
    list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../experiments/apple-home-ux/native/orcon_hap"
                                     "${CMAKE_CURRENT_LIST_DIR}/../experiments/apple-home-ux/native/orcon_admin")
endif()
if(ORCON_MATTER)
    include(${ESP_MATTER_PATH}/examples/common/cmake_common/components_include.cmake)
    list(APPEND EXTRA_COMPONENT_DIRS
        "${MATTER_SDK_PATH}/config/esp32/components"
        "${ESP_MATTER_PATH}/components")
else()
    list(APPEND EXCLUDE_COMPONENTS orcon_matter)
endif()

project(orcon_15rf)

# Same global flags as the esp-matter examples (release/v1.6 examples/*/CMakeLists.txt).
idf_build_set_property(CXX_COMPILE_OPTIONS "-std=gnu++17;-Os;-DCHIP_HAVE_CONFIG_H;-Wno-overloaded-virtual" APPEND)
idf_build_set_property(C_COMPILE_OPTIONS "-Os" APPEND)
idf_build_set_property(COMPILE_OPTIONS "-Wno-format-nonliteral;-Wno-format-security" APPEND)
