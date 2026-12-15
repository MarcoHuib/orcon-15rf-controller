# Sourced by experiments/apple-home-ux/native/build.sh. ORCON_MM_FEATURES (space separated) selects the integration
# steps of MATTER-MEMORY-INTEGRATION.md; each one is a separate, measurable and revertible switch:
#   mmdiag  memory diagnostics (GET /api/native-probe/memory), in every compared variant
#   lite    Matter Lite: Color Control and Scenes out of esp-matter (SDK patch), 2 device types per endpoint
#   pool    CHIP object pools on the heap, bounded to their static capacity, IM fabric quotas kept (CHIP patch)
#   pool-raw  the same Kconfig without the patch: unbounded heap pools (comparison only, never a candidate)
#   bridge  QEMU fixture only: the firmware's bridge model (fan on endpoint 2; ORCON_FAN_ENDPOINT=2 for the tests)
#   single  single-core: RTC-fast heap, IRAM as 8-bit memory (slow Orcon buffers there, src/slow_ram.h)
#   tls-iram  with single: mbedTLS allocates in IRAM first (slower crypto; not in a candidate yet)
#   final     the 60-minute final validation trial: web RF commands, HomeKit pairing, up to 10 RF starts (normal budget)
#   trial15   a 15-minute trial: back to the previous image after 900 s (RTC watchdog 960 s), two RF starts per trial boot
#             (one Matter and one HomeKit send test); trial-only images only
#   tx      RF transmit as in beta 2 (owner decision 2026-12-11): the control-matter set ORCON_TX_RF_ENABLE/PAIR/CONTROL
# Output: mm_layers (Kconfig layers relative to idf/), mm_patches ("<tree>:<repo path>", applied to the container's
# copy of the SDK only) and mm_cmake (extra -D flags). Unknown names stop the build.
# Every toggle is passed explicitly: a reused CMake cache must not keep one from an earlier variant (Codex R1-14).
mm_layers="" mm_patches="" mm_cmake=" -D ORCON_MMDIAG=OFF -D ORCON_RTMEM=OFF -D ORCON_TLS_IRAM=OFF -D ORCON_MM_TX=OFF -D ORCON_TRIAL_ROLLBACK_S=300 -D ORCON_TRIAL_RF_STARTS=1 -D ORCON_TRIAL_WEB_CONTROL=OFF -D ORCON_TRIAL_HK_PAIR=OFF"
# The variant as the image reports it (mmdiag summary "variant"): <tag>:<feature+feature>, no spaces.
mm_id="${ORCON_MM_TAG:-}:$(echo ${ORCON_MM_FEATURES:-} | tr ' ' '+')"
mm_cmake+=" -D ORCON_MM_VARIANT=$mm_id"
for feature in ${ORCON_MM_FEATURES:-}; do
    case $feature in
        mmdiag) mm_layers+=";../experiments/matter-memory/layers/mmdiag.defaults"; mm_cmake+=" -D ORCON_MMDIAG=ON" ;;
        lite)   mm_layers+=";../experiments/matter-memory/layers/lite.defaults"
                mm_patches+=" esp-matter:experiments/matter-lite/cluster-config-v2.patch" ;;
        pool)   mm_layers+=";../experiments/matter-memory/layers/pool.defaults"
                mm_patches+=" chip:experiments/matter-memory/patches/chip-bounded-heap-pool.patch" ;;
        pool-raw) mm_layers+=";../experiments/matter-memory/layers/pool.defaults" ;;
        bridge) mm_layers+=";../experiments/matter-memory/layers/bridge.defaults" ;;
        single) mm_layers+=";../experiments/runtime-memory/layers/single-core.defaults"; mm_cmake+=" -D ORCON_RTMEM=ON" ;;
        tls-iram) mm_layers+=";../experiments/runtime-memory/layers/tls-iram.defaults"; mm_cmake+=" -D ORCON_TLS_IRAM=ON" ;;
        tx)     mm_cmake+=" -D ORCON_MM_TX=ON" ;;
        trial15) mm_cmake+=" -D ORCON_TRIAL_ROLLBACK_S=900 -D ORCON_TRIAL_RF_STARTS=2" ;;
        final)   mm_cmake+=" -D ORCON_TRIAL_ROLLBACK_S=3600 -D ORCON_TRIAL_RF_STARTS=10 -D ORCON_TRIAL_WEB_CONTROL=ON -D ORCON_TRIAL_HK_PAIR=ON" ;;
        *) echo "Unknown ORCON_MM_FEATURES entry: $feature" >&2; exit 2 ;;
    esac
done
