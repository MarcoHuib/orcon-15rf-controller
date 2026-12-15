// The emulator, TAP network, trust material and controller stores are disposable.
import assert from "node:assert/strict";
import { execFile, spawn } from "node:child_process";
import { X509Certificate, createHash, generateKeyPairSync, randomBytes, randomUUID } from "node:crypto";
import { request as httpsRequest } from "node:https";
import { once } from "node:events";
import { connect as tcpConnect } from "node:net";
import { chmod, copyFile, cp, mkdir, mkdtemp, open, readFile, rm, writeFile } from "node:fs/promises";
import { createRequire } from "node:module";
import { dirname, join } from "node:path";
import { tmpdir } from "node:os";
import { setTimeout as delay } from "node:timers/promises";
import { fileURLToPath } from "node:url";
import { promisify } from "node:util";

const root = fileURLToPath(new URL("../../../../", import.meta.url));
// A frozen copy of a build (flash.bin, test-pin, sdkconfig, app) can be tested while another variant builds.
const build = process.env.ORCON_COMBINED_BUILD ?? join(root, "idf/build/native-qemu-combined");
const python = fileURLToPath(new URL("./combined-network.py", import.meta.url));
const hash = createHash("sha256").update(await readFile(join(root, "test/qemu/Dockerfile"))).digest("hex").slice(0, 12);
const image = `orcon-qemu-memtest:${hash}`;
const scenario = process.argv[2] ?? "all";
// The fan endpoint: 1 in the default fixture (no bridge), 2 with the bridge model of the firmware (layers/bridge.defaults).
const FAN = process.env.ORCON_FAN_ENDPOINT ?? "1";
assert.ok(["all", "storage", "maintenance", "trial", "soak", "pair-smoke", "fabrics5", "timewait", "admin", "revoke", "mdns", "mdns-matter", "retained", "msl"].includes(scenario), "Unknown Combined test scenario");
const port = Number(process.env.ORCON_QEMU_HAP_PORT ?? 51861);
const webPort = port + 10;
const httpsPort = port + 20;
const pin = (await readFile(join(build, "test-pin"), "utf8")).trim();
const work = await mkdtemp(join(tmpdir(), "orcon-combined-"));
await chmod(work, 0o700);
const results = join(build, "results", scenario === "all" ? "." : scenario,
    scenario === "trial" ? String(port) : ".");
await mkdir(results, { recursive: true });

const exec = promisify(execFile);
const docker = (args, timeout = 120000) => exec("docker", args, { timeout, maxBuffer: 8 * 1024 * 1024 });
let container, directory, logfile, matterSession;
const clients = new Set();
let hapLibrary;

function loadHapClient() {
    if (hapLibrary) return hapLibrary;
    const prefix = process.env.ORCON_HAP_CLIENT;
    if (!prefix) throw new Error("Set ORCON_HAP_CLIENT to a directory with hap-controller 0.10.2");
    const load = createRequire(join(prefix, "package.json"));
    const lib = dirname(load.resolve("hap-controller"));
    hapLibrary = {
        HttpClient: load(join(lib, "transport/ip/http-client.js")).default,
        PairMethods: load(join(lib, "protocol/pairing-protocol.js")).PairMethods,
    };
    // hap-controller 0.10.2 never closes a connection whose Pair Verify failed (it is not yet its default
    // connection). A real controller does; otherwise every refused attempt holds a HAP session slot.
    const verify = hapLibrary.HttpClient.prototype._pairVerify;
    hapLibrary.HttpClient.prototype._pairVerify = async function (connection) {
        try { return await verify.call(this, connection); }
        catch (error) { connection.close(); throw error; }
    };
    return hapLibrary;
}

async function waitFor(regex, timeout = 100000, file = logfile, offset = 0, allowExpectedPanic = false) {
    const until = Date.now() + timeout;
    let log = "";
    do {
        log = await readFile(file, "utf8").catch(() => "");
        const match = log.slice(offset).match(regex);
        if (match) return match;
        if (!allowExpectedPanic && /COMBINED failed:|assert failed|Guru Meditation/.test(log)) break;
        await delay(150);
    } while (Date.now() < until);
    throw new Error(`Missing ${regex} in ${file}\n${log.slice(-1800)}`);
}
async function quit() {
    for (const client of clients) client.close();
    clients.clear();
    matterSession?.stdin.end();
    matterSession = undefined;
    if (!container) return;
    await docker(["rm", "-f", container], 10000).catch(() => {});
    container = undefined;
}
// The owner's recovery key file (an encrypted PKCS#8 PEM, as the installation wizard hands it out) and the
// registered public key the fixture compares it with.
const ownerPassphrase = randomBytes(9).toString("base64url");
const ownerPair = generateKeyPairSync("ec", { namedCurve: "P-256", publicKeyEncoding: { type: "spki", format: "der" },
    privateKeyEncoding: { type: "pkcs8", format: "pem", cipher: "aes-256-cbc", passphrase: ownerPassphrase } });
const ownerKey = { pem: ownerPair.privateKey, q: ownerPair.publicKey.subarray(-65) };
async function boot(label, mask, previousFlash, damage) {
    directory = join(work, label);
    logfile = join(directory, "serial.log");
    await mkdir(directory);
    const flash = join(directory, "flash.bin");
    await copyFile(previousFlash ?? join(build, "flash.bin"), flash);
    if (mask === 6) {
        await copyFile(process.env.ORCON_TRIAL_IMAGE ?? process.env.ORCON_BETA2_IMAGE ??
            join(build, "orcon_qemu_memtest.bin"), join(directory, "ota-test.bin"));
    }
    const imageFile = await open(flash, "r+");
    try {
        await imageFile.write(Buffer.from(String(mask)), 0, 1, 0x6f0000);
        // Fixture stand-in for the owner store: the registered owner public key.
        await imageFile.write(ownerKey.q, 0, 65, 0x6f3000);
        if (damage === "page") await imageFile.write(Buffer.from([0]), 0, 1, 0x67c000);
        if (damage === "uncommitted-setup") {
            const start = 0x67c000;
            const pages = Buffer.alloc(0xc000);
            assert.equal((await imageFile.read(pages, 0, pages.length, start)).bytesRead, pages.length);
            let entry;
            for (let at = 0; at < pages.length; at += 32) {
                if (at % 4096 < 64 || pages[at + 1] !== 0x48) continue; // NVS blob-index record
                if (pages.toString("ascii", at + 8, at + 14) === "setup\0") { entry = at; break; }
            }
            assert.ok(entry !== undefined, "Expected the committed HAP setup index");
            // Model a torn setup index by removing its CRC, leaving the rest of the flash image intact.
            await imageFile.write(Buffer.alloc(4, 0xff), 0, 4, start + entry + 4);
        }
    }
    finally { await imageFile.close(); }
    container = `orcon-combined-${process.pid}`;
    await docker(["run", "--rm", "-d", "--name", container, "--cap-add", "NET_ADMIN",
        "--device", "/dev/net/tun", "--sysctl", "net.ipv6.conf.all.disable_ipv6=0",
        "-p", `127.0.0.1:${port}:51826`, "-p", `127.0.0.1:${webPort}:51827`, "-p", `127.0.0.1:${httpsPort}:51828`,
        "-v", `${directory}:/probe`, "-v", `${python}:/orcon-net.py:ro`,
        "--entrypoint", "python3", image, "/orcon-net.py", "boot"]);
    const runtimeMask = mask === "M" ? 1 : mask < 4 ? mask : mask === 9 ? 3 : mask === 8 ? 2 : 0;
    await waitFor(new RegExp(`COMBINED ready mask=${runtimeMask} .*`));
}
async function snapshot(name, command = "m") {
    const before = (await readFile(logfile, "utf8")).length;
    await docker(["exec", container, "python3", "/orcon-net.py", "serial", command]);
    // Only a complete line: the serial log can be read while the device is still writing it.
    const [measurement] = await waitFor(command === "m" ? /COMBINED requested [^\r\n]*(?=\r?\n)/ : /COMBINED tls result=[^\r\n]*(?=\r?\n)/,
        30000, logfile, before);
    console.log(`${name} ${measurement}`);
    if (command === "m") {
        const [, minimum, largest] = measurement.match(/ minimum=(\d+) largest=(\d+)/);
        assert.ok(Number(minimum) >= 76000 && Number(largest) >= 32000, `OTA floor failed during ${name}`);
    }
    return measurement;
}
function hap(keys) {
    const { HttpClient } = loadHapClient();
    const client = new HttpClient("orcon-combined", "127.0.0.1", port, keys,
        { usePersistentConnections: true, subscriptionsUseSameConnection: true });
    clients.add(client);
    return client;
}
async function withDeadline(label, request, timeout = 25000) {
    const timer = new AbortController();
    try {
        return await Promise.race([request, delay(timeout, undefined, { signal: timer.signal })
            .then(() => { throw new Error(`Timed out: ${label}`); })]);
    } finally { timer.abort(); }
}
async function pair() {
    const client = hap();
    await windowCommand("o", "open");
    await withDeadline("Pair Setup", client.pairSetup(pin, loadHapClient().PairMethods.PairSetup));
    return client;
}
async function windowCommand(command, state) {
    const offset = (await readFile(logfile, "utf8")).length;
    await docker(["exec", container, "python3", "/orcon-net.py", "serial", command]);
    await waitFor(new RegExp(`COMBINED window=${state}`), 15000, logfile, offset);
}
// One plain HTTP/1.1 connection to the HAP port whose lifetime the test owns (no pool, no reconnect).
function rawHap() {
    const socket = tcpConnect({ host: "127.0.0.1", port });
    let data = Buffer.alloc(0), closed = false, wake;
    socket.on("data", chunk => { data = Buffer.concat([data, chunk]); wake?.(); });
    socket.on("close", () => { closed = true; wake?.(); });
    socket.on("error", () => {});
    const ready = once(socket, "connect");
    return {
        get closed() { return closed; },
        async request(head, body = Buffer.alloc(0), timeout = 8000) {   // status code, "closed" or "timeout"
            await ready;
            data = Buffer.alloc(0);
            if (!closed) socket.write(Buffer.concat([Buffer.from(`${head}\r\nHost: orcon\r\nContent-Length: ${body.length}\r\n\r\n`), body]));
            for (const until = Date.now() + timeout; Date.now() < until;) {
                const end = data.indexOf("\r\n\r\n");
                if (end >= 0) {
                    const header = data.subarray(0, end).toString("latin1");
                    const length = Number(header.match(/content-length: *(\d+)/i)?.[1] ?? 0);
                    if (data.length >= end + 4 + length) return Number(header.match(/^HTTP\/1\.1 (\d{3})/)[1]);
                }
                if (closed) return "closed";
                await new Promise(resolve => { wake = resolve; setTimeout(resolve, 100); });
            }
            return "timeout";
        },
        close() { socket.end(); },
    };
}
const pairSetupM1 = ["POST /pair-setup HTTP/1.1\r\nContent-Type: application/pairing+tlv8", Buffer.from([6, 1, 1, 0, 1, 0])];
const unauthenticated = "GET /accessories HTTP/1.1";
async function pairSetupStatus() {
    const connection = rawHap();
    try { return await connection.request(...pairSetupM1); }
    finally { connection.close(); }
}
async function addController(admin, keys, isAdmin = false) {
    const identity = randomUUID();
    const pair = generateKeyPairSync("ed25519");
    const publicKey = pair.publicKey.export({ type: "spki", format: "der" }).subarray(-32);
    const seed = pair.privateKey.export({ type: "pkcs8", format: "der" }).subarray(-32);
    await admin.addPairing(identity, publicKey, isAdmin);
    const data = { ...keys, iOSDevicePairingID: Buffer.from(identity).toString("hex"),
        iOSDeviceLTPK: publicKey.toString("hex"), iOSDeviceLTSK: Buffer.concat([seed, publicKey]).toString("hex") };
    return { client: hap(data), identity, data };
}
async function attempt(label, keys) {
    const client = hap(keys);
    try { return await timed(label, outlets(client)); }
    finally { await client.close(); clients.delete(client); }
}
async function outlets(client) {
    const kind = value => value.toUpperCase().replace(/^0+(?=[0-9A-F])/, "").split("-")[0];
    const { accessories } = await withDeadline("accessory inventory", client.getAccessories());
    const services = accessories[0].services.filter(service => kind(service.type) === "47");
    assert.equal(services.length, 5);
    return services.map(service => `1.${service.characteristics.find(value => kind(value.type) === "25").iid}`);
}
async function matterPair() {
    // The setup code is read from private fixture flash inside the test container.
    await docker(["exec", container, "python3", "/orcon-net.py", "commission"], 150000);
}
const matterLog = () => join(directory, "matter-subscription.log");
async function matterCommand(response, ...args) {
    const log = matterLog();
    const offset = (await readFile(log, "utf8")).length;
    matterSession.stdin.write(args.join(" ") + "\n");
    await waitFor(response, 40000, log, offset);
}
async function subscribeMatter() {
    const log = matterLog();
    const file = await open(log, "w");
    try {
        matterSession = spawn("docker", ["exec", "-i", container, "chip-tool", "interactive",
            "start", "--storage-directory", "/probe/chip-controller"], { stdio: ["pipe", file.fd, file.fd] });
        matterSession.once("error", err => console.error(err.message));
    } finally { await file.close(); }
    await matterCommand(/Subscription established|SubscribeResponseMessage/i, "fancontrol", "subscribe",
        "fan-mode", "0", "10", "0x7201", FAN, "--keepSubscriptions", "true", "--timeout", "30");
    assert.equal(matterSession.exitCode, null, "Matter controller must remain online");
}
async function record(label) {
    if (logfile) await copyFile(logfile, join(results, `${label}.log`));
    for (const extra of ["bridge", "tap-tcp"])
        if (directory) await copyFile(join(directory, `${extra}.log`), join(results, `${label}-${extra}.log`)).catch(() => {});
    await quit();
}
async function timed(leg, request) {
    const started = Date.now();
    try { await request; return { leg, ok: true, ms: Date.now() - started }; }
    catch (error) { return { leg, ok: false, ms: Date.now() - started, error: `${error.name}: ${error.message}` }; }
}
function webRequest(path = "/api/soak") {
    return fetch(`http://127.0.0.1:${webPort}${path}`, {
        headers: { Connection: "close" }, signal: AbortSignal.timeout(15000),
    }).then(async r => { assert.equal(r.status, 200); assert.ok(Number.isInteger((await r.json()).unit)); });
}
// The firmware's memory diagnostics in an mmdiag fixture (build-fixture.sh ... mmdiag): summary, lows and events to
// results/<label>-memory*.json. A fixture without them answers 404: nothing is written.
// Every page of every mmdiag part (Codex R2-10): complete bodies (Content-Length), valid JSON, all line pages. With
// ORCON_EXPECT_MMDIAG=1 a missing route fails, and boot_metrics.py --check-pages judges the pages as for boot modes 1/3.
const expectMmdiag = process.env.ORCON_EXPECT_MMDIAG === "1";
async function memoryDump(label, strict = true) {
    const pages = {};
    for (const part of ["", "phases", "lows", "events", "line"]) {
        for (let from = 0; ;) {
            const response = await fetch(`http://127.0.0.1:${webPort}/api/memory${part ? `?part=${part}&from=${from}` : ""}`,
                { headers: { Connection: "close" }, signal: AbortSignal.timeout(15000) });
            const text = await response.text();
            if (response.status === 404 && !expectMmdiag) return;
            assert.equal(response.status, 200, `GET /api/memory ${part} from ${from}`);
            assert.equal(Number(response.headers.get("content-length")), Buffer.byteLength(text), `whole body: ${part} ${from}`);
            const body = JSON.parse(text);
            (pages[part || "summary"] ??= []).push(body);
            const rows = part ? body[part] : [];
            if (!rows.length || body.from + rows.length >= body.total) break;
            from = body.from + rows.length;
        }
    }
    const file = join(results, `${label}-memory.json`);
    await writeFile(file, JSON.stringify(pages, null, 1));
    const body = pages.summary[0];
    console.log(`${label} memory: variant ${body.variant} min8 ${body.min8} observed ${body.observed_low} largest ` +
        `${body.largest8} alloc_failures ${body.alloc_failures} timer ${JSON.stringify(body.timer)} reply ` +
        `${JSON.stringify(body.reply)} tables ${JSON.stringify(body.tables)}`);
    if (expectMmdiag && strict)
        await exec("python3", [join(root, "experiments/matter-lite/boot_metrics.py"), "--check-pages", file]);
    return pages;
}
async function reconnectMatter() {
    // A new controller process means a new CASE session and a new subscription on the device.
    const previous = matterSession;
    matterSession = undefined;
    const exited = previous.exitCode !== null ? Promise.resolve() : once(previous, "exit");
    previous.stdin.end("quit\n");
    try { await withDeadline("chip-tool exit", exited, 20000); }
    catch {
        await docker(["exec", container, "pkill", "-f", "chip-tool interactive"]).catch(() => {});
        await withDeadline("chip-tool stop", exited, 20000);
    }
    await subscribeMatter();
}
function trend(samples) {
    // Least-squares slope of quiescent free heap, in bytes per hour, plus first/last fifth medians.
    const n = samples.length;
    const mean = key => samples.reduce((sum, item) => sum + item[key], 0) / n;
    const [t, free] = [mean("t"), mean("internal")];
    const slope = samples.reduce((sum, item) => sum + (item.t - t) * (item.internal - free), 0) /
        samples.reduce((sum, item) => sum + (item.t - t) ** 2, 0);
    const median = list => list.map(item => item.internal).sort((a, b) => a - b)[Math.floor(list.length / 2)];
    const fifth = Math.max(1, Math.floor(n / 5));
    return { samples: n, bytesPerHour: Math.round(slope * 3600000), firstFifthMedian: median(samples.slice(0, fifth)),
        lastFifthMedian: median(samples.slice(-fifth)), lowestMinimum: Math.min(...samples.map(item => item.minimum)),
        lowestLargest: Math.min(...samples.map(item => item.largest)), maxSockets: Math.max(...samples.map(item => item.sockets)) };
}
// Observation after a failed leg: the device's TCP view, a request that skips Docker and the bridge,
// and a second request over the same host path.
async function diagnoseFailure(failure) {
    const offset = (await readFile(logfile, "utf8")).length;
    await docker(["exec", container, "python3", "/orcon-net.py", "serial", "n"]);
    const [tcp] = await waitFor(/COMBINED tcp [^\r\n]*(?=\r?\n)/, 30000, logfile, offset);
    const { stdout } = await docker(["exec", container, "python3", "/orcon-net.py", "webprobe"], 30000)
        .catch(error => ({ stdout: `webprobe error ${error.message}` }));
    const retry = await timed("host retry", webRequest());
    const detail = (await readFile(logfile, "utf8")).slice(offset).match(/COMBINED pcb (?:web|hap) [^\r\n]*/g) ?? [];
    Object.assign(failure, { tcp, pcbs: detail, direct: stdout.trim(), retry });
    console.log(JSON.stringify(failure));
}
async function revokeController(admin, adminKeys, controller) {
    const identifier = Buffer.from(controller.identity);
    await withDeadline("remove pairing", admin.removePairing(identifier));
    await controller.client.close();
    clients.delete(controller.client);
    // Immediately, without a settle delay or retry: since hap-sdk.patch a deferred close of the removed
    // controller's session can no longer hit a new connection. Helper connections are closed again so
    // repeated runs do not fill HAP's connection table.
    const lister = hap(adminKeys);
    const revoked = hap(controller.data);
    try {
        const remaining = await withDeadline("list remaining pairings", lister.listPairings());
        assert.ok(!remaining.get(1)?.includes(identifier));
        await assert.rejects(() => outlets(revoked), /M4: Error: 2/);
    } finally {
        for (const client of [lister, revoked]) { await client.close(); clients.delete(client); }
    }
}
async function validateStorage(pairedFlash, keys, modes) {
    await boot("paired-both-off", 0, pairedFlash);
    const disabledFlash = join(directory, "flash.bin");
    await record("paired-both-off");
    await boot("paired-hap-reenabled", 2, disabledFlash);
    assert.deepEqual(await outlets(hap(keys)), modes);
    await record("paired-hap-reenabled");
    await boot("new-owner", 4, pairedFlash);
    await waitFor(/COMBINED storage-rejected=setup-or-owner-mismatch/);
    await record("new-owner");
    await boot("damaged-hap-storage", 5, pairedFlash, "page");
    await waitFor(/COMBINED storage-rejected=storage/);
    const before = await readFile(pairedFlash);
    const after = await readFile(join(directory, "flash.bin"));
    // Neither the default NVS (owner/Wi-Fi/RF) nor Matter NVS is touched.
    for (const [at, end] of [[0x9000, 0xe000], [0x670000, 0x67c000]]) {
        assert.ok(before.subarray(at, end).equals(after.subarray(at, end)));
    }
    await record("damaged-hap-storage");
    await boot("torn-hap-setup", 5, pairedFlash, "uncommitted-setup");
    await waitFor(/COMBINED storage-rejected=(setup-or-owner-mismatch|storage)/);
    await record("torn-hap-setup");
    await boot("hap-reset", 7, pairedFlash);
    await waitFor(/COMBINED HAP reset finished/);
    const resetFlash = join(directory, "flash.bin");
    const erased = await readFile(resetFlash);
    assert.ok(erased.subarray(0x67c000, 0x688000).every(byte => byte === 0xff));
    for (const [at, end] of [[0x9000, 0xe000], [0x670000, 0x67c000]])
        assert.ok(before.subarray(at, end).equals(erased.subarray(at, end)));
    await record("hap-reset");
    await boot("hap-reprovisioned", 2, resetFlash);
    const newlyPaired = await pair();
    assert.deepEqual(await outlets(newlyPaired), modes);
    await assert.rejects(() => outlets(hap(keys)), /signature|verify|Error/i);
    await record("hap-reprovisioned");
    console.log("Storage: re-enable, changed owner, damaged page, torn index, physical HAP erase and re-pair passed");
}
async function storageOnly() {
    await boot("storage-pair", 3);
    const offset = (await readFile(logfile, "utf8")).length;
    await docker(["exec", container, "python3", "/orcon-net.py", "serial", "k"]);
    await waitFor(/COMBINED SRP verifier=matches/, 15000, logfile, offset);
    assert.equal(await pairSetupStatus(), 503, "new accessories start closed at the HTTP route");
    await windowCommand("o", "open");
    // An actual SRP exchange starts on this socket. Closing the window must
    // interrupt it and deny a new request on the same TCP listener.
    const exchange = rawHap();
    assert.equal(await exchange.request(...pairSetupM1), 200);
    await windowCommand("c", "closed");
    assert.equal(await exchange.request(unauthenticated), "closed");
    assert.equal(await pairSetupStatus(), 503);
    const controller = await pair();
    const modes = await outlets(controller);
    const keys = controller.getLongTermData();
    const guest = await addController(controller, keys);
    assert.deepEqual(await outlets(guest.client), modes);
    await revokeController(controller, keys, guest);
    const survivor = hap(keys);
    assert.deepEqual(await outlets(survivor), modes);
    await windowCommand("c", "closed");
    assert.deepEqual(await outlets(survivor), modes);
    await snapshot("unpaired controller rejected; administrator retained");
    const pairedFlash = join(directory, "flash.bin");
    await record("storage-pair");
    await validateStorage(pairedFlash, keys, modes);
}
async function maintenanceOnly() {
    await boot("maintenance", 6);
    await waitFor(/COMBINED maintenance requested=3 runtime=0/);
    await snapshot("maintenance before TLS");
    assert.match(await snapshot("maintenance TLS", "t"), /ESP_OK status=200 bytes=2097152/);
    const sample = await snapshot("maintenance after TLS");
    assert.match(sample, /mask=0 .*commits=0 unit=4/);
    for (const [command, expected] of [["x", "ESP_FAIL"], ["b", "ESP_ERR_INVALID_CRC"], ["w", "ESP_OK"]]) {
        const offset = (await readFile(logfile, "utf8")).length;
        await docker(["exec", container, "python3", "/orcon-net.py", "serial", command]);
        const [measurement] = await waitFor(new RegExp(`COMBINED flash mode=${command} result=${expected} selected_unchanged=1`),
            60000, logfile, offset);
        console.log(measurement);
        await snapshot(`maintenance after flash ${command}`);
    }
    await record("maintenance");
    await boot("power-cut", 6);
    const before = await readFile(join(directory, "flash.bin"));
    const app = await readFile(join(directory, "ota-test.bin"));
    await docker(["exec", container, "python3", "/orcon-net.py", "serial", "p"]);
    await waitFor(/COMBINED power-cut-ready/, 60000);
    const interruptedFlash = join(directory, "flash.bin");
    await record("power-cut");
    const after = await readFile(interruptedFlash);
    assert.ok(after.subarray(0xe000, 0x10000).equals(before.subarray(0xe000, 0x10000)));
    assert.ok(after.subarray(0x340000, 0x341000).every(byte => byte === 0xff));
    assert.ok(after.subarray(0x341000, 0x340000 + app.length).equals(app.subarray(4096)));
    await boot("power-cut-recovered", 0, interruptedFlash);
    await waitFor(/Loaded app from partition at offset 0x10000/);
    await record("power-cut-recovered");
    console.log("Power cut with complete body before digest approval left an unbootable inactive slot and app0 recovered");
}
async function trialOnly() {
    assert.ok(process.env.ORCON_TRIAL_IMAGE, "Set ORCON_TRIAL_IMAGE to the local beta 2 or Combined app binary");
    const app = await readFile(process.env.ORCON_TRIAL_IMAGE);
    console.log(`Trial image bytes=${app.length} sha256=${createHash("sha256").update(app).digest("hex")}`);
    let pairedFlash, controllerStore, keys, modes;
    if (process.env.ORCON_HAP_CLIENT) {
        await boot("trial-preparation", 3);
        const controller = await pair();
        modes = await outlets(controller);
        keys = controller.getLongTermData();
        await matterPair();
        pairedFlash = join(directory, "flash.bin");
        controllerStore = join(directory, "chip-controller");
        await record("paired-before-trial");
        // Realistic stored state (a Matter fabric, a HAP pairing) for test-dryrun-rollback.py --state as well, and the
        // controller that commissioned it, for the retained-state scenario.
        await copyFile(pairedFlash, join(results, "paired-state-flash.bin"));
        await cp(controllerStore, join(results, "paired-controller"), { recursive: true });
    }
    await boot("trial", 6, pairedFlash);
    const offset = (await readFile(logfile, "utf8")).length;
    await docker(["exec", container, "python3", "/orcon-net.py", "serial", "v"]);
    await waitFor(/COMBINED trial result=ESP_OK address=00340000/, 60000, logfile, offset);
    await waitFor(/Loaded app from partition at offset 0x340000/, 60000, logfile, offset);
    // Both firmware images hit QEMU's unimplemented Wi-Fi PHY. The real
    // bootloader must then reject the unconfirmed app and return to app0.
    await waitFor(/Loaded app from partition at offset 0x340000[\s\S]*Loaded app from partition at offset 0x10000/,
        60000, logfile, offset, true);
    const rolledBack = join(directory, "flash.bin");
    await record("rollback");
    const contents = await readFile(rolledBack);
    assert.ok(contents.subarray(0x340000, 0x340000 + app.length).equals(app), "trial uses the exact app image");
    if (pairedFlash) {   // shared storage byte for byte (Codex R2-08): NVS, Matter's KVS and the HAP region
        const before = await readFile(pairedFlash);
        for (const [name, start, end] of [["nvs", 0x9000, 0xe000], ["matter-kvs", 0x670000, 0x67c000], ["hap", 0x67c000, 0x688000]])
            assert.ok(before.subarray(start, end).equals(contents.subarray(start, end)), `${name} changed by the trial and rollback`);
        console.log("Shared storage (nvs, matter-kvs, hap) byte for byte unchanged by the trial and its rollback");
    }
    // A soft restart can leave QEMU's timer/PHY model dirty. A fresh emulator
    // process now checks the same rolled-back flash with the original settings.
    await boot("rollback-recovered", keys ? 3 : 0, rolledBack);
    if (keys) {
        assert.deepEqual(await outlets(hap(keys)), modes);
        await cp(controllerStore, join(directory, "chip-controller"), { recursive: true });
        await subscribeMatter();
    }
    await record("rollback-recovered");
    console.log(`Bootloader trial and rollback to app0 passed${keys ? " with retained HAP and Matter pairings" : ""}`);
}
// Keep commissioning measurements reproducible without the longer socket churn in soakOnly().
async function pairSmokeOnly() {
    await boot("pair-smoke", 9);
    await snapshot("before Matter commissioning");
    await matterPair();
    await subscribeMatter();
    await snapshot("before HAP Pair Setup");
    const client = await pair();
    const modes = await outlets(client);
    await client.subscribeCharacteristics(modes);
    const report = await client.getCharacteristics(modes);
    assert.equal(report.characteristics.filter(item => item.value).length, 1);
    const afterPairing = (await readFile(logfile, "utf8")).length;
    await matterCommand(/WriteResponseMessage|Write response success/i, "fancontrol", "write",
        "fan-mode", "2", "0x7201", FAN);
    await waitFor(/COMBINED sample .* commits=1 unit=2 /, 20000, logfile, afterPairing);
    const mirrored = await client.getCharacteristics(modes);
    const active = mirrored.characteristics.filter(item => item.value).map(({ aid, iid }) => `${aid}.${iid}`);
    assert.deepEqual(active, [modes[1]], "HAP must report the Matter command after the simulated RF confirmation");
    await client.setCharacteristics({ [modes[2]]: true });
    await waitFor(/COMBINED sample .* commits=2 unit=3 /, 20000, logfile, afterPairing);
    await snapshot("after both pairings, subscriptions and writes");
    if (process.env.ORCON_TEST_MULTI_ADMIN === "1") {
        const { stdout } = await docker(["exec", "-e", `ORCON_FAN_ENDPOINT=${FAN}`, container, "python3", "/orcon-net.py", "multi-admin"], 240000);
        console.log(stdout.trim());
        await snapshot("after selective Matter fabric removal");
    }
    await memoryDump("pair-smoke");
    await record("pair-smoke");
}
// MATTER-MEMORY-INTEGRATION.md 2.2: the node at its specified capacity. Five fabrics (CONFIG_MAX_FABRICS), three
// subscriptions each (the spec 8.5.1 minimum), a write reported to all of them, then one subscription more than the
// quota. With bounded heap pools CHIP's own quota decides as with static pools; with unbounded ones it may not.
async function controllerSession(name, storage) {
    const log = join(directory, `matter-${name}.log`);
    const file = await open(log, "w");
    let session;
    try {
        session = spawn("docker", ["exec", "-i", container, "chip-tool", "interactive", "start", "--storage-directory",
            storage, "--commissioner-name", name], { stdio: ["pipe", file.fd, file.fd] });
        session.once("error", err => console.error(err.message));
    } finally { await file.close(); }
    return async (response, ...args) => {
        const offset = (await readFile(log, "utf8")).length;
        session.stdin.write(args.join(" ") + "\n");
        const [match] = await waitFor(response, 60000, log, offset);
        assert.equal(session.exitCode, null, `controller ${name} must remain online`);
        return match;
    };
}
async function fabricsFiveOnly() {
    await boot("fabrics5", 9);
    await matterPair();
    await subscribeMatter();
    await snapshot("one fabric, one subscription");
    const { stdout } = await docker(["exec", "-e", `ORCON_FAN_ENDPOINT=${FAN}`, container, "python3", "/orcon-net.py", "fabrics5"], 900000);
    console.log(stdout.trim());
    await snapshot("five fabrics, one subscription");
    const established = /Subscription established|SubscribeResponseMessage/i;
    const more = [["fancontrol", "percent-current"], ["onoff", "on-off"]];
    for (const [cluster, attribute] of more)
        await matterCommand(established, cluster, "subscribe", attribute, "0", "10", "0x7201", FAN,
            "--keepSubscriptions", "true", "--timeout", "30");
    for (const [name, node, i] of [["beta", "0x7202", 2], ["gamma", "0x7203", 3], ["4", "0x7204", 4], ["5", "0x7205", 5]]) {
        const send = await controllerSession(name, `/probe/chip-f${i}`);
        for (const [cluster, attribute] of [["fancontrol", "fan-mode"], ...more])
            await send(established, cluster, "subscribe", attribute, "0", "10", node, FAN, "--keepSubscriptions", "true",
                "--timeout", "30");
    }
    await snapshot("five fabrics, 15 subscriptions");
    await matterCommand(/WriteResponseMessage|Write response success/i, "fancontrol", "write", "fan-mode", "3", "0x7201", FAN);
    await delay(5000);   // the change is reported to every subscription on fan-mode and percent-current
    await snapshot("after a write reported to the subscriptions");
    const log = matterLog();
    const offset = (await readFile(log, "utf8")).length;
    matterSession.stdin.write(["fancontrol", "subscribe", "fan-mode-sequence", "0", "10", "0x7201", FAN,
        "--keepSubscriptions", "true", "--timeout", "30"].join(" ") + "\n");
    const [over] = await waitFor(/Subscription established|SubscribeResponseMessage|RESOURCE_EXHAUSTED|ResourceExhausted|Error/i,
        60000, log, offset);
    console.log(`16th subscription request: ${over}`);
    await snapshot("after the 16th subscription request");
    await memoryDump("fabrics5");
    await record("fabrics5");
}
async function soakOnly() {
    const duration = Number(process.env.ORCON_SOAK_MS ?? 120000);
    const extended = process.env.ORCON_SOAK_PROFILE === "extended";
    const visitorEvery = Number(process.env.ORCON_SOAK_VISITOR_EVERY ?? 60);
    assert.ok(Number.isInteger(duration) && duration >= 60000);
    await boot("soak", 9);
    await matterPair();
    await subscribeMatter();
    let main = await pair();
    const modes = await outlets(main);
    const keys = main.getLongTermData();
    const guest = await addController(main, keys);
    await main.subscribeCharacteristics(modes);
    await guest.client.subscribeCharacteristics(modes);
    await snapshot("soak start");
    const attribution = process.env.ORCON_ATTRIBUTION === "1";
    if (attribution) {
        console.log(`setup ${(await serialLines("a", /COMBINED lows [^\r\n]*(?=\r?\n)/))[0]}`);
        await serialLines("r", /COMBINED lows reset/);
    }
    const start = Date.now();
    let runs = 0, consecutive = 0;
    const failures = [], samples = [], events = [];
    while (Date.now() - start < duration) {
        if (extended && runs % 40 === 20) events.push({ cycle: runs, ...await timed("matter reconnect", reconnectMatter()) });
        if (extended && runs % 40 === 0 && runs) {
            events.push({ cycle: runs, ...await timed("hap subscription reconnect", (async () => {
                await main.close();
                clients.delete(main);
                main = hap(keys);
                await withDeadline("HAP resubscribe", main.subscribeCharacteristics(modes));
            })()) });
        }
        if (extended && runs % visitorEvery === visitorEvery / 2) {
            const event = { cycle: runs, ...await timed("third controller join and leave", (async () => {
                // A short-lived admin client, as a second iPhone of the owner would be. hap-controller 0.10.2
                // force-closes its persistent connection in removePairing() but keeps it as its default, so the
                // subscribed main client is never used for Pairings changes.
                const admin = hap(keys);
                try {
                    const visitor = await withDeadline("add pairing", addController(admin, keys));
                    assert.deepEqual(await outlets(visitor.client), modes);
                    await revokeController(admin, keys, visitor);
                } finally { await admin.close(); clients.delete(admin); }
            })()) };
            events.push(event);
            if (!event.ok) await diagnoseFailure(event);
        }
        const fresh = hap(keys);
        const cycleStart = Date.now();
        let legs;
        try {
            legs = await Promise.all([timed("web", webRequest(extended && runs % 3 === 0 ? "/api/diag" : "/api/soak")),
                timed("hap verify+read", withDeadline("Pair Verify and read", fresh.getCharacteristics(modes))),
                timed("hap write", withDeadline("HAP write", guest.client.setCharacteristics({ [modes[(runs + 1) % modes.length]]: true }))),
                timed("matter write", matterCommand(/WriteResponseMessage|Write response success/i, "fancontrol", "write", "fan-mode",
                    String([1, 2, 3, 5][runs % 4]), "0x7201", FAN))]);
        } finally { await fresh.close(); clients.delete(fresh); }
        const failed = legs.filter(leg => !leg.ok);
        if (failed.length) {
            const failure = { cycle: runs + 1, at: new Date(cycleStart).toISOString(), wall: cycleStart / 1000, legs };
            failures.push(failure);
            await diagnoseFailure(failure);
            assert.ok(++consecutive < 3, "three consecutive failing soak cycles");
        } else consecutive = 0;
        await delay(1100);
        const read = await timed("state read", withDeadline("state read", main.getCharacteristics(modes))
            .then(result => assert.equal(result.characteristics.filter(item => item.value).length, 1)));
        if (!read.ok) {
            const failure = { cycle: runs + 1, at: new Date().toISOString(), wall: Date.now() / 1000, legs: [read] };
            failures.push(failure);
            await diagnoseFailure(failure);
            assert.ok(++consecutive < 3, "three consecutive failing soak cycles");
        }
        if (++runs % 5 === 0) {
            const sample = await snapshot(`soak cycle ${runs}`);
            if (attribution && runs % 25 === 0) console.log(`soak ${(await serialLines("a", /COMBINED lows [^\r\n]*(?=\r?\n)/))[0]}`);
            const value = key => Number(sample.match(new RegExp(` ${key}=(\\d+)`))[1]);
            samples.push({ t: Date.now() - start, cycle: runs, internal: value("internal"), minimum: value("minimum"),
                largest: value("largest"), sockets: value("sockets"), tasks: value("tasks"), freeBlocks: value("free_blocks") });
        }
    }
    await snapshot("soak end");
    const summary = { cycles: runs, ms: Date.now() - start, profile: extended ? "extended" : "baseline",
        failedCycles: failures.length, failedEvents: events.filter(event => !event.ok).length, trend: trend(samples) };
    console.log(`Soak ${JSON.stringify(summary)}`);
    await writeFile(join(results, "soak-failures.json"), JSON.stringify(failures, null, 2));
    await writeFile(join(results, "soak-summary.json"), JSON.stringify({ summary, events, samples }, null, 2));
    await record("soak");
    assert.equal(failures.length + summary.failedEvents, 0, "soak cycles or reconnect events with a failure");
}
// A request, then a new connection from the same client source port after `wait` seconds.
async function timewaitOnly() {
    await boot("timewait", 9);
    const outcomes = [];
    for (const wait of [1, 6]) {
        const { stdout } = await docker(["exec", container, "python3", "/orcon-net.py", "twprobe", String(wait)], 60000);
        console.log(stdout.trim());
        outcomes.push(stdout.trim());
        const offset = (await readFile(logfile, "utf8")).length;
        await docker(["exec", container, "python3", "/orcon-net.py", "serial", "n"]);
        console.log((await waitFor(/COMBINED tcp [^\r\n]*(?=\r?\n)/, 30000, logfile, offset))[0]);
        await delay(10000);
    }
    await writeFile(join(results, "timewait.json"), JSON.stringify(outcomes, null, 2));
    await record("timewait");
}
// One TIME_WAIT setting (CONFIG_LWIP_TCP_MSL of this build) against the whole TCP picture: source port reuse,
// a replayed old segment, concurrent web clients, an OTA-sized TLS download and web, HAP and Matter traffic
// under delay, jitter, duplicates and reordering (RUNTIME-HARDENING-2.md, chapter 5).
async function mslOnly() {
    const msl = Number((await readFile(join(build, "sdkconfig"), "utf8")).match(/^CONFIG_LWIP_TCP_MSL=(\d+)/m)[1]);
    const out = { msl, timeWaitS: 2 * msl / 1000, reuse: [], burst: [], soak: {} };
    await boot("msl", 9);
    for (const wait of [1, 6, 12, 35]) {
        const { stdout } = await docker(["exec", container, "python3", "/orcon-net.py", "twprobe", String(wait)], 90000);
        out.reuse.push(stdout.trim());
        console.log(stdout.trim());
    }
    const { stdout: dup } = await docker(["exec", container, "python3", "/orcon-net.py", "dupprobe", String(2 * msl / 1000 + 1)], 240000);
    out.duplicate = dup.trim();
    console.log(out.duplicate);
    for (let round = 0; round < 5; round++) {
        const started = Date.now();
        const legs = await Promise.all(Array.from({ length: 24 }, () => timed("web", webRequest())));
        out.burst.push({ failed: legs.filter(leg => !leg.ok).length, slowestMs: Math.max(...legs.map(leg => leg.ms)), ms: Date.now() - started });
    }
    console.log(`burst ${JSON.stringify(out.burst)}`);
    const main = await pair();
    const modes = await outlets(main);
    const keys = main.getLongTermData();
    await matterPair();
    await subscribeMatter();
    out.netem = (await docker(["exec", container, "python3", "/orcon-net.py", "netem", "on"])).stdout.trim();
    out.tls = await snapshot("TLS download under netem", "t");
    const start = Date.now();
    let cycles = 0, failures = 0, slowest = 0;
    while (Date.now() - start < 120000) {
        const fresh = hap(keys);
        const t0 = Date.now();
        try {
            const legs = await Promise.all([timed("web", webRequest()),
                timed("hap", withDeadline("hap", fresh.getCharacteristics(modes))),
                timed("matter", matterCommand(/WriteResponseMessage|Write response success/i, "fancontrol", "write", "fan-mode",
                    String([1, 2, 3, 5][cycles % 4]), "0x7201", FAN))]);
            failures += legs.filter(leg => !leg.ok).length;
        } finally { await fresh.close(); clients.delete(fresh); }
        slowest = Math.max(slowest, Date.now() - t0);
        cycles++;
        await delay(800);
    }
    out.soak = { cycles, failedLegs: failures, slowestCycleMs: slowest };
    await docker(["exec", container, "python3", "/orcon-net.py", "netem", "off"]);
    out.end = await snapshot("msl end");
    console.log(`MSL ${JSON.stringify({ msl, soak: out.soak, tls: /ESP_OK status=200/.test(out.tls) })}`);
    await writeFile(join(results, `msl-${msl}.json`), JSON.stringify(out, null, 2));
    await record(`msl-${msl}`);
}
// The owner's browser on the management boot, after installing the device root: chain, name and validity
// checked by Node's TLS; Host, Origin, cookie and CSRF token as a browser sends them.
const adminHost = "orcon-combined-fixture.local";
function admin(path, { method = "GET", body, ca, servername = adminHost, host = adminHost, origin = `https://${adminHost}`,
    cookie, token, type = "application/json" } = {}) {
    return new Promise((resolve, reject) => {
        const headers = { Host: host };
        if (method !== "GET") {
            if (origin) headers.Origin = origin;
            if (type) headers["Content-Type"] = type;
        }
        if (cookie) headers.Cookie = cookie;
        if (token) headers["X-Orcon-Token"] = token;
        const req = httpsRequest({ host: "127.0.0.1", port: httpsPort, path, method, ca, servername, agent: false, headers,
            timeout: 90000 }, res => {
            let data = "";
            res.on("data", chunk => { data += chunk; });
            const certificate = res.socket.getPeerCertificate?.(true), protocol = res.socket.getProtocol?.();
            res.on("end", () => {
                let json;
                try { json = JSON.parse(data); } catch {}
                resolve({ status: res.statusCode, headers: res.headers, body: data, json, certificate, protocol });
            });
        });
        req.on("timeout", () => req.destroy(new Error("HTTPS timeout")));
        req.on("error", reject);
        req.end(body === undefined ? undefined : typeof body === "string" ? body : JSON.stringify(body));
    });
}
async function serialLines(command, pattern, timeout = 60000) {
    const offset = (await readFile(logfile, "utf8")).length;
    await docker(["exec", container, "python3", "/orcon-net.py", "serial", command]);
    return waitFor(pattern, timeout, logfile, offset);
}
// The owner asks for the management boot over the normal interface (fixture stand-in for the owner-only
// POST /api/native-probe/admin-boot): the RTC request is set and the device restarts. QEMU cannot follow a
// software reset (a stale timer interrupt panics every restart in esp_timer_init), so the boot after the
// request runs in a fresh emulator with the fixture's one-shot mask 8 (managementBoot below).
async function requestManagement() {
    matterSession?.stdin.end("quit\n");
    matterSession = undefined;
    for (const client of clients) client.close();
    clients.clear();
    const offset = (await readFile(logfile, "utf8")).length;
    const response = await fetch(`http://127.0.0.1:${webPort}/api/admin-boot`, { method: "POST", signal: AbortSignal.timeout(15000) })
        .catch(error => ({ status: `no reply (${error.message})` }));
    await waitFor(/COMBINED admin requested/, 15000, logfile, offset);
    await waitFor(/rst:0xc \(SW_CPU_RESET\)/, 30000, logfile, offset, true);
    return { request: response.status, restarted: "software reset" };
}
// A management boot in a fresh emulator from the current flash (fixture mask 8).
async function managementBoot(label) {
    const previous = directory, flash = join(directory, "flash.bin");
    await record(label + "-before");
    await boot(label, 8, flash);
    await cp(join(previous, "chip-controller"), join(directory, "chip-controller"), { recursive: true }).catch(() => {});
    const [started] = await waitFor(/COMBINED admin start=\S+ cost=-?\d+(?=\r?\n)/, 60000);
    assert.match(started, /start=ESP_OK/);
    return started;
}
// After the management boot ended: a normal start from the same flash (no request survives in storage).
async function normalAfter(label) {
    const previous = directory, flash = join(directory, "flash.bin");
    await record(label);
    await boot(label + "-normal", 9, flash);
    await cp(join(previous, "chip-controller"), join(directory, "chip-controller"), { recursive: true }).catch(() => {});
    await waitFor(/COMBINED management=0/);
}
async function adminLogin(root) {
    const reply = await admin("/api/admin/login", { method: "POST", ca: root, body: { pem: ownerKey.pem, passphrase: ownerPassphrase } });
    assert.equal(reply.status, 200, reply.body);
    return { cookie: reply.headers["set-cookie"][0].split(";")[0], token: reply.json.token, setCookie: reply.headers["set-cookie"][0] };
}
const post = (path, session, root, body, extra = {}) =>
    admin(path, { method: "POST", ca: root, cookie: session.cookie, token: session.token, body, ...extra });
// The owner's management boot (orcon_admin): HTTPS with the owner key file, HomeKit over Wi-Fi only,
// and a normal start again on every path.
async function adminOnly() {
    const out = { paths: {} };
    await boot("admin-normal", 9);
    const main = await pair();
    const modes = await outlets(main);
    const keys = main.getLongTermData();
    await matterPair();
    await subscribeMatter();
    out.normal = await snapshot("normal before management");
    // 1. The request over the normal interface, then the management boot: Matter off, HAP with its
    // pairings, the HTTPS listener.
    out.request = await requestManagement();
    console.log(`management request ${JSON.stringify(out.request)}`);
    out.started = await managementBoot("admin");
    out.idle = await snapshot("management idle");
    assert.deepEqual(await outlets(hap(keys)), modes, "HAP pairing kept in the management boot");
    // Stand-in for the root download over the WPA2 setup access point (the firmware's first exchange).
    const [, rootLine, outsideLine] = await serialLines("i", /(?:^|\n)(-----BEGIN CERTIFICATE-----[^\r\n]*)\r?\n(-----BEGIN CERTIFICATE-----[^\r\n]*)(?=\r?\n)/);
    const root = rootLine.trim().replaceAll("|", "\n"), outside = outsideLine.trim().replaceAll("|", "\n");
    await writeFile(join(results, "device-root.pem"), root);
    await writeFile(join(results, "device-outside.pem"), outside);
    const rootCert = new X509Certificate(root);
    out.root = { subject: rootCert.subject.trim(), fingerprint256: rootCert.fingerprint256, validFrom: rootCert.validFrom, validTo: rootCert.validTo };
    // 2. Trust: the device's own root verifies; anything else does not.
    const page = await admin("/", { ca: root });
    assert.equal(page.status, 200);
    assert.match(page.headers["content-type"], /text\/html/);
    assert.match(page.headers["content-security-policy"], /default-src 'self'/);
    assert.equal(page.headers["cache-control"], "no-store");
    assert.equal(page.headers["strict-transport-security"], undefined, "no HSTS: port 80 keeps working after this boot");
    out.tls = { protocol: page.protocol, subject: page.certificate.subject.CN, issuedByRoot: new X509Certificate(page.certificate.raw).checkIssued(rootCert) };
    assert.ok(out.tls.issuedByRoot);
    const stranger = await docker(["exec", container, "sh", "-c",
        "openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 1 -subj /CN=other -keyout /tmp/o.key -out /tmp/o.pem 2>/dev/null && cat /tmp/o.pem"]);
    await assert.rejects(admin("/", { ca: stranger.stdout }), /self-signed|unable to verify|UNABLE_TO_VERIFY/i);
    await assert.rejects(admin("/", { ca: root, servername: "orcon-ander.local" }), /altnames|Hostname/i);
    await assert.rejects(admin("/", {}), /self-signed|unable to verify|UNABLE_TO_VERIFY/i);
    await writeFile(join(directory, "root.pem"), root);
    await writeFile(join(directory, "outside.pem"), outside);
    out.outsideOpenssl = (await docker(["exec", container, "sh", "-c", "openssl verify -CAfile /probe/root.pem /probe/outside.pem 2>&1 || true"])).stdout.trim();
    assert.match(out.outsideOpenssl, /permitted subtree violation/);
    // 3. Owner login with the key file only; the refusals first.
    const anonymous = (await admin("/api/admin/state", { ca: root })).json;
    assert.equal(anonymous.login, false);
    assert.equal(anonymous.root_sha256, rootCert.fingerprint256, "the page shows the installed root's fingerprint");
    const login = (extra, body = { pem: ownerKey.pem, passphrase: ownerPassphrase }) =>
        admin("/api/admin/login", { method: "POST", ca: root, body, ...extra });
    const wrong = await login({}, { pem: ownerKey.pem, passphrase: "verkeerd-wachtwoord" });
    const locked = await login({});
    await delay(1100);
    const otherKey = generateKeyPairSync("ec", { namedCurve: "P-256",
        privateKeyEncoding: { type: "pkcs8", format: "pem", cipher: "aes-256-cbc", passphrase: "ander-sleutel" },
        publicKeyEncoding: { type: "spki", format: "der" } }).privateKey;
    const other = await login({}, { pem: otherKey, passphrase: "ander-sleutel" });
    const noOrigin = await login({ origin: "" });
    const evil = await login({ origin: "https://evil.example" });
    const rebound = await admin("/api/admin/state", { ca: root, host: "evil.example" });
    const form = await login({ type: "text/plain" });
    out.refusals = { wrong: [wrong.status, wrong.json], locked: [locked.status, locked.json], other: [other.status, other.json],
        noOrigin: noOrigin.status, evilOrigin: evil.status, rebindingHost: rebound.status, textPlain: form.status };
    console.log(`refusals ${JSON.stringify(out.refusals)}`);
    assert.equal(wrong.status, 401);
    assert.equal(locked.status, 429);
    assert.ok([401, 429].includes(other.status));
    assert.deepEqual([noOrigin.status, evil.status, rebound.status, form.status], [403, 403, 403, 403]);
    await delay(((other.json?.retry_s ?? 4) + 1) * 1000);
    const loginStarted = Date.now();
    const loginRun = adminLogin(root);
    await delay(150);
    out.duringLogin = await snapshot("management during owner key proof");
    const session = await loginRun;
    out.loginMs = Date.now() - loginStarted;
    assert.match(session.setCookie, /Secure; HttpOnly; SameSite=Strict/);
    const view = (await admin("/api/admin/state", { ca: root, cookie: session.cookie })).json;
    assert.equal(view.login, true);
    assert.deepEqual(view.hap.controllers.map(c => c.admin), [true]);
    assert.equal((await post("/api/admin/homekit/window", { cookie: session.cookie }, root, { open: true })).status, 401, "a mutation needs the CSRF token");
    assert.equal((await post("/api/admin/homekit/window", session, root, { open: true }, { origin: "https://evil.example" })).status, 403);
    assert.equal((await post("/api/admin/homekit/window", session, root, { open: true })).status, 409, "no Pair Setup while paired");
    // 4. Revoke over Wi-Fi, then pair anew with the code and QR shown over HTTPS.
    assert.equal((await post("/api/admin/homekit/remove", session, root, { id: view.hap.controllers[0].id })).status, 200);
    out.revokedReconnect = await attempt("revoked administrator reconnects", keys);
    assert.match(out.revokedReconnect.error, /M4: Error: 2/);
    const opened = await post("/api/admin/homekit/window", session, root, { open: true });
    assert.equal(opened.status, 200, opened.body);
    assert.equal(opened.json.code, pin);
    assert.match(opened.json.payload, /^X-HM:\/\/[0-9A-Z]{9}QEMU$/);
    assert.match(opened.json.qr, /^<svg [^"]*<\/svg>$/);
    assert.equal(opened.headers["cache-control"], "no-store");
    out.qrBytes = opened.json.qr.length;
    const newcomer = hap();
    const pairing = withDeadline("Pair Setup with the HTTPS code", newcomer.pairSetup(opened.json.code, loadHapClient().PairMethods.PairSetup));
    const concurrent = await Promise.all([admin("/api/admin/state", { ca: root, cookie: session.cookie }), snapshot("management during Pair Setup and HTTPS")]);
    await pairing;
    out.duringPairing = concurrent[1];
    const paired = (await admin("/api/admin/state", { ca: root, cookie: session.cookie })).json;
    assert.equal(paired.hap.paired, 1);
    assert.equal(paired.hap.window, "closed");
    assert.deepEqual(await outlets(newcomer), modes);
    const newKeys = newcomer.getLongTermData();
    assert.equal((await post("/api/admin/homekit/window", session, root, { open: true })).status, 409);
    assert.ok(!(await readFile(logfile, "utf8")).includes(pin), "the code stays out of the logs");
    assert.equal((await post("/api/admin/homekit/reset", session, root, { confirm: "ja" })).status, 400);
    assert.equal((await post("/api/admin/logout", session, root, {})).status, 200);
    assert.equal((await admin("/api/admin/state", { ca: root, cookie: session.cookie })).json.login, false);
    out.afterPairing = await snapshot("management after pairing");
    // 5. Back to normal use on every path: the owner's choice, inactivity, the hard limit, a lost link,
    // a restart and a power cut. Each ends in a normal start from the same flash.
    const again = await adminLogin(root);
    let offset = (await readFile(logfile, "utf8")).length;
    assert.equal((await post("/api/admin/exit", again, root, {})).status, 202);
    await waitFor(/COMBINED admin leave=cancelled/, 30000, logfile, offset);
    await normalAfter("admin-cancelled");
    out.paths.cancelled = "normal";
    assert.deepEqual(await outlets(hap(newKeys)), modes, "new HAP pairing after the management boot");
    await subscribeMatter();
    out.matterAfter = "subscribed";
    await managementBoot("admin-idle");
    offset = (await readFile(logfile, "utf8")).length;
    for (let minute = 0; minute < 5; minute++) await serialLines("j", /COMBINED admin clock=/);
    await waitFor(/COMBINED admin leave=idle/, 30000, logfile, offset);
    await normalAfter("admin-idle");
    out.paths.idle = "normal";
    await managementBoot("admin-expired");
    const keep = await adminLogin(root);
    offset = (await readFile(logfile, "utf8")).length;
    for (let minute = 1; minute <= 15; minute++) {
        if (minute % 4 === 0) assert.equal((await post("/api/admin/homekit/window", keep, root, { open: false })).status, 200);
        await serialLines("j", /COMBINED admin clock=/);
    }
    await waitFor(/COMBINED admin leave=expired/, 30000, logfile, offset);
    await normalAfter("admin-expired");
    out.paths.expired = "normal";
    await managementBoot("admin-link");
    offset = (await readFile(logfile, "utf8")).length;
    await serialLines("l", /COMBINED admin link=down/);
    await serialLines("j", /COMBINED admin clock=/);   // one minute without a connection
    await waitFor(/COMBINED admin leave=link-lost/, 30000, logfile, offset);
    await normalAfter("admin-link");
    out.paths.linkLost = "normal";
    await managementBoot("admin-power-cut");
    await normalAfter("admin-power-cut");
    out.paths.powerCut = "normal";
    assert.deepEqual(await outlets(hap(newKeys)), modes, "HAP pairing after the power cut");
    await subscribeMatter();
    await writeFile(join(results, "admin.json"), JSON.stringify(out, null, 2));
    await record("admin-after");
    console.log(`Admin ${JSON.stringify(out.paths)}`);
}
async function serialCommand(command, pattern) {
    const offset = (await readFile(logfile, "utf8")).length;
    await docker(["exec", container, "python3", "/orcon-net.py", "serial", command]);
    return (await waitFor(pattern, 15000, logfile, offset))[0];
}
// Deferred HAP session closes against reused connections (RUNTIME-HARDENING-2.md, chapter 2). Outcomes
// are collected for every iteration first, so a run on the unfixed SDK documents each failure.
async function revokeOnly() {
    const rounds = Number(process.env.ORCON_REVOKE_ROUNDS ?? 10);
    await boot("revoke", 2);
    const outcome = { window: [], held: [], natural: [], selfRemoval: [] };
    // Our own pairing-window close. P1 starts Pair Setup and leaves; P2 then gets its connection slot
    // and socket number. Closing the window must not close P2; a current Pair Setup (P3) must close.
    // One round: the window allows five Pair Setup attempts per boot, and the queue-failure case and pairing need two.
    for (let round = 0; round < 1; round++) {
        await windowCommand("o", "open");
        const p1 = rawHap();
        const started = await p1.request(...pairSetupM1);
        p1.close();
        await delay(600);
        const p2 = rawHap();
        const before = await p2.request(unauthenticated);
        await windowCommand("c", "closed");
        await delay(800);
        const after = await p2.request(unauthenticated);
        const refused = await pairSetupStatus();
        await windowCommand("o", "open");
        const p3 = rawHap();
        const current = await p3.request(...pairSetupM1);
        await windowCommand("c", "closed");
        await delay(800);
        const currentAfter = await p3.request(unauthenticated);
        p2.close(); p3.close();
        outcome.window.push({ round, started, before, after, refused, current, currentAfter });
    }
    // A close that cannot be queued (control socket full): from the loop task it waits for the HTTPD task's
    // next connection event. P3 is the current Pair Setup; P4's arrival must close it.
    {
        await windowCommand("o", "open");
        const p3 = rawHap();
        const current = await p3.request(...pairSetupM1);
        await serialCommand("f", /COMBINED fail-next=1/);
        await windowCommand("c", "closed");
        await delay(800);
        const openWhileQueued = !p3.closed;
        const p4 = rawHap();
        const p4status = await p4.request(unauthenticated);
        await delay(800);
        outcome.queueFailureLoop = { current, openWhileQueued, p4status, closedAfterNextEvent: p3.closed };
        p3.close(); p4.close();
        console.log(`queue failure (loop task) ${JSON.stringify(outcome.queueFailureLoop)}`);
    }
    const main = await pair();
    const modes = await outlets(main);
    const keys = main.getLongTermData();
    const witness = [];
    main.on("event-disconnect", () => witness.push({ at: Date.now(), client: "main" }));
    await main.subscribeCharacteristics(modes);
    const guest = await addController(main, keys);
    guest.client.on("event-disconnect", () => witness.push({ at: Date.now(), client: "guest" }));
    await guest.client.subscribeCharacteristics(modes);
    await snapshot("revoke start");
    async function removal(index, held) {
        const leavesFirst = !held || index % 2 === 0;
        // The adder leaves before the visitor connects, so the visitor holds the lowest free session slot
        // and socket number; a connection opened after the visitor leaves then reuses exactly those.
        const adder = hap(keys), admin = hap(keys);
        const result = { index, held, leavesFirst };
        try {
            const visitor = await withDeadline("add pairing", addController(adder, keys));
            await adder.close(); clients.delete(adder);
            await delay(600);
            let visitorClosed = 0, freshClosed = 0;
            visitor.client.on("event-disconnect", () => { visitorClosed = Date.now(); });
            await withDeadline("visitor subscribe", visitor.client.subscribeCharacteristics([modes[index % modes.length]]));
            await withDeadline("remover verify", admin.listPairings());
            if (held) await serialCommand("q", /COMBINED hold=on/);
            const removedAt = Date.now();
            await withDeadline("remove pairing", admin.removePairing(Buffer.from(visitor.identity)));
            // The removed controller's still-open connection: it must no longer be authorized.
            result.oldConnection = await timed("revoked read on old connection",
                withDeadline("revoked read", visitor.client.getCharacteristics(modes), 8000));
            if (leavesFirst) {
                visitor.client.close();
                clients.delete(visitor.client);
                if (held) await delay(600);
            }
            const fresh = hap(keys);
            fresh.on("event-disconnect", () => { freshClosed = Date.now(); });
            result.reconnect = await timed("new connection after removal",
                withDeadline("new subscription", fresh.subscribeCharacteristics([modes[0]])));
            if (held) result.released = await serialCommand("Q", /COMBINED hold released=\d+/);
            await delay(1500);
            result.freshClosedByDevice = freshClosed > 0;
            result.visitorClosedByDevice = visitorClosed > 0;
            result.freshRead = freshClosed ? { ok: false, error: "closed" } :
                await timed("read on new connection", withDeadline("fresh read", fresh.getCharacteristics(modes), 8000));
            result.revokedNewConnection = await attempt("revoked controller reconnects", visitor.data);
            result.guestRead = await timed("guest read", withDeadline("guest read", guest.client.getCharacteristics(modes), 8000));
            result.ms = Date.now() - removedAt;
            for (const client of [fresh, visitor.client]) { await client.close(); clients.delete(client); }
        } catch (error) {
            result.error = `${error.name}: ${error.message}`;
        } finally { await admin.close(); clients.delete(admin); }
        console.log(`removal ${JSON.stringify(result)}`);
        return result;
    }
    for (let index = 0; index < rounds; index++) outcome.held.push(await removal(index, true));
    for (let index = 0; index < rounds; index++) outcome.natural.push(await removal(index, false));
    // The same with a failed queue inside the HTTPD task (the removal itself): the revoked connection closes at once.
    {
        const adder = hap(keys), admin = hap(keys);
        const visitor = await withDeadline("add pairing", addController(adder, keys));
        await adder.close(); clients.delete(adder);
        let visitorClosed = 0;
        visitor.client.on("event-disconnect", () => { visitorClosed = Date.now(); });
        await withDeadline("visitor subscribe", visitor.client.subscribeCharacteristics([modes[0]]));
        await withDeadline("remover verify", admin.listPairings());
        await serialCommand("f", /COMBINED fail-next=1/);
        await withDeadline("remove pairing", admin.removePairing(Buffer.from(visitor.identity)));
        await delay(1000);
        const offset = (await readFile(logfile, "utf8")).length;
        await docker(["exec", container, "python3", "/orcon-net.py", "serial", "m"]);
        const failures = Number((await waitFor(/"hap_close_queue_failures":(\d+)/, 15000, logfile, offset))[1]);
        outcome.queueFailureHttpd = { visitorClosedByDevice: visitorClosed > 0, failuresCounted: failures,
            guestRead: await timed("guest read", withDeadline("guest read", guest.client.getCharacteristics(modes), 8000)) };
        for (const client of [admin, visitor.client]) { await client.close(); clients.delete(client); }
        console.log(`queue failure (HTTPD task) ${JSON.stringify(outcome.queueFailureHttpd)}`);
    }
    // An admin removes itself: its response must still arrive encrypted, then it has no access.
    for (let index = 0; index < 3; index++) {
        const admin = hap(keys);
        const entry = { index };
        try {
            const second = await withDeadline("add admin", addController(admin, keys, true));
            await admin.close(); clients.delete(admin);
            await withDeadline("second admin verify", outlets(second.client));
            entry.response = await timed("self removal", withDeadline("self removal", second.client.removePairing(Buffer.from(second.identity))));
            await second.client.close(); clients.delete(second.client);
            entry.afterwards = await attempt("removed admin reconnects", second.data);
        } catch (error) { entry.error = `${error.name}: ${error.message}`; }
        finally { await admin.close(); clients.delete(admin); }
        outcome.selfRemoval.push(entry);
        console.log(`self-removal ${JSON.stringify(entry)}`);
    }
    // A full connection table. The least recently used idle connection (I1) leaves by itself while
    // the table's eviction is still pending; the connection that then takes its place must survive.
    outcome.lru = [];
    for (let round = 0; round < 3; round++) {
        const idle = [], entry = { round };
        let newestClosed = 0;
        try {
            for (let n = 0; n < 6; n++) {
                const client = hap(keys);
                await withDeadline("idle verify", client.getCharacteristics(modes));
                idle.push(client);
                await withDeadline("main refresh", main.getCharacteristics(modes));
                await withDeadline("guest refresh", guest.client.getCharacteristics(modes));
            }
            await serialCommand("q", /COMBINED hold=on/);
            const newest = hap(keys);
            newest.on("event-disconnect", () => { newestClosed = Date.now(); });
            const subscribed = timed("newest connection", withDeadline("newest subscribe", newest.subscribeCharacteristics([modes[1]])));
            await delay(600);
            await idle[0].close();
            entry.newest = await subscribed;
            entry.released = await serialCommand("Q", /COMBINED hold released=\d+/);
            await delay(1500);
            entry.newestClosedByDevice = newestClosed > 0;
            entry.newestRead = newestClosed ? { ok: false, error: "closed" } :
                await timed("newest read", withDeadline("newest read", newest.getCharacteristics(modes), 8000));
            await newest.close(); clients.delete(newest);
        } catch (error) { entry.error = `${error.name}: ${error.message}`; }
        finally { for (const client of idle) { await client.close(); clients.delete(client); } }
        await delay(800);
        outcome.lru.push(entry);
        console.log(`lru ${JSON.stringify(entry)}`);
    }
    outcome.mainRead = await timed("main read", withDeadline("main read", main.getCharacteristics(modes)));
    // The HAP HTTPD task's heaviest request shapes in one go (M1 stack margin): the full inventory, reads with
    // every option, 64-character name writes and writes that fan out events to another subscriber.
    // The HAP HTTPD stack's lowest free bytes so far, from the metrics line that follows a snapshot.
    const httpdFree = async label => {
        const offset = (await readFile(logfile, "utf8")).length;
        await snapshot(label);
        return Number((await waitFor(/COMBINED hap [^\r\n]*"hap_http_stack":(\d+)/, 15000, logfile, offset))[1]);
    };
    const httpdBefore = await httpdFree("stack stress start");
    const kind = value => value.toUpperCase().replace(/^0+(?=[0-9A-F])/, "").split("-")[0];
    const { accessories } = await withDeadline("inventory", main.getAccessories());
    const names = accessories[0].services.filter(service => kind(service.type) === "47")
        .map(service => `1.${service.characteristics.find(value => kind(value.type) === "E3").iid}`);
    const stress = [];
    for (let round = 0; round < 3; round++) {
        stress.push(await timed("inventory", withDeadline("inventory", main.getAccessories())));
        stress.push(await timed("read with every option", withDeadline("read options",
            main.getCharacteristics([...modes, ...names], { meta: true, perms: true, type: true, ev: true }))));
        stress.push(await timed("64-character names", withDeadline("names",
            main.setCharacteristics(Object.fromEntries(names.map((id, i) => [id, `Stand ${i + 1} `.padEnd(64, "x")]))))));
        stress.push(await timed("concurrent On writes", Promise.all(modes.map(id =>
            withDeadline("On write", guest.client.setCharacteristics({ [id]: true }))))));
        await delay(1500);
    }
    await withDeadline("names restored", main.setCharacteristics(Object.fromEntries(names.map((id, i) =>
        [id, ["Stand 1", "Stand 2", "Stand 3", "Auto", "Afwezig"][i]]))));
    outcome.stackStress = { legs: stress.filter(leg => !leg.ok), httpdBefore, httpdAfter: await httpdFree("stack stress end") };
    console.log(`stack stress ${JSON.stringify(outcome.stackStress)}`);
    outcome.witness = witness;
    await snapshot("revoke end");
    await writeFile(join(results, "revoke.json"), JSON.stringify(outcome, null, 2));
    await record("revoke");
    const problems = [];
    for (const w of outcome.window) {
        if (w.started !== 200 || w.before !== 470 || w.refused !== 503 || w.current !== 200) problems.push(`window setup ${JSON.stringify(w)}`);
        if (w.after !== 470) problems.push(`window close hit another connection: ${JSON.stringify(w)}`);
        if (w.currentAfter !== "closed") problems.push(`window close left the current Pair Setup open: ${JSON.stringify(w)}`);
    }
    for (const r of [...outcome.held, ...outcome.natural]) {
        if (r.error) { problems.push(`removal ${r.index} error ${r.error}`); continue; }
        if (r.oldConnection.ok) problems.push(`removal ${r.index}${r.held ? " held" : ""}: revoked controller read on its old connection`);
        if (!r.reconnect.ok || r.freshClosedByDevice || !r.freshRead.ok) problems.push(`removal ${r.index}${r.held ? " held" : ""}: new connection closed (${JSON.stringify([r.reconnect, r.freshRead])})`);
        if (!r.leavesFirst && !r.visitorClosedByDevice) problems.push(`removal ${r.index}: revoked connection left open`);
        if (r.revokedNewConnection.ok || !/M4: Error: 2/.test(r.revokedNewConnection.error)) problems.push(`removal ${r.index}: revoked controller reconnected (${r.revokedNewConnection.error})`);
        if (!r.guestRead.ok) problems.push(`removal ${r.index}: concurrent guest session failed`);
    }
    const qf = outcome.queueFailureLoop, qh = outcome.queueFailureHttpd;
    if (qf.current !== 200 || !qf.closedAfterNextEvent) problems.push(`failed queue from the loop task left the connection open ${JSON.stringify(qf)}`);
    if (!qh.visitorClosedByDevice || qh.failuresCounted < 2 || !qh.guestRead.ok) problems.push(`failed queue in the HTTPD task ${JSON.stringify(qh)}`);
    for (const s of outcome.selfRemoval)
        if (s.error || !s.response.ok || s.afterwards.ok) problems.push(`self removal ${JSON.stringify(s)}`);
    for (const l of outcome.lru)
        if (l.error || !l.newest.ok || l.newestClosedByDevice || !l.newestRead.ok) problems.push(`full table: newest connection closed ${JSON.stringify(l)}`);
    if (!outcome.mainRead.ok || witness.length) problems.push(`concurrent sessions disturbed ${JSON.stringify([outcome.mainRead, witness])}`);
    if (outcome.stackStress.legs.length) problems.push(`stack stress requests failed ${JSON.stringify(outcome.stackStress.legs)}`);
    console.log(`Revoke problems=${problems.length}${problems.length ? "\n" + problems.join("\n") : ""}`);
    assert.equal(problems.length, 0);
}
// What a resolver on the LAN gets from the device's mDNS, over IPv4 and IPv6 (RUNTIME-HARDENING-2.md, chapter 3).
async function mdnsRecords(name, type) {
    const records = [];
    for (const family of ["4", "6"]) {
        const { stdout } = await docker(["exec", container, "python3", "/orcon-net.py", "mdnsprobe", name, type, family], 30000);
        // Only answered records: a query without any answer prints one line without a section.
        records.push(...stdout.trim().split("\n").filter(Boolean).map(line => JSON.parse(line)).filter(r => r.section));
    }
    return records;
}
async function discovery(label) {
    const host = "orcon-combined-fixture.local";
    const view = { label };
    view.hostA = (await mdnsRecords(host, "A")).filter(r => r.type === "A" && r.name === host);
    view.hostAAAA = (await mdnsRecords(host, "AAAA")).filter(r => r.type === "AAAA" && r.name === host);
    // As a Bonjour resolver: browse (PTR), then resolve each instance (SRV, TXT) and its target (A, AAAA).
    for (const [key, service] of [["hap", "_hap._tcp.local"], ["matterc", "_matterc._udp.local"], ["matter", "_matter._tcp.local"]]) {
        const records = await mdnsRecords(service, "PTR");
        const instances = [...new Set(records.filter(r => r.type === "PTR").map(r => r.value))];
        for (const instance of instances)
            for (const type of ["SRV", "TXT"]) records.push(...await mdnsRecords(instance, type));
        const targets = [...new Set(records.filter(r => r.type === "SRV").map(r => r.value.target))];
        for (const target of targets)
            for (const type of ["A", "AAAA"]) records.push(...await mdnsRecords(target, type));
        view[key] = {
            families: [...new Set(records.filter(r => r.type === "PTR").map(r => r.family))].sort(),
            instances,
            srv: records.filter(r => r.type === "SRV").map(r => r.value),
            txt: records.filter(r => r.type === "TXT").map(r => r.value),
            addresses: [...new Set(records.filter(r => r.type === "A" || r.type === "AAAA").map(r => `${r.name} ${r.value}`))],
        };
    }
    console.log(`discovery ${JSON.stringify(view)}`);
    return view;
}
// The firmware's Matter-only profile (boot mode M: no HomeKit, Orcon's name and Matter's DNS-SD on one responder;
// Codex R2-09): discovery before and after commissioning, and after an address change as a new WiFi lease gives one,
// with the owner's route and a new CASE session to the new address; then back. Also mmdiag's reply against a slow
// and a vanished reader, with the loop's longest pass meanwhile (R2-04).
// The connected start on a retained state (Codex R4, section 4): Matter without HomeKit (mode M) on make_state.py's
// state-owned.bin (the fixture's commissioned fabric plus Orcon's NVS, owner and sentinel). The existing controller
// comes back (a fresh CASE through operational discovery) and writes. Afterwards Orcon's NVS, the sentinel and the HAP
// region must be byte for byte as before; the Matter KVS may change (its counters and sessions), and the final flash is
// kept so those changes can be listed key by key.
async function retainedOnly() {
    const state = process.env.ORCON_RETAINED_STATE, store = process.env.ORCON_RETAINED_CONTROLLER;
    assert.ok(state && store, "Set ORCON_RETAINED_STATE (state-owned.bin) and ORCON_RETAINED_CONTROLLER (trial's paired-controller)");
    const before = await readFile(state);
    await boot("retained", "M", state);
    assert.match(await readFile(logfile, "utf8"), /COMBINED matter=ready/, "Matter must start on the retained state");
    await cp(store, join(directory, "chip-controller"), { recursive: true });
    await subscribeMatter();
    await matterCommand(/WriteResponseMessage|Write response success/i, "fancontrol", "write", "fan-mode", "2", "0x7201", FAN);
    await delay(20000);
    await memoryDump("retained");
    await snapshot("retained end");
    const flash = join(directory, "flash.bin");
    await record("retained");
    const after = await readFile(flash);
    await copyFile(flash, join(results, "retained-flash-after.bin"));
    const changed = [["nvs", 0x9000, 0xe000], ["hap", 0x67c000, 0x688000], ["sentinel", 0x7ee000, 0x7f0000]]
        .filter(([, start, end]) => !before.subarray(start, end).equals(after.subarray(start, end))).map(([name]) => name);
    const kvs = !before.subarray(0x670000, 0x67c000).equals(after.subarray(0x670000, 0x67c000));
    console.log(`retained: protected regions changed ${JSON.stringify(changed)}; Matter KVS changed ${kvs} (permitted)`);
    assert.deepEqual(changed, [], "Orcon's NVS, the sentinel and the HAP region must stay as they were");
}
async function mdnsMatter() {
    await boot("mdns-matter", "M");
    const values = (records, type) => [...new Set(records.filter(r => r.type === type).map(r => r.value))].sort();
    const host = "orcon-combined-fixture.local";
    const hostA = async () => values(await mdnsRecords(host, "A"), "A");
    // The controller (chip-tool, same container) answers for its own operational record too: only the device's
    // instance (node 0x7201) and the target of its SRV (Matter's port 5540) count.
    const deviceInstances = view => view.matter.instances.filter(i => /-0000000000007201\._matter\._tcp\.local$/.test(i));
    const targetsA = view => {
        const targets = new Set(view.matter.srv.filter(s => s.port === 5540).map(s => s.target));
        return [...new Set(view.matter.addresses.map(a => a.split(" "))
            .filter(([name, value]) => targets.has(name) && /^\d+\.\d+\.\d+\.\d+$/.test(value)).map(([, value]) => value))].sort();
    };
    const outcome = { problems: [] };
    const expect = (ok, why) => { if (!ok) outcome.problems.push(why); };
    expect(/COMBINED matter=ready/.test(await readFile(logfile, "utf8")), "the fixture did not state Matter ready");
    outcome.before = await discovery("Matter only, before commissioning");
    expect(outcome.before.hap.instances.length === 0, "HomeKit advertised in a Matter-only boot");
    expect(outcome.before.matterc.instances.length >= 1, "no commissionable record before commissioning");
    expect(JSON.stringify(values(outcome.before.hostA, "A")) === '["192.0.2.2"]', `host A before: ${JSON.stringify(outcome.before.hostA)}`);
    await matterPair();
    await subscribeMatter();
    await matterCommand(/WriteResponseMessage|Write response success/i, "fancontrol", "write", "fan-mode", "2", "0x7201", FAN);
    outcome.after = await discovery("Matter only, commissioned");
    expect(deviceInstances(outcome.after).length === 1, `the device's operational instances: ${JSON.stringify(outcome.after.matter.instances)}`);
    expect(JSON.stringify(targetsA(outcome.after)) === '["192.0.2.2"]', `operational target A: ${JSON.stringify(outcome.after.matter.addresses)}`);
    await memoryDump("mdns-matter");
    // A slow and a vanished reader of mmdiag's largest page while others are served; the loop's longest pass meanwhile.
    const offset = (await readFile(logfile, "utf8")).length;
    const { stdout: slow } = await docker(["exec", container, "python3", "/orcon-net.py", "slowmem"], 120000);
    outcome.slowReader = JSON.parse(slow.trim().split("\n").pop());
    await delay(3000);   // the next 2.5 s sample line carries the window's longest loop pass
    outcome.loopMaxMs = Math.max(0, ...[...(await readFile(logfile, "utf8")).slice(offset).matchAll(/loopmax=(\d+)/g)].map(m => Number(m[1])));
    expect(outcome.slowReader.slow?.complete === true, `slow reader: ${JSON.stringify(outcome.slowReader.slow)}`);
    expect(outcome.slowReader.during_slow.every(r => r.complete && r.seconds < 2), `others during the slow read: ${JSON.stringify(outcome.slowReader.during_slow)}`);
    expect(outcome.slowReader.after_reset?.complete === true, `after a reset reader: ${JSON.stringify(outcome.slowReader.after_reset)}`);
    expect(outcome.loopMaxMs < 2000, `the loop was held ${outcome.loopMaxMs} ms`);
    const after = await fetch(`http://127.0.0.1:${webPort}/api/memory`, { headers: { Connection: "close" }, signal: AbortSignal.timeout(15000) });
    outcome.replyAfterSlow = (await after.json()).reply;   // mmdiag's own timing of the replies so far
    console.log(`slow reader ${JSON.stringify(outcome.slowReader)} loopmax ${outcome.loopMaxMs} ms reply ${JSON.stringify(outcome.replyAfterSlow)}`);
    // A controlled dip (fixture command D): the new low must land in its own phase, and only there.
    const [dipLine, dipSize, during] = await serialLines("D", /COMBINED dip=(\d+) during=(\d+) min8=\d+/);
    const phases = await (await fetch(`http://127.0.0.1:${webPort}/api/memory?part=phases&from=0`,
        { headers: { Connection: "close" }, signal: AbortSignal.timeout(15000) })).json();
    const rows = [...phases.phases];
    for (let from = rows.length; from < phases.total; from = rows.length)
        rows.push(...(await (await fetch(`http://127.0.0.1:${webPort}/api/memory?part=phases&from=${from}`,
            { headers: { Connection: "close" }, signal: AbortSignal.timeout(15000) })).json()).phases);
    const dip = rows.find(r => r.p === "dip"), afterDip = rows.find(r => r.p === "after-dip");
    outcome.dip = { line: dipLine, dip, afterDip };
    console.log(`controlled dip ${JSON.stringify(outcome.dip)}`);
    expect(Number(dipSize) > 0 && dip && afterDip, `dip phases: ${dipLine} ${JSON.stringify(rows.map(r => r.p))}`);
    expect(dip && dip.min8_end < dip.min8_start - 4096 && dip.min8_end <= Number(during) &&
        dip.observed_low <= Number(during) + 2048, `the dip's low is not in its phase: ${JSON.stringify(dip)} during ${during}`);
    expect(afterDip && afterDip.min8_end === afterDip.min8_start, `a low after the dip: ${JSON.stringify(afterDip)}`);
    // The address change (fixture command P) and back.
    for (const [label, address] of [["moved", "192.0.2.3"], ["back", "192.0.2.2"]]) {
        const [line] = await serialLines("P", /COMBINED ip=192\.0\.2\.\d+ alias=\d+ alias_failures=\d+/);
        expect(line.includes(`ip=${address} alias=1 alias_failures=0`), `address change: ${line}`);
        await delay(3000);
        const view = outcome[label] = await discovery(`Matter only, address ${address}`);
        expect(JSON.stringify(values(view.hostA, "A")) === JSON.stringify([address]), `host A ${label}: ${JSON.stringify(view.hostA)}`);
        expect(JSON.stringify(targetsA(view)) === JSON.stringify([address]), `operational target A ${label}: ${JSON.stringify(view.matter.addresses)}`);
        const { stdout: web } = await docker(["exec", container, "python3", "/orcon-net.py", "webprobe", address], 30000);
        expect(/status='HTTP\/1\.1 200/.test(web), `owner route at ${address}: ${web.trim()}`);
        await reconnectMatter();   // a new CASE session, found through operational discovery at the new address
        await matterCommand(/WriteResponseMessage|Write response success/i, "fancontrol", "write", "fan-mode", "1", "0x7201", FAN);
    }
    await snapshot("mdns-matter end");
    // After the last snapshot (these lower the lifetime minimum on purpose): the bounded writer under backpressure
    // (R3-03), every page under scarce heap, and one injected allocation failure that must be counted (R3-09).
    let mark = (await readFile(logfile, "utf8")).length;
    const { stdout: bp } = await docker(["exec", container, "python3", "/orcon-net.py", "backpressure"], 180000);
    outcome.backpressure = JSON.parse(bp.trim().split("\n").pop());
    await delay(3000);
    let tail = (await readFile(logfile, "utf8")).slice(mark);
    const bpl = outcome.backpressureLines = [...tail.matchAll(/COMBINED backpressure bytes=(\d+) ok=(\d) ms=(\d+)/g)]
        .map(m => ({ bytes: Number(m[1]), ok: Number(m[2]), ms: Number(m[3]) }));
    outcome.backpressureLoopMax = Math.max(0, ...[...tail.matchAll(/loopmax=(\d+)/g)].map(m => Number(m[1])));
    console.log(`backpressure ${JSON.stringify(outcome.backpressure)} server ${JSON.stringify(bpl)} loopmax ${outcome.backpressureLoopMax}`);
    const b = outcome.backpressure;
    expect(bpl.length === 3, `backpressure replies seen: ${JSON.stringify(bpl)}`);
    expect(bpl[0]?.ok === 0 && bpl[0].ms >= 1900 && bpl[0].ms <= 2300 && b.stall.bytes < b.stall.content_length,
        `a reader that neither reads nor closes is cut off at the deadline: ${JSON.stringify(bpl[0])} ${JSON.stringify(b.stall)}`);
    expect(bpl[1]?.ok === 1 && b.normal.bytes === b.normal.content_length, `a normal reader gets all of a large body: ${JSON.stringify(b.normal)}`);
    expect(bpl[2]?.ok === 0 && bpl[2].ms < 2300, `a reset ends the send: ${JSON.stringify(bpl[2])}`);
    expect(b.after.bytes === b.after.content_length, `the next request is served: ${JSON.stringify(b.after)}`);
    expect(outcome.backpressureLoopMax < 2400, `the loop was held ${outcome.backpressureLoopMax} ms (deadline 2000 ms)`);
    // 8 KB above mmdiag's 24 KB export floor every page must still be complete and pass the strict check (R4-07).
    const [held] = await serialLines("H", /COMBINED hold-heap=\d+ free8=\d+/);
    const heldFree = Number(held.match(/free8=(\d+)/)[1]);
    expect(/hold-heap=[1-9]/.test(held) && heldFree >= 30 * 1024 && heldFree <= 33 * 1024, `scarce heap not about 32 KB: ${held}`);
    let scarce;
    try { scarce = await memoryDump("mdns-matter-scarce"); }
    catch (error) { expect(false, `export at about 32 KB free: ${error.message}`); scarce = { summary: [{}] }; }
    outcome.scarce = { held, summary: { free8: scarce.summary[0].free8, alloc_failures: scarce.summary[0].alloc_failures,
        reply: scarce.summary[0].reply, stacks: scarce.summary[0].stacks } };
    await serialLines("H", /COMBINED hold-heap=0 /);
    // Below the floor the export is deferred, and says so (a 503, never a missing or partial page).
    const [deep] = await serialLines("G", /COMBINED hold-heap=\d+ free8=\d+/);
    const low = await fetch(`http://127.0.0.1:${webPort}/api/memory`, { headers: { Connection: "close" }, signal: AbortSignal.timeout(15000) });
    const lowText = await low.text();
    outcome.deferred = { held: deep, status: low.status, body: lowText };
    expect(low.status === 503 && lowText.includes("deferred-low-heap"), `below the floor the export is deferred: ${deep} ${low.status} ${lowText}`);
    await serialLines("G", /COMBINED hold-heap=0 /);
    const fresh = await (await fetch(`http://127.0.0.1:${webPort}/api/memory`, { headers: { Connection: "close" }, signal: AbortSignal.timeout(15000) })).json();
    const before = fresh.alloc_failures;   // after H and G, right before the injected failure
    outcome.failuresUnderPressure = before;
    const [allocLine, result, failures, last, hook] = await serialLines("A", /COMBINED alloc-test result=(\d) failures=(\d+) last=(\d+) hook=(\d)/);
    const sum = await (await fetch(`http://127.0.0.1:${webPort}/api/memory`, { headers: { Connection: "close" }, signal: AbortSignal.timeout(15000) })).json();
    outcome.allocTest = { line: allocLine, summary: { alloc_failures: sum.alloc_failures, alloc_last_failed: sum.alloc_last_failed, alloc_hook: sum.alloc_hook } };
    console.log(`scarce ${JSON.stringify(outcome.scarce)} deferred ${JSON.stringify(outcome.deferred)} alloc test ${JSON.stringify(outcome.allocTest)}`);
    expect(result === "0" && hook === "1" && Number(failures) === before + 1 && last === "8388608" &&
        sum.alloc_failures === before + 1 && sum.alloc_last_failed === 8388608 && sum.alloc_hook === 1,
        `the injected allocation failure is counted by the hook and mmdiag: ${allocLine} / ${JSON.stringify(outcome.allocTest.summary)}`);
    await writeFile(join(results, "mdns-matter.json"), JSON.stringify(outcome, null, 2));
    await record("mdns-matter");
    console.log(`mdns-matter problems=${outcome.problems.length}${outcome.problems.length ? "\n" + outcome.problems.join("\n") : ""}`);
    assert.equal(outcome.problems.length, 0);
}
async function mdnsOnly() {
    await boot("mdns", 9);
    // Unpaired: HAP is visible only in the pairing window (Bonjour must find it for the iPhone's pairing).
    await windowCommand("o", "open");
    await delay(1500);
    const outcome = { before: await discovery("before Matter commissioning, pairing window open") };
    await windowCommand("c", "closed");
    await delay(2500);
    outcome.hiddenAfterWindow = (await mdnsRecords("_hap._tcp.local", "PTR")).filter(r => r.type === "PTR").length;
    const controller = await pair();
    const modes = await outlets(controller);
    await matterPair();
    await subscribeMatter();
    await matterCommand(/WriteResponseMessage|Write response success/i, "fancontrol", "write", "fan-mode", "2", "0x7201", FAN);
    outcome.after = await discovery("after commissioning, operational discovery and HAP pairing");
    // CHIP's hourly operational-hours NVS write, now, inside the timer task (its stack margin).
    outcome.timerTask = (await serialLines("T", /COMBINED timer-task before=\d+ after=\d+/))[0];
    console.log(outcome.timerTask);
    outcome.web = await timed("web by IP", webRequest());
    outcome.hapRead = await timed("HAP read", withDeadline("HAP read", controller.getCharacteristics(modes)));
    await snapshot("mdns end");
    await writeFile(join(results, "mdns.json"), JSON.stringify(outcome, null, 2));
    await record("mdns");
    for (const view of [outcome.before, outcome.after]) {
        assert.ok(view.hostA.length >= 2 && view.hostAAAA.length >= 2, `Orcon hostname over IPv4 and IPv6: ${view.label}`);
        assert.deepEqual(view.hap.families, ["4", "6"], `HAP Bonjour over IPv4 and IPv6: ${view.label}`);
        assert.ok(view.hap.srv.some(srv => srv.port === 51826), `HAP SRV: ${view.label}`);
        assert.ok(view.hap.addresses.some(a => a.endsWith(" 192.0.2.2")) && view.hap.addresses.some(a => / fe80::/.test(a)),
            `HAP target resolves over IPv4 and IPv6: ${view.label}`);
    }
    assert.equal(outcome.hiddenAfterWindow, 0, "no HAP advertisement for an unpaired accessory outside the window");
    assert.ok(outcome.before.hap.txt.some(txt => txt.includes("sf=1")), "HAP advertises pairable in the window");
    assert.deepEqual(outcome.before.matterc.families, ["4", "6"], "Matter commissionable discovery");
    assert.deepEqual(outcome.after.matter.families, ["4", "6"], "Matter operational discovery");
    assert.ok(outcome.after.matter.srv.some(srv => srv.port === 5540), "the device's own operational record");
    assert.ok(outcome.after.hap.txt.some(txt => txt.includes("sf=0")), "HAP advertises paired");
    assert.ok(outcome.web.ok && outcome.hapRead.ok);
    console.log("mDNS: Orcon hostname, HAP Bonjour and Matter discovery over IPv4 and IPv6 passed");
}
async function runAll() {
    for (const [label, mask] of [["off", 0], ["matter", 1], ["hap", 2]]) {
        await boot(label, mask);
        await snapshot(label);
        await record(label);
    }
    await boot("hap-first", 3);
    const first = await pair();
    const ids = await outlets(first);
    await first.subscribeCharacteristics([ids[3]]);
    await snapshot("HAP subscribed before Matter commissioning");
    await matterPair();
    await snapshot("after Matter commissioning with HAP subscribed");
    await record("hap-first");

    await boot("matter-first", 3);
    await matterPair();
    await subscribeMatter();
    await snapshot("Matter subscribed before HAP Pair Setup");
    const main = await pair();
    const modes = await outlets(main);
    const keys = main.getLongTermData();
    await main.subscribeCharacteristics([modes[3]]);
    const anonymous = await fetch(`http://127.0.0.1:${port}/accessories`, { signal: AbortSignal.timeout(8000) });
    assert.ok(anonymous.status >= 400);
    const secondary = await addController(main, keys);
    const secondarySession = secondary.client;
    await outlets(secondarySession);
    await snapshot("both subscriptions with two distinct HAP controllers");
    const notification = once(main, "event", { signal: AbortSignal.timeout(25000) });
    await matterCommand(/WriteResponseMessage|Write response success/i, "fancontrol", "write", "fan-mode", "2", "0x7201", FAN);
    const [event] = await notification;
    assert.ok(event.characteristics.some(item => `${item.aid}.${item.iid}` === modes[3] && !item.value));
    await Promise.all([
        matterCommand(/WriteResponseMessage|Write response success/i, "fancontrol", "write", "fan-mode", "3", "0x7201", FAN),
        secondarySession.setCharacteristics({ [modes[0]]: true }),
    ]);
    await delay(2000);
    const values = (await main.getCharacteristics(modes)).characteristics;
    assert.equal(values.filter(item => item.value).length, 1);
    await snapshot("concurrent HAP and Matter writes");
    assert.match(await snapshot("certificate-verified OTA-size TLS read", "t"), /ESP_OK status=200 bytes=2097152/);
    await withDeadline("HAP read after TLS", main.getCharacteristics(modes));
    await matterCommand(/FanMode: [0-9]/i, "fancontrol", "read", "fan-mode", "0x7201", FAN);
    await snapshot("before repeated HAP reconnects");
    for (let n = 0; n < 12; n++) {
        const temporary = hap(keys);
        try { await withDeadline(`reconnect ${n + 1}`, temporary.getCharacteristics(modes)); }
        finally { await temporary.close(); clients.delete(temporary); }
        await delay(150);
    }
    await delay(800);
    await snapshot("after 12 HAP reconnects");
    await revokeController(main, keys, secondary);
    await snapshot("unpaired controller rejected; administrator retained");
    const pairedFlash = join(directory, "flash.bin");
    await record("matter-first");
    await validateStorage(pairedFlash, keys, modes);
}
try {
    if (scenario === "storage") await storageOnly();
    else if (scenario === "maintenance") await maintenanceOnly();
    else if (scenario === "trial") await trialOnly();
    else if (scenario === "soak") await soakOnly();
    else if (scenario === "pair-smoke") await pairSmokeOnly();
    else if (scenario === "fabrics5") await fabricsFiveOnly();
    else if (scenario === "timewait") await timewaitOnly();
    else if (scenario === "admin") await adminOnly();
    else if (scenario === "revoke") await revokeOnly();
    else if (scenario === "mdns") await mdnsOnly();
    else if (scenario === "mdns-matter") await mdnsMatter();
    else if (scenario === "retained") await retainedOnly();
    else if (scenario === "msl") await mslOnly();
    else await runAll();
} finally {
    if (container && logfile) await copyFile(logfile, join(results, "last-run.log")).catch(() => {});
    for (const extra of ["bridge", "tap-tcp"])
        if (directory) await copyFile(join(directory, `${extra}.log`), join(results, `last-run-${extra}.log`)).catch(() => {});
    await quit();
    await rm(work, { recursive: true, force: true });
}
