#pragma once
// Rarely touched byte buffers (no ISR, DMA or atomic access) that the single-core research layout places in IRAM
// (CLAUDE-RUNTIME-MEMORY.md, M-IRAM-BSS). Everywhere else (dual-core, PlatformIO, host tests) both are empty.
#if defined(ORCON_RTMEM) && __has_include(<esp_attr.h>)
#include <esp_attr.h>
#if CONFIG_ESP32_IRAM_AS_8BIT_ACCESSIBLE_MEMORY
#define ORCON_SLOW_BSS IRAM_BSS_ATTR
#define ORCON_SLOW_DATA IRAM_DATA_ATTR
#endif
#endif
#ifndef ORCON_SLOW_BSS
#define ORCON_SLOW_BSS
#define ORCON_SLOW_DATA
#endif
