#!/usr/bin/env bash
# Read the cold-start metrics of the four unmodified application builds. Espressif
# QEMU cannot emulate the Heltec radio or Wi-Fi PHY. This does not inject a network.
set -euo pipefail
root=$(cd "$(dirname "$0")/../../../.." && pwd)
hash=$(
    if command -v sha256sum >/dev/null; then sha256sum "$root/test/qemu/Dockerfile"
    else shasum -a 256 "$root/test/qemu/Dockerfile"; fi | cut -c1-12
)
docker run --rm -v "$root:/repo" "orcon-qemu-memtest:$hash" bash -c '
    set -e
    for profile in control matter homekit combined combined-disabled; do
        cd "/repo/idf/build/native-${profile%-disabled}"
        image=$(mktemp)
        extra=()
        if [ "$profile" = combined-disabled ]; then
            printf "key,type,encoding,value\norconProbe,namespace,,\nenabled,data,u8,0\n" >/tmp/native-flags.csv
            python "$IDF_PATH/components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py" \
                generate /tmp/native-flags.csv /tmp/native-flags.bin 0x5000 >/dev/null
            extra=(0x9000 /tmp/native-flags.bin)
        fi
        python -m esptool --chip esp32 merge_bin --fill-flash-size 8MB -o "$image" @flash_args "${extra[@]}" >/dev/null
        status=0
        log="qemu-$profile.log"
        timeout 15s qemu-system-xtensa -nographic -machine esp32             -drive "file=$image,if=mtd,format=raw" >"$log" 2>&1 || status=$?
        rm -f "$image"
        [ "$status" -eq 124 ] || { cat "$log"; exit "$status"; }
        echo "[$profile]"
        grep -m 1 "native-probe.*before-radio-and-network" "$log"
        grep -m 1 "native-probe.*after-early-init" "$log"
        grep -m 1 -iE "assert|panic|abort|error" "$log" || true
    done
'
