#!/usr/bin/env bash
# Does a verifier honour the device root's name constraints once the owner trusts that root?
# Four local engines: Apple Security.framework (Safari, URLSession), OpenSSL, Node's TLS (its bundled
# OpenSSL) and macOS curl (LibreSSL). Each must accept the device certificate for orcon15rf.local and
# refuse a certificate for another site signed by the same root. A control root without constraints
# shows that the refusal comes from the constraint. Usage: check.sh <work-dir>
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
work=${1:?work directory}
mkdir -p "$work" && cd "$work"
swiftc -O "$here/sectrust.swift" -o sectrust
root() {   # name, extra extension lines
    printf '[req]\ndistinguished_name=dn\nprompt=no\n[dn]\nCN=%s\n[v3]\nbasicConstraints=critical,CA:TRUE,pathlen:0\nkeyUsage=critical,keyCertSign\nsubjectKeyIdentifier=hash\n%s\n' "$1" "${2:-}" > "$1.cnf"
    openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 825 -config "$1.cnf" -extensions v3 -keyout "$1.key" -out "$1.pem" 2>/dev/null
}
leaf() {   # root, host
    printf 'basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\nextendedKeyUsage=serverAuth\nsubjectAltName=DNS:%s\n' "$2" > "$2.ext"
    openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -subj "/CN=$2" -keyout "$1-$2.key" -out "$2.csr" 2>/dev/null
    openssl x509 -req -in "$2.csr" -CA "$1.pem" -CAkey "$1.key" -days 800 -extfile "$2.ext" -out "$1-$2.pem" 2>/dev/null
}
# The device profile (orcon_admin/tls_identity.cpp): one DNS name permitted, every IPv4 and IPv6 address excluded.
root device 'nameConstraints=critical,permitted;DNS:orcon15rf.local,excluded;IP:0.0.0.0/0.0.0.0,excluded;IP:0:0:0:0:0:0:0:0/0:0:0:0:0:0:0:0'
root control
for r in device control; do leaf $r orcon15rf.local; leaf $r bank.example; done
serve() {   # root host -> port; a TLS server presenting that certificate
    local port=$((20000 + RANDOM % 20000))
    openssl s_server -quiet -accept $port -cert "$1-$2.pem" -key "$1-$2.key" -www >/dev/null 2>&1 &
    echo "$! $port"
}
node_check() {   # root host port
    node -e '
const tls = require("node:tls"), fs = require("node:fs");
const s = tls.connect({ host: "127.0.0.1", port: +process.argv[3], servername: process.argv[2], ca: fs.readFileSync(process.argv[1]) },
  () => { console.log("accepted"); s.end(); });
s.on("error", e => console.log("rejected [" + e.code + "]"));' "$1.pem" "$2" "$3"
}
curl_check() {   # root host port
    if curl -s -o /dev/null --max-time 5 --cacert "$1.pem" --resolve "$2:$3:127.0.0.1" "https://$2:$3/"; then echo accepted
    else echo "rejected [curl $?]"; fi
}
printf '%-10s %-17s %-8s %s\n' root host engine result
for r in device control; do
    for h in orcon15rf.local bank.example; do
        printf '%-10s %-17s %-8s %s\n' $r $h apple "$(./sectrust $r.pem $r-$h.pem $h)"
        printf '%-10s %-17s %-8s %s\n' $r $h openssl "$(openssl verify -CAfile $r.pem -verify_hostname $h $r-$h.pem 2>&1 | grep -Eo 'OK$|error [0-9]+ at [0-9]+ depth lookup: .*' | head -1)"
        read -r pid port < <(serve $r $h)
        sleep 0.6
        printf '%-10s %-17s %-8s %s\n' $r $h node "$(node_check $r $h $port)"
        printf '%-10s %-17s %-8s %s\n' $r $h curl "$(curl_check $r $h $port)"
        kill $pid 2>/dev/null || true
    done
done
echo "openssl $(openssl version | cut -d' ' -f2), node $(node -p process.versions.openssl), $(curl --version | head -1 | grep -Eo 'LibreSSL/[0-9.]+'), macOS $(sw_vers -productVersion)"
