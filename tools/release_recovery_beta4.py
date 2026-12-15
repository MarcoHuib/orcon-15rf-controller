#!/usr/bin/env python3
"""Sign the one verified recovery manifest and emit only encrypted delivery data."""

import base64
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

# Running as a script with -I must still load the reviewed repository's release tools.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import release_ci

MANIFEST = {
    'v': 2, 'kind': 'orcon-prerelease', 'env': 'heltec_v2_matter', 'variant': 'control-matter',
    'allow_tx': True, 'commit': '86287308ccf8f1c8eaddeb98ae8232fe9236496a', 'version': 1001000,
    'size': 1758640, 'sha256': '50a5860e6822abf178ac9ecd04a63e1bcc72958365c580f2a73adc4c3eb99833', 'pre': 4,
}


def main(output):
    cert = base64.b64decode(os.environ['RECIPIENT_CERT'], validate=True)
    if len(cert) > 8192:
        release_ci.fail('recovery recipient certificate is too large')
    manifest = json.dumps(MANIFEST, separators=(',', ':'))
    with tempfile.TemporaryDirectory(prefix='orcon-recovery-recipient-') as tmp:
        recipient = Path(tmp) / 'recipient.pem'
        recipient.write_bytes(cert)
        subprocess.run(['openssl', 'x509', '-in', str(recipient), '-noout', '-checkend', '0'],
                       check=True, stdout=subprocess.DEVNULL)
        sig, = release_ci.sign_manifests([manifest], os.environ.pop('ORCON_OTA_SIGNING_KEY', ''))
        if not release_ci.verify_signature(manifest, sig):
            release_ci.fail('recovery signature did not verify against the OTA public key')
        envelope = json.dumps({'manifest': manifest, 'sig': sig}, separators=(',', ':')).encode()
        subprocess.run(['openssl', 'cms', '-encrypt', '-binary', '-aes-256-gcm', '-outform', 'DER',
                        '-out', output, str(recipient)], input=envelope, check=True)
    print(f"Verified signature for recovery beta 4 firmware {MANIFEST['sha256']}")


if __name__ == '__main__':
    main(sys.argv[1])
