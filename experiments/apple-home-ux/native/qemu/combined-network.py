"""Private TAP network and controller commands for test-combined.mjs."""
import asyncio
import base64
import hashlib
import json
import os
import re
from pathlib import Path
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time

ROOT = Path("/probe")
FAN_EP = os.environ.get("ORCON_FAN_ENDPOINT", "1")   # 2 with the bridge model (test-combined.mjs FAN)


def run(*command):
    return subprocess.run(command, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


BRIDGE_LOG = None
CONNECTIONS = 0


def note(*fields):
    # Observation only: one line per bridge event, wall clock for correlation with the host runner.
    if BRIDGE_LOG:
        BRIDGE_LOG.write(f"{time.time():.3f} " + " ".join(map(str, fields)) + "\n")
        BRIDGE_LOG.flush()


async def bridge(reader, writer, port=51826):
    global CONNECTIONS
    CONNECTIONS += 1
    ident = CONNECTIONS
    started = time.monotonic()
    note(ident, port, "accepted")
    # Connect by hand so the kernel's source port is known before the handshake completes.
    outgoing = socket.socket()
    outgoing.setblocking(False)
    connecting = asyncio.ensure_future(asyncio.get_running_loop().sock_connect(outgoing, ("192.0.2.2", port)))
    await asyncio.sleep(0)
    note(ident, port, "connecting", "src", outgoing.getsockname()[1])
    try:
        await connecting
        device, link = await asyncio.open_connection(sock=outgoing)
    except OSError as error:
        note(ident, port, "connect-failed", f"{time.monotonic() - started:.3f}", type(error).__name__)
        outgoing.close()
        writer.close()
        return
    note(ident, port, "connected", f"{time.monotonic() - started:.3f}", "src", link.get_extra_info("sockname")[1])
    moved = {"up": 0, "down": 0}

    async def forward(source, destination, direction):
        reason = "eof"
        try:
            while chunk := await source.read(16384):
                moved[direction] += len(chunk)
                destination.write(chunk)
                await destination.drain()
        except (BrokenPipeError, ConnectionResetError) as error:
            reason = type(error).__name__
        finally:
            note(ident, port, direction + "-closed", f"{time.monotonic() - started:.3f}", reason,
                 "up", moved["up"], "down", moved["down"])
            destination.close()

    await asyncio.gather(forward(reader, link, "up"), forward(device, writer, "down"))


def sniff():
    # Observation only: TCP headers (no payload) of the web and HAP ports on tap0, both directions.
    raw = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.ntohs(0x0003))
    raw.bind(("tap0", 0))
    flags = ((2, "S"), (16, "A"), (8, "P"), (1, "F"), (4, "R"))
    with (ROOT / "tap-tcp.log").open("a") as out:
        while True:
            frame = raw.recv(2048)
            if len(frame) < 54 or frame[12:14] != b"\x08\x00" or frame[23] != 6:
                continue
            tcp = 14 + (frame[14] & 15) * 4
            source, destination, seq, ack = struct.unpack("!HHII", frame[tcp:tcp + 12])
            if {8080, 51826} & {source, destination}:
                names = "".join(name for bit, name in flags if frame[tcp + 13] & bit)
                out.write(f"{time.time():.3f} {source}>{destination} {names} seq={seq} ack={ack}\n")
                out.flush()


def exchange(client):
    client.sendall(b"GET /api/soak HTTP/1.1\r\nHost: 192.0.2.2\r\nConnection: close\r\n\r\n")
    data = b""
    while chunk := client.recv(4096):
        data += chunk
    return data.split(b"\r\n", 1)[0].decode(errors="replace")


def twprobe(wait):
    # Deterministic form of the soak stall: reconnect from the source port of a connection the
    # device closed first, so the device may still hold that 4-tuple in TIME_WAIT.
    with socket.create_connection(("192.0.2.2", 8080), timeout=15) as first:
        port = first.getsockname()[1]
        exchange(first)
    time.sleep(wait)
    again = socket.socket()
    again.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    again.bind(("192.0.2.1", port))
    again.settimeout(30)
    started = time.monotonic()
    try:
        again.connect(("192.0.2.2", 8080))
        connected = time.monotonic() - started
        status = exchange(again)
        print(f"twprobe port={port} wait={wait} connected={connected:.3f} total={time.monotonic() - started:.3f} status={status!r}")
    except OSError as error:
        print(f"twprobe port={port} wait={wait} stalled after={time.monotonic() - started:.3f} error={type(error).__name__}")
    finally:
        again.close()


def slowmem(host="192.0.2.2"):
    # mmdiag's reply against a slow and a vanished reader (Codex R2-04): one client takes the line page a byte at a
    # time through a small window, one resets right after its request; meanwhile other requests must be answered
    # promptly. Prints one JSON line. Observation only.
    import threading
    request = f"GET /api/memory?part=line&from=0 HTTP/1.1\r\nHost: {host}\r\nConnection: close\r\n\r\n".encode()
    result = {}

    def whole(data):
        head, _, body = data.partition(b"\r\n\r\n")
        length = [int(line.split(b":")[1]) for line in head.split(b"\r\n") if line.lower().startswith(b"content-length:")]
        return {"status": head.split(b"\r\n", 1)[0].decode(errors="replace"), "bytes": len(body),
                "content_length": length[0] if length else None, "complete": bool(length) and length[0] == len(body)}

    def slow():
        started = time.monotonic()
        with socket.socket() as client:
            client.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
            client.settimeout(60)
            client.connect((host, 8080))
            client.sendall(request)
            data = b""
            while chunk := client.recv(1):
                data += chunk
                time.sleep(0.005)
        result["slow"] = {**whole(data), "seconds": round(time.monotonic() - started, 2)}

    def timed():
        started = time.monotonic()
        try:
            with socket.create_connection((host, 8080), timeout=15) as client:
                client.sendall(f"GET /api/soak HTTP/1.1\r\nHost: {host}\r\nConnection: close\r\n\r\n".encode())
                data = b""
                while chunk := client.recv(4096):
                    data += chunk
            return {**whole(data), "seconds": round(time.monotonic() - started, 3)}
        except OSError as error:
            return {"error": type(error).__name__, "seconds": round(time.monotonic() - started, 3)}

    reader = threading.Thread(target=slow)
    reader.start()
    time.sleep(0.5)
    result["during_slow"] = [timed() for _ in range(3)]
    with socket.create_connection((host, 8080), timeout=15) as gone:   # ask, then reset at once (RST, no FIN)
        gone.sendall(request)
        gone.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    time.sleep(0.5)
    result["after_reset"] = timed()
    reader.join(90)
    print(json.dumps(result))


def backpressure(host="192.0.2.2"):
    # mmdiag's bounded writer with bodies larger than TCP's send buffer (Codex R3-03), through the fixture route
    # /api/memory-backpressure. Three readers: one that neither reads nor closes for 4 s (the 2 s deadline must cut the
    # reply short), one that reads normally (partial sends, complete), one that resets in the middle. Prints JSON.
    def request(n):
        return f"GET /api/memory-backpressure?bytes={n} HTTP/1.1\r\nHost: {host}\r\nConnection: close\r\n\r\n".encode()

    def drain(sock, limit=None):
        data = b""
        while chunk := sock.recv(65536):
            data += chunk
            if limit and len(data) >= limit:
                break
        return data

    def lengths(data):
        head, _, body = data.partition(b"\r\n\r\n")
        length = [int(line.split(b":")[1]) for line in head.split(b"\r\n") if line.lower().startswith(b"content-length:")]
        return {"content_length": length[0] if length else None, "bytes": len(body)}

    out = {}
    started = time.monotonic()
    with socket.socket() as stall:   # small window, nothing read for 4 s: the server fills it, then waits until its deadline
        stall.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
        stall.settimeout(30)
        stall.connect((host, 8080))
        stall.sendall(request(16384))
        time.sleep(4)
        out["stall"] = {**lengths(drain(stall)), "seconds": round(time.monotonic() - started, 2)}
    started = time.monotonic()
    with socket.create_connection((host, 8080), timeout=30) as normal:
        normal.sendall(request(16384))
        out["normal"] = {**lengths(drain(normal)), "seconds": round(time.monotonic() - started, 2)}
    started = time.monotonic()
    with socket.socket() as reset:
        reset.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
        reset.settimeout(30)
        reset.connect((host, 8080))
        reset.sendall(request(32768))
        got = len(reset.recv(1024))
        reset.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))   # RST in the middle
    out["reset"] = {"bytes_before_reset": got, "seconds": round(time.monotonic() - started, 2)}
    time.sleep(1)
    with socket.create_connection((host, 8080), timeout=15) as after:
        after.sendall(f"GET /api/soak HTTP/1.1\r\nHost: {host}\r\nConnection: close\r\n\r\n".encode())
        out["after"] = lengths(drain(after))
    print(json.dumps(out))


def mdnsprobe(name, qtype, family):
    # One-shot (legacy unicast) mDNS query to the device, as a resolver on the LAN sends it. Prints every
    # record of the answer and additional sections as JSON lines. Observation only.
    types = {"A": 1, "PTR": 12, "TXT": 16, "AAAA": 28, "SRV": 33}
    names = {value: key for key, value in types.items()}
    query = struct.pack("!HHHHHH", 0x4f52, 0, 1, 0, 0, 0)
    query += b"".join(bytes([len(part)]) + part.encode() for part in name.rstrip(".").split(".")) + b"\0"
    query += struct.pack("!HH", types[qtype], 1)
    if family == "6":
        link = subprocess.check_output(["ip", "-6", "addr", "show", "dev", "tap0", "scope", "link"], text=True)
        local = link.split("inet6 ")[1].split("/")[0]
        sock = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
        sock.bind((local, 0, 0, socket.if_nametoindex("tap0")))
        target = ("ff02::fb", 5353, 0, socket.if_nametoindex("tap0"))
    else:
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.bind(("192.0.2.1", 0))
        target = ("224.0.0.251", 5353)
    sock.settimeout(3)
    sock.sendto(query, target)

    def label(data, at):
        parts = []
        while data[at]:
            if data[at] >= 0xC0:
                parts.append(label(data, ((data[at] & 0x3F) << 8) | data[at + 1])[0])
                return ".".join(parts), at + 2
            parts.append(data[at + 1:at + 1 + data[at]].decode(errors="replace"))
            at += 1 + data[at]
        return ".".join(parts), at + 1

    try:
        data, source = sock.recvfrom(4096)
    except socket.timeout:
        print(json.dumps({"query": name, "type": qtype, "family": family, "answer": None}))
        return
    counts = struct.unpack("!HHHH", data[4:12])
    at = 12
    for _ in range(counts[0]):
        at = label(data, at)[1] + 4
    for section, count in (("answer", counts[1]), ("authority", counts[2]), ("additional", counts[3])):
        for _ in range(count):
            owner, at = label(data, at)
            rtype, _, ttl, length = struct.unpack("!HHIH", data[at:at + 10])
            body = data[at + 10:at + 10 + length]
            value = body.hex()
            if rtype == 1:
                value = socket.inet_ntop(socket.AF_INET, body)
            elif rtype == 28:
                value = socket.inet_ntop(socket.AF_INET6, body)
            elif rtype == 12:
                value = label(data, at + 10)[0]
            elif rtype == 33:
                value = {"port": struct.unpack("!H", body[4:6])[0], "target": label(data, at + 16)[0]}
            elif rtype == 16:
                items, i = [], 0
                while i < len(body):
                    items.append(body[i + 1:i + 1 + body[i]].decode(errors="replace"))
                    i += 1 + body[i]
                value = items
            print(json.dumps({"query": name, "family": family, "section": section, "name": owner,
                              "type": names.get(rtype, rtype), "ttl": ttl, "value": value}))
            at += 10 + length


def dupprobe(reuse_after):
    # A delayed duplicate, the risk a short MSL takes: the client's request segment of a connection the
    # device closed is captured on tap0 and replayed, byte for byte, into a new connection from the same
    # source port once the device's TIME_WAIT is over. The new connection's own request must still succeed.
    raw = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.ntohs(0x0003))
    raw.bind(("tap0", 0))
    raw.settimeout(0.2)
    first = socket.create_connection(("192.0.2.2", 8080), timeout=15)
    port = first.getsockname()[1]
    first.sendall(b"GET /api/soak HTTP/1.1\r\nHost: 192.0.2.2\r\nConnection: close\r\n\r\n")
    captured, until = None, time.time() + 3
    while captured is None and time.time() < until:
        try:
            frame = raw.recv(2048)
        except socket.timeout:
            continue
        if len(frame) < 54 or frame[12:14] != b"\x08\x00" or frame[23] != 6:
            continue
        ihl = (frame[14] & 15) * 4
        tcp = 14 + ihl
        source, destination = struct.unpack("!HH", frame[tcp:tcp + 4])
        total = struct.unpack("!H", frame[16:18])[0]
        if source == port and destination == 8080 and total - ihl - (frame[tcp + 12] >> 4) * 4 > 0:
            captured = frame
    while first.recv(4096):
        pass
    first.close()
    time.sleep(reuse_after)
    again = socket.socket()
    again.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    again.bind(("192.0.2.1", port))
    again.settimeout(30)
    started = time.monotonic()
    try:
        again.connect(("192.0.2.2", 8080))
        connected = time.monotonic() - started
        if captured:
            raw.send(captured)   # the old segment arrives inside the new connection
            time.sleep(0.3)
        status = exchange(again)
        print(f"dupprobe port={port} reuse_after={reuse_after} captured={captured is not None} connected={connected:.3f} status={status!r}")
    except OSError as error:
        print(f"dupprobe port={port} reuse_after={reuse_after} captured={captured is not None} failed after={time.monotonic() - started:.3f} error={type(error).__name__}")
    finally:
        again.close()


def webprobe(host="192.0.2.2"):
    # A request from inside the container straight to the device: no Docker port forward, no bridge.
    started = time.monotonic()
    try:
        with socket.create_connection((host, 8080), timeout=15) as client:
            connected = time.monotonic() - started
            client.sendall(f"GET /api/soak HTTP/1.1\r\nHost: {host}\r\nConnection: close\r\n\r\n".encode())
            data = b""
            while chunk := client.recv(4096):
                data += chunk
        status = data.split(b"\r\n", 1)[0].decode(errors="replace")
        print(f"webprobe connected={connected:.3f} total={time.monotonic() - started:.3f} status={status!r}")
    except OSError as error:
        print(f"webprobe failed after={time.monotonic() - started:.3f} error={type(error).__name__}")


async def payload(reader, writer):
    try:
        request = await reader.readuntil(b"\r\n\r\n")
        path = request.split(b" ", 2)[1]
        data = bytearray((ROOT / "ota-test.bin").read_bytes()) if path in {b"/image", b"/truncated", b"/damaged"} else None
        size = len(data) if data is not None else 2 * 1024 * 1024
        if path == b"/damaged":
            data[min(4096, size - 1)] ^= 1
        limit = size // 2 if path == b"/truncated" else size
        writer.write(f"HTTP/1.1 200 OK\r\nContent-Length: {size}\r\nConnection: close\r\n\r\n".encode())
        for offset in range(0, limit, 4096):
            length = min(4096, limit - offset)
            writer.write(bytes(length) if data is None else data[offset:offset + length])
            await writer.drain()
        await asyncio.sleep(.2)
    finally:
        writer.close()


async def boot():
    global BRIDGE_LOG
    os.umask(0o077)
    BRIDGE_LOG = (ROOT / "bridge.log").open("a")
    run("openssl", "req", "-new", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
        "-subj", "/CN=192.0.2.1", "-addext", "subjectAltName=IP:192.0.2.1",
        "-keyout", "/probe/tls.key", "-out", "/probe/tls.pem")
    cert = (ROOT / "tls.pem").read_bytes()
    assert len(cert) < 2048
    with (ROOT / "flash.bin").open("r+b") as flash:
        flash.seek(0x6f1000)
        flash.write(struct.pack("<I", int(time.time())) + cert + b"\0")
        image = ROOT / "ota-test.bin"
        if image.exists():
            contents = image.read_bytes()
            flash.seek(0x6f2000)
            flash.write(struct.pack("<I", len(contents)) + hashlib.sha256(contents).digest())
    run("ip", "tuntap", "add", "dev", "tap0", "mode", "tap")
    process = subprocess.Popen([
        "qemu-system-xtensa", "-nographic", "-machine", "esp32",
        "-nic", "tap,ifname=tap0,script=no,downscript=no,model=open_eth",
        "-drive", "file=/probe/flash.bin,if=mtd,format=raw",
        "-chardev", "socket,id=con,path=/tmp/orcon-uart,server=on,wait=on",
        "-serial", "chardev:con", "-monitor", "none",
    ])
    logfile = ROOT / "serial.log"
    while True:
        try:
            serial, serial_input = await asyncio.open_unix_connection("/tmp/orcon-uart")
            break
        except (FileNotFoundError, ConnectionRefusedError):
            if process.poll() is not None:
                raise RuntimeError("QEMU exited while opening its serial console")
            await asyncio.sleep(.2)

    async def capture():
        with logfile.open("wb", buffering=0) as log:
            while chunk := await serial.read(4096):
                log.write(chunk)

    async def serial_command(reader, writer):
        serial_input.write(await reader.read(1))
        await serial_input.drain()
        writer.close()

    capture_task = asyncio.create_task(capture())
    while process.poll() is None:
        if logfile.exists() and b"COMBINED link-configured" in logfile.read_bytes():
            break
        await asyncio.sleep(.2)
    if process.poll() is not None:
        raise RuntimeError("QEMU exited during boot")
    run("ip", "addr", "add", "192.0.2.1/24", "dev", "tap0")
    run("ip", "link", "set", "tap0", "up")
    threading.Thread(target=sniff, daemon=True).start()
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain("/probe/tls.pem", "/probe/tls.key")
    async with await asyncio.start_unix_server(serial_command, "/tmp/orcon-control"), \
               await asyncio.start_server(bridge, "0.0.0.0", 51826), \
               await asyncio.start_server(lambda r, w: bridge(r, w, 8080), "0.0.0.0", 51827), \
               await asyncio.start_server(lambda r, w: bridge(r, w, 443), "0.0.0.0", 51828), \
               await asyncio.start_server(payload, "192.0.2.1", 8443, ssl=ctx):
        await asyncio.to_thread(process.wait)
    await capture_task


def commission():
    with (ROOT / "flash.bin").open("rb") as flash:
        flash.seek(0x670000)
        (ROOT / "matter.kvs").write_bytes(flash.read(0xC000))
    parser = Path(os.environ["IDF_PATH"]) / "components/nvs_flash/nvs_partition_tool/nvs_tool.py"
    data = subprocess.check_output(["python3", str(parser), "-d", "minimal", "-f", "json", "/probe/matter.kvs"])
    values = {row["key"]: row["data"] for row in json.loads(data) if row["namespace"] == "orcon-id"}
    trust = ROOT / "trust"
    trust.mkdir(exist_ok=True)
    (trust / "root.der").write_bytes(base64.b64decode(values["paa-cert"]))
    (ROOT / "chip-controller").mkdir(exist_ok=True)
    command = ["chip-tool", "pairing", "onnetwork-long", "0x7201", str(values["pin"]),
               str(values["disc"]), "--paa-trust-store-path", str(trust),
               "--bypass-attestation-verifier", "true", "--storage-directory", "/probe/chip-controller",
               "--timeout", "110"]
    log = ROOT / "commission.log"
    with log.open("wb") as output:
        status = subprocess.run(command, stdout=output, stderr=output).returncode
    if status:
        raise SystemExit(f"Test commissioner failed ({status}); see its disposable local log")


def multi_admin():
    """Join and remove a second fabric on the already-paired emulated node."""
    primary, visitor = ROOT / "chip-controller", ROOT / "chip-visitor"
    visitor.mkdir(exist_ok=True)
    primary_node, visitor_node = "0x7201", "0x7202"

    def chip(label, *args, second=False, expect_success=True, timeout=30):
        controller = visitor if second else primary
        command = ["chip-tool", *args, "--storage-directory", str(controller),
                   "--timeout", str(timeout)]
        if second:
            command += ["--commissioner-name", "beta"]
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if (result.returncode == 0) != expect_success:
            raise SystemExit(f"Multi-Admin fixture step {label} returned {result.returncode}")
        return result.stdout

    def fabrics():
        response = chip("read-fabric-count", "operationalcredentials", "read",
                        "commissioned-fabrics", primary_node, "0")
        match = re.search(r"CommissionedFabrics:\s*(\d+)", response)
        if not match:
            raise SystemExit("Multi-Admin fixture did not return a fabric count")
        return int(match[1])

    if fabrics() != 1:
        raise SystemExit("Multi-Admin fixture requires exactly one initial fabric")
    window = chip("open-enhanced-window", "pairing", "open-commissioning-window",
                  primary_node, "1", "180", "1000", "1234")
    code = re.search(r"Manual pairing code: \[([0-9]+)\]", window)
    if not code:
        raise SystemExit("Multi-Admin fixture did not return a synthetic setup code")
    chip("join-visitor", "pairing", "code", visitor_node, code[1],
         "--use-only-onnetwork-discovery", "true", "--paa-trust-store-path", str(ROOT / "trust"),
         "--bypass-attestation-verifier", "true", second=True, timeout=60)
    if fabrics() != 2:
        raise SystemExit("Multi-Admin fixture did not add the second fabric")
    chip("visitor-operational", "fancontrol", "read", "fan-mode", visitor_node, FAN_EP, second=True)
    response = chip("visitor-fabric-index", "operationalcredentials", "read",
                    "current-fabric-index", visitor_node, "0", second=True)
    index = re.search(r"CurrentFabricIndex:\s*(\d+)", response)
    if not index:
        raise SystemExit("Multi-Admin fixture did not return the visitor fabric index")
    chip("remove-visitor", "operationalcredentials", "remove-fabric", index[1], primary_node, "0")
    if fabrics() != 1:
        raise SystemExit("Multi-Admin fixture did not remove the visitor fabric")
    chip("primary-still-operational", "fancontrol", "read", "fan-mode", primary_node, FAN_EP)
    chip("visitor-denied", "fancontrol", "read", "fan-mode", visitor_node, FAN_EP,
         second=True, expect_success=False, timeout=12)
    print("Multi-Admin: fabrics 1 -> 2 -> 1; primary retained; removed visitor denied")



FIVE = [("beta", "0x7202"), ("gamma", "0x7203"), ("4", "0x7204"), ("5", "0x7205")]   # chip-tool: names, or fabric ID >= 4


def fabrics5():
    """Join four more fabrics (CONFIG_MAX_FABRICS = 5) to the paired node, each a chip-tool identity with its own
    storage, so each has its own root and fabric ID. The primary opens an enhanced window for each join.
    MATTER-MEMORY-INTEGRATION.md 2.2: object pools at the specified capacity (5 fabrics, 3 subscriptions each)."""
    primary = ROOT / "chip-controller"

    def chip(label, storage, *args, name=None, timeout=60):
        command = ["chip-tool", *args, "--storage-directory", str(storage), "--timeout", str(timeout)]
        if name:
            command += ["--commissioner-name", name]
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if result.returncode:
            raise SystemExit(f"five-fabric step {label} returned {result.returncode}")
        return result.stdout

    def count():
        out = chip("fabric-count", primary, "operationalcredentials", "read", "commissioned-fabrics", "0x7201", "0")
        return int(re.search(r"CommissionedFabrics:\s*(\d+)", out)[1])

    for i, (name, node) in enumerate(FIVE, start=2):
        if count() != i - 1:
            raise SystemExit(f"five-fabric fixture expected {i - 1} fabrics before joining {name}")
        window = chip(f"window-{name}", primary, "pairing", "open-commissioning-window", "0x7201", "1", "180", "1000",
                      str(3840 + i))
        code = re.search(r"Manual pairing code: \[([0-9]+)\]", window)
        if not code:
            raise SystemExit(f"five-fabric fixture got no setup code for {name}")
        storage = ROOT / f"chip-f{i}"
        storage.mkdir(exist_ok=True)
        chip(f"join-{name}", storage, "pairing", "code", node, code[1], "--use-only-onnetwork-discovery", "true",
             "--paa-trust-store-path", str(ROOT / "trust"), "--bypass-attestation-verifier", "true", name=name, timeout=90)
        chip(f"read-{name}", storage, "fancontrol", "read", "fan-mode", node, FAN_EP, name=name)
    print(f"Five fabrics: {count()} commissioned, each operational through its own identity")


def fabrics5_remove():
    """Remove the four extra fabrics again; the primary stays."""
    primary = ROOT / "chip-controller"
    for i, (name, node) in enumerate(FIVE, start=2):
        storage = ROOT / f"chip-f{i}"
        out = subprocess.run(["chip-tool", "operationalcredentials", "read", "current-fabric-index", node, "0",
                              "--storage-directory", str(storage), "--commissioner-name", name, "--timeout", "30"],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True).stdout
        index = re.search(r"CurrentFabricIndex:\s*(\d+)", out)
        if not index:
            raise SystemExit(f"five-fabric removal could not read the index of {name}")
        subprocess.run(["chip-tool", "operationalcredentials", "remove-fabric", index[1], "0x7201", "0",
                        "--storage-directory", str(primary), "--timeout", "30"], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    print("Five fabrics: the four extra fabrics removed")


if __name__ == "__main__":
    if sys.argv[1] == "fabrics5":
        fabrics5()
    elif sys.argv[1] == "fabrics5-remove":
        fabrics5_remove()
    elif sys.argv[1] == "boot":
        asyncio.run(boot())
    elif sys.argv[1] == "commission":
        commission()
    elif sys.argv[1] == "multi-admin":
        multi_admin()
    elif sys.argv[1] == "webprobe":
        webprobe(*sys.argv[2:3])
    elif sys.argv[1] == "slowmem":
        slowmem(*sys.argv[2:3])
    elif sys.argv[1] == "backpressure":
        backpressure(*sys.argv[2:3])
    elif sys.argv[1] == "mdnsprobe":
        mdnsprobe(sys.argv[2], sys.argv[3], sys.argv[4])
    elif sys.argv[1] == "dupprobe":
        dupprobe(float(sys.argv[2]))
    elif sys.argv[1] == "netem":
        subprocess.run(["tc", "qdisc", "del", "dev", "tap0", "root"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if sys.argv[2] == "on":
            run("tc", "qdisc", "add", "dev", "tap0", "root", "netem", "delay", "40ms", "25ms", "duplicate", "5%", "reorder", "10%", "50%")
        print(subprocess.check_output(["tc", "qdisc", "show", "dev", "tap0"], text=True).strip())
    elif sys.argv[1] == "twprobe":
        twprobe(float(sys.argv[2]))
    elif sys.argv[1] == "serial" and sys.argv[2] in {"m", "n", "t", "o", "c", "w", "x", "b", "v", "p", "k", "a", "r", "i", "q", "Q", "j", "l", "R", "T", "f", "P", "D", "H", "G", "A"}:
        with socket.socket(socket.AF_UNIX) as control:
            control.connect("/tmp/orcon-control")
            control.sendall(sys.argv[2].encode())
