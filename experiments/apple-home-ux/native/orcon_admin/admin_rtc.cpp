// The management boot request: one flag in RTC memory that survives esp_restart() only. Read and cleared
// once per boot, so a crash, a watchdog reset or a power cut in the management boot means a normal start,
// and the management boot itself can never request another one.
#include "admin_rtc.h"

#include <esp_attr.h>
#include <esp_system.h>

namespace adminboot {
namespace {
struct Flag { uint32_t magic, check; };
RTC_NOINIT_ATTR Flag flag;
constexpr uint32_t magic = 0x4F41444Du;   // "OADM"
int8_t state = -1;
}
void request() {
    flag.magic = magic;
    flag.check = ~magic;
}
bool active() {
    if (state < 0) {
        state = flag.magic == magic && flag.check == ~magic && esp_reset_reason() == ESP_RST_SW;
        flag.magic = flag.check = 0;
    }
    return state == 1;
}
}
