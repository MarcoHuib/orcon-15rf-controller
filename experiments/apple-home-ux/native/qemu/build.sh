#!/usr/bin/env bash
# An emulated Ethernet-only HAP fixture. No physical device or firmware bundle.
set -euo pipefail
root=$(cd "$(dirname "$0")/../../../.." && pwd)
sdk=$(cd "${ORCON_HAP_SDK:?Set ORCON_HAP_SDK to the public Espressif SDK checkout}" && pwd)
[[ $(git -C "$sdk" rev-parse HEAD) == 3b1229f99476cb720f4117a9fd733bb29b0560ab ]]
[[ -z $(git -C "$sdk" status --porcelain -- components) ]]
image=espressif/esp-matter@sha256:94ed6a211d5bc6b55c44a36802bdb0e663a92d9aac7ece3944e6a1bec10a7f17
out="$root/idf/build/native-qemu"
if [[ ${1:-} == --credentials-only ]]; then out=$2; fi
mkdir -p "$out"
python3 - "$sdk" "$out" <<'PY'
import hashlib
import os
from pathlib import Path
import re
import secrets
import sys

sdk, out = map(Path, sys.argv[1:])
script = (sdk / "tools/factory_nvs_gen/factory_nvs_gen.py").read_text()
modulus = int(re.search(r'n_3072 = "([0-9A-F]+)"', script)[1], 16)
while True:
    code = f"{secrets.randbelow(100_000_000):08d}"
    if len(set(code)) > 1 and code not in {"12345678", "87654321"}:
        break
pin = f"{code[:3]}-{code[3:5]}-{code[5:]}"
salt = secrets.token_bytes(16)
inner = hashlib.sha512(f"Pair-Setup:{pin}".encode()).digest()
exponent = int.from_bytes(hashlib.sha512(salt + inner).digest(), "big")
verifier = pow(5, exponent, modulus).to_bytes(384, "big")
os.umask(0o077)
(out / "test-pin").write_text(pin + "\n")
def values(data):
    return "{" + ",".join(map(str, data)) + "}"
(out / "qemu_verifier.h").write_text(
    'static const orcon_hap::Setup qemuSetup = {"QEMU", ' + values(salt) + "," + values(verifier) + "};\n"
    + f'static const char qemuCode[] = "{pin}";\n')
PY
if [[ ${1:-} == --credentials-only ]]; then exit; fi
docker run --rm -v "$root:/repo" -v "$sdk:/hap:ro" -e ORCON_HAP_SDK=/hap "$image" bash -c '
    set -e
    # The pinned, verified-clean SDK stays read-only; the build uses a copy with hap-sdk.patch (RUNTIME-HARDENING-2.md, chapter 2).
    rm -rf /tmp/hap && mkdir /tmp/hap && cp -a /hap/components /tmp/hap/ && (cd /tmp/hap && git apply /repo/experiments/apple-home-ux/native/hap-sdk.patch) && export ORCON_HAP_SDK=/tmp/hap
    out=/repo/idf/build/native-qemu
    cd /repo/experiments/apple-home-ux/native/qemu
    rm -f "$out/sdkconfig"
    idf.py -B "$out" -D "SDKCONFIG=$out/sdkconfig" -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;../hap.defaults" build
    cd "$out"
    python -m esptool --chip esp32 merge_bin --fill-flash-size 8MB -o flash.bin @flash_args
'
