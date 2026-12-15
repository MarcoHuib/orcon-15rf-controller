#!/usr/bin/env bash
# Local, unsigned ESP32 comparisons. Every profile uses the no-RF backend.
# candidate: Combined as a trial-only dry run (trial_guard.cpp) with a release number for the running firmware's update
# process: ORCON_CANDIDATE_RELEASE=<N> ORCON_CANDIDATE_PRE=<P> build.sh candidate (release/candidate.sh signs nothing).
# combined: the same Combined image, confirmable, release 0 (release/alpha2.py: the board-bound rx-only alpha.2).
# release: beta 3 (owner 12-14), the confirmable Combined image with RF control as a numbered release
# (ORCON_CANDIDATE_RELEASE/PRE, ORCON_NATIVE_RELEASE; release/candidate.py ORCON_MM_TAG=beta3).
# candidate-matter: the trial-only dry run without HomeKit linked (MATTER-MEMORY-INTEGRATION.md, variants A-C, G).
# ORCON_MM_FEATURES / ORCON_MM_TAG: integration steps (experiments/matter-memory/features.sh) and the build directory
# suffix of that variant (build/native-<profile>-<tag>). SDK patches go to the container's copy only.
set -euo pipefail
root=$(cd "$(dirname "$0")/../../.." && pwd)
image=espressif/esp-matter@sha256:94ed6a211d5bc6b55c44a36802bdb0e663a92d9aac7ece3944e6a1bec10a7f17
hap_commit=3b1229f99476cb720f4117a9fd733bb29b0560ab
commit=$(git -C "$root" rev-parse HEAD)
[[ -f "$root/idf/components/arduino/CMakeLists.txt" ]] || "$root/tools/fetch_idf_deps.sh"
source "$root/experiments/matter-memory/features.sh"
if [[ $# == 0 ]]; then set -- control matter homekit combined; fi
for profile in "$@"; do
    matter=0 hap=0 trial=0 trialhap=0 release=0 pre=0 native_release=OFF
    case "$profile" in
        control) ;;
        matter) matter=1 ;;
        homekit) hap=1 ;;
        combined) matter=1 hap=1 ;;
        release) matter=1 hap=1 release=${ORCON_CANDIDATE_RELEASE:?} pre=${ORCON_CANDIDATE_PRE:?} native_release=ON ;;
        candidate) matter=1 hap=1 trial=1 release=${ORCON_CANDIDATE_RELEASE:?} pre=${ORCON_CANDIDATE_PRE:?} ;;
        candidate-hk) matter=1 hap=1 trial=1 trialhap=1 release=${ORCON_CANDIDATE_RELEASE:?} pre=${ORCON_CANDIDATE_PRE:?} ;;
        candidate-matter) matter=1 trial=1 release=${ORCON_CANDIDATE_RELEASE:?} pre=${ORCON_CANDIDATE_PRE:?} ;;
        *) echo "Unknown profile: $profile" >&2; exit 2 ;;
    esac
    mount=(-v "$root:/repo")
    # Research builds only (experiments/matter-memory/build-variant.sh): a compiler cache under idf/build. A signed
    # candidate never uses it: its two clean builds must show that the compiler output itself is reproducible.
    if [[ -n ${ORCON_CCACHE_DIR:-} ]]; then mount+=(-e IDF_CCACHE_ENABLE=1 -e "CCACHE_DIR=/repo/$ORCON_CCACHE_DIR" -e CCACHE_MAXSIZE=3G); fi
    layers="sdkconfig.defaults;config/memory.defaults;../experiments/apple-home-ux/native/probe.defaults"
    layers="$layers;../experiments/apple-home-ux/native/web.defaults"
    if [[ $matter == 1 ]]; then
        layers="$layers;config/clusters.defaults;config/matter.defaults;config/diagnostics.defaults"
    fi
    if [[ $hap == 1 ]]; then
        sdk=$(cd "${ORCON_HAP_SDK:?Set ORCON_HAP_SDK to the public Espressif SDK checkout}" && pwd)
        [[ $(git -C "$sdk" rev-parse HEAD) == "$hap_commit" ]] || { echo "Incorrect Espressif HAP commit" >&2; exit 2; }
        [[ -z $(git -C "$sdk" status --porcelain -- components) ]] || { echo "Modified Espressif HAP components" >&2; exit 2; }
        mount+=(-v "$sdk:/hap:ro" -e ORCON_HAP_SDK=/hap)
        layers="$layers;../experiments/apple-home-ux/native/hap.defaults"
    fi
    if [[ $profile == combined || $profile == release || $profile == candidate* ]]; then
        layers="$layers;../experiments/apple-home-ux/native/memory.defaults;../experiments/apple-home-ux/native/repro.defaults"
    fi
    if [[ $trial == 1 ]]; then layers="$layers;../experiments/apple-home-ux/native/trial.defaults"; fi
    layers="$layers$mm_layers"
    build="build/native-$profile${ORCON_MM_TAG:+-$ORCON_MM_TAG}"
    mkdir -p "$root/idf/$build"
    # The commit time as the build time (__DATE__/__TIME__): the same commit gives the same image.
    docker run --rm "${mount[@]}" -e "SOURCE_DATE_EPOCH=$(git -C "$root" log -1 --format=%ct)" "$image" bash -c '
        set -e
        if [[ -n ${ORCON_HAP_SDK:-} ]]; then
            # The pinned, verified-clean SDK stays read-only; the build uses a copy with hap-sdk.patch (RUNTIME-HARDENING-2.md, chapter 2).
            rm -rf /tmp/hap && mkdir /tmp/hap && cp -a /hap/components /tmp/hap/ && (cd /tmp/hap && git apply /repo/experiments/apple-home-ux/native/hap-sdk.patch) && export ORCON_HAP_SDK=/tmp/hap
        fi
        for p in ${10}; do   # <tree>:<patch>, on the container copy of the pinned SDK (gone with the container)
            case ${p%%:*} in esp-matter) d=$ESP_MATTER_PATH ;; chip) d=$ESP_MATTER_PATH/connectedhomeip/connectedhomeip ;; *) exit 2 ;; esac
            git -C "$d" apply "/repo/${p#*:}"
        done
        cd /repo/idf
        build=$1
        rm -f "$build/sdkconfig"
        idf.py -B "$build" -D "SDKCONFIG=$build/sdkconfig" -D "SDKCONFIG_DEFAULTS=$2" \
            -D ORCON_NATIVE_PROBE=ON -D "ORCON_MATTER=$3" -D "ORCON_HAP=$4" -D "ORCON_TRIAL_ONLY=$6" -D "ORCON_TRIAL_HAP=$9" \
            -D "ORCON_RELEASE=$7" -D "ORCON_PRE=$8" -D "ORCON_FW_VERSION=$5" -D ORCON_DIRTY=-native-probe ${11} build
        idf.py -B "$build" -D "SDKCONFIG=$build/sdkconfig" size
        stat -c "Firmware: %s bytes" "$build/orcon_15rf.bin"
    ' bash "$build" "$layers" "$matter" "$hap" "$commit" "$trial" "$release" "$pre" "$trialhap" "$mm_patches" "$mm_cmake -D ORCON_NATIVE_RELEASE=$native_release"
done
