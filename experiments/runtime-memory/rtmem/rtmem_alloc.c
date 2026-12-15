// M-TLS-IRAM (CLAUDE-RUNTIME-MEMORY.md): mbedTLS allocates in IRAM first. With layers/single-core.defaults IDF makes
// IRAM byte-accessible (an exception handler emulates 8- and 16-bit access, <= 167 cycles each). mbedTLS works on
// 32-bit limbs and words almost everywhere, so the transient CASE, PASE, SRP and TLS buffers leave the DRAM heap.
// IDF's own "Internal IRAM" mode moves only TLS record buffers (>= MBEDTLS_SSL_MAX_CONTENT_LEN), not the crypto.
// ESP32 has no crypto DMA, so no peripheral reads these buffers directly.
#include <sdkconfig.h>
#include <esp_heap_caps.h>
#include <mbedtls/platform.h>

#if !CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC || !CONFIG_ESP32_IRAM_AS_8BIT_ACCESSIBLE_MEMORY
#error "rtmem_alloc.c needs layers/single-core.defaults"
#endif

static void *iramFirst(size_t n, size_t size)
{
    return heap_caps_calloc_prefer(n, size, 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_IRAM_8BIT, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

// Before app_main: until then mbedTLS uses libc calloc/free, which heap_caps_free also releases.
__attribute__((constructor)) static void install(void) { mbedtls_platform_set_calloc_free(iramFirst, heap_caps_free); }

int rtmem_alloc_link;   // referenced with -u so the linker keeps this object (and its constructor)
