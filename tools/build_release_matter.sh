#!/usr/bin/env bash
# The universal Matter/HomeKit image used by the official beta release workflow.
set -euo pipefail
number=${1:?release number}
pre=${2:?beta number}
commit=${3:?source commit}
candidate_from=${4-}
[[ $number =~ ^[1-9][0-9]{0,8}$ && $pre =~ ^[1-9][0-9]?$ && $commit == "$(git rev-parse HEAD)" ]]

profile=release
export ORCON_MM_TAG=beta3
export ORCON_MM_FEATURES='mmdiag lite pool tx single'
if [[ $candidate_from == v1.1.0-beta.2 ]]; then
    [[ $number == 1001000 && $pre == 3 ]]
    profile=candidate-hk
    export ORCON_MM_TAG=final
    ORCON_MM_FEATURES+=' final'
fi

# The hosted runner needs space for the pinned SDK and the build tree. These packages
# are preinstalled on the ephemeral runner and are unused by the ESP32 toolchain.
if [[ ${GITHUB_ACTIONS:-} == true ]]; then
    sudo rm -rf /usr/local/lib/android /usr/share/dotnet /opt/ghc /usr/local/share/powershell
fi
bash tools/fetch_idf_deps.sh
sdk=$(mktemp -d)
trap 'rm -rf -- "$sdk"' EXIT
git -C "$sdk" init -q
git -C "$sdk" fetch -q --depth 1 https://github.com/espressif/esp-homekit-sdk 3b1229f99476cb720f4117a9fd733bb29b0560ab
git -C "$sdk" checkout -q --detach FETCH_HEAD
export ORCON_HAP_SDK="$sdk"
export ORCON_CANDIDATE_RELEASE="$number" ORCON_CANDIDATE_PRE="$pre"
bash experiments/apple-home-ux/native/build.sh "$profile"
bash tools/release_matter_check.sh "$number" "$pre" "$commit" "build/native-$profile-$ORCON_MM_TAG" "$profile"
