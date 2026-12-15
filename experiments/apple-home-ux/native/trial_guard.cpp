// Trial-only dry-run builds (ORCON_TRIAL_ONLY, native/DRY-RUN.md): this image can never stay on the device.
//
// 1. It cannot confirm itself or select a boot image: the linker routes every call of the ESP-IDF functions that
//    could (esp_ota_mark_app_valid_cancel_rollback, esp_ota_set_boot_partition, esp_ota_begin,
//    esp_ota_erase_last_boot_app_partition) to the refusals below (-Wl,--wrap in idf/main/CMakeLists.txt). The real
//    functions are then unreferenced and garbage-collected; release/candidate.sh checks that in the ELF. The bootloader
//    started it as PENDING_VERIFY, so the next reset of any kind (software rollback at 300 s, watchdog, crash, power
//    loss) returns to the previous image, and the other slot is never written.
// 2. It cannot keep running: before app_main the RTC watchdog (RTC domain, own clock, independent of the CPUs,
//    FreeRTOS, interrupts and software watchdogs) is armed once and never fed, so a system reset follows after
//    TRIAL_DEADLINE_S even if all software hangs. CONFIG_BOOTLOADER_WDT_DISABLE_IN_USER_CODE=y (trial.defaults) keeps
//    the bootloader's own RTC watchdog running until this constructor, so there is no unguarded window at startup.
#include <esp_err.h>
#include <esp_partition.h>
#include <esp_ota_ops.h>
#include <hal/wdt_hal.h>
#include <soc/rtc.h>
#include <cstdint>

#ifndef ORCON_TRIAL_ROLLBACK_S
#define ORCON_TRIAL_ROLLBACK_S 300
#endif
#ifndef ORCON_TRIAL_DEADLINE_S   // after the software rollback (ota_signed.cpp) even on an RC slow clock 10 % fast:
#define ORCON_TRIAL_DEADLINE_S (ORCON_TRIAL_ROLLBACK_S + ORCON_TRIAL_ROLLBACK_S / 8 + 60)   // Codex R13-01
#endif

namespace trialguard {
static uint32_t g_armedTicks = 0;
static wdt_hal_context_t g_rwdt;   // kept from the constructor: wdt_hal_init again would disable the watchdog
uint32_t deadlineS() { return ORCON_TRIAL_DEADLINE_S; }
// Armed: the constructor ran with a non-zero timeout and the RTC watchdog's enable bit reads back set now (Codex R7-02).
bool armed() { return g_armedTicks != 0 && wdt_hal_is_enabled(&g_rwdt); }
}  // namespace trialguard

__attribute__((constructor(101))) static void armTrialDeadline() {
    const uint64_t hz = rtc_clk_slow_freq_get_hz();
    const uint64_t ticks = uint64_t(ORCON_TRIAL_DEADLINE_S) * hz;
    wdt_hal_context_t& c = trialguard::g_rwdt;
    wdt_hal_init(&c, WDT_RWDT, 0, false);
    wdt_hal_write_protect_disable(&c);
    wdt_hal_config_stage(&c, WDT_STAGE0, ticks > UINT32_MAX ? UINT32_MAX : uint32_t(ticks), WDT_STAGE_ACTION_RESET_SYSTEM);
    wdt_hal_config_stage(&c, WDT_STAGE1, uint32_t(10 * hz), WDT_STAGE_ACTION_RESET_RTC);   // if stage 0 did not reset
    wdt_hal_set_flashboot_en(&c, true);
    wdt_hal_enable(&c);
    wdt_hal_write_protect_enable(&c);
    trialguard::g_armedTicks = uint32_t(ticks);
}

extern "C" {
esp_err_t __wrap_esp_ota_mark_app_valid_cancel_rollback(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t __wrap_esp_ota_set_boot_partition(const esp_partition_t*) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t __wrap_esp_ota_begin(const esp_partition_t*, size_t, esp_ota_handle_t*) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t __wrap_esp_ota_erase_last_boot_app_partition(void) { return ESP_ERR_NOT_SUPPORTED; }
}
