#!/usr/bin/env bash
# Build the native HAP adapter and real Orcon Matter stack in one Ethernet-only fixture.
set -euo pipefail
root=$(cd "$(dirname "$0")/../../../.." && pwd)
sdk=$(cd "${ORCON_HAP_SDK:?Set ORCON_HAP_SDK to the public Espressif SDK checkout}" && pwd)
out="$root/idf/build/native-qemu-combined"
mkdir -p "$out"
# Reuse the throwaway verifier generator and pinned checkout checks from the HAP fixture.
"$root/experiments/apple-home-ux/native/qemu/build.sh" --credentials-only "$out"
hash=$(shasum -a 256 "$root/test/qemu/Dockerfile" | cut -c1-12)
image="orcon-qemu-memtest:$hash"
docker image inspect "$image" >/dev/null 2>&1 || docker build -q -t "$image" "$root/test/qemu"
# Optional measurement layer(s) inside the repository, e.g. experiments/apple-home-ux/native/qemu/attribution.defaults.
extra=${ORCON_COMBINED_EXTRA_DEFAULTS:-}
docker run --rm -v "$root:/repo" -v "$sdk:/hap:ro" -e ORCON_HAP_SDK=/hap -e ORCON_COMBINED_FIXTURE=1 -e "EXTRA=$extra" "$image" bash -c '
    set -e
    # The pinned, verified-clean SDK stays read-only; the build uses a copy with hap-sdk.patch (RUNTIME-HARDENING-2.md, chapter 2).
    rm -rf /tmp/hap && mkdir /tmp/hap && cp -a /hap/components /tmp/hap/ && (cd /tmp/hap && git apply /repo/experiments/apple-home-ux/native/hap-sdk.patch) && export ORCON_HAP_SDK=/tmp/hap
    out=/repo/idf/build/native-qemu-combined
    cd /repo/test/qemu/probe
    layers="../../../idf/sdkconfig.defaults;../../../idf/config/memory.defaults;../../../idf/config/clusters.defaults;../../../idf/config/matter.defaults;../../../idf/config/diagnostics.defaults;qemu.defaults"
    native=../../../experiments/apple-home-ux/native
    layers="$layers;$native/probe.defaults;$native/web.defaults;$native/hap.defaults;$native/memory.defaults;$native/qemu/combined.defaults"
    for layer in ${EXTRA//;/ }; do layers="$layers;../../../$layer"; done
    # Defaults only fill options missing from sdkconfig: start over when a layer or its contents change.
    stamp="$layers $(cat ${layers//;/ } | sha256sum | cut -c1-16)"
    if [[ "$(cat "$out/layers.txt" 2>/dev/null)" != "$stamp" ]]; then rm -f "$out/sdkconfig"; fi
    echo "$stamp" > "$out/layers.txt"
    idf.py -B "$out" -D "SDKCONFIG=$out/sdkconfig" -D "SDKCONFIG_DEFAULTS=$layers" \
        -D ORCON_COMBINED_FIXTURE=ON -D ORCON_NATIVE_PROBE=ON build
    cd "$out"
    python -m esptool --chip esp32 merge_bin --fill-flash-size 8MB -o flash.bin @flash_args
'
