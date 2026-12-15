// Run against one disposable QEMU flash. Extra dependencies are external to Orcon.
import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { createHash } from "node:crypto";
import { once } from "node:events";
import { copyFile, mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import { createRequire } from "node:module";
import { tmpdir } from "node:os";
import { dirname, join } from "node:path";
import { setTimeout as delay } from "node:timers/promises";
import { fileURLToPath } from "node:url";

const prefix = process.env.ORCON_HAP_CLIENT;
if (!prefix) throw new Error("Set ORCON_HAP_CLIENT to a directory with hap-controller 0.10.2");
const load = createRequire(join(prefix, "package.json"));
const hapPath = dirname(load.resolve("hap-controller"));
const HttpClient = load(join(hapPath, "transport/ip/http-client.js")).default;
const { PairMethods } = load(join(hapPath, "protocol/pairing-protocol.js"));
const root = fileURLToPath(new URL("../../../../", import.meta.url));
const out = join(root, "idf/build/native-qemu");
const hash = createHash("sha256").update(await readFile(join(root, "test/qemu/Dockerfile"))).digest("hex").slice(0, 12);
const temp = await mkdtemp(join(tmpdir(), "orcon-native-qemu-"));
const container = `orcon-hap-probe-${process.pid}`;
const port = Number(process.env.ORCON_QEMU_HAP_PORT ?? 51860);
const profilePin = (await readFile(join(out, "test-pin"), "utf8")).trim();
await copyFile(join(out, "flash.bin"), join(temp, "flash.bin"));

let child, client;
let log = "";
async function waitFor(regex, timeout = 30000) {
    const deadline = Date.now() + timeout;
    do {
        const match = log.match(regex);
        if (match) return match;
        if (child?.exitCode != null) break;
        await delay(100);
    } while (Date.now() < deadline);
    throw new Error(`Missing QEMU signal ${regex}\n${log.slice(-2600)}`);
}
function docker(args) {
    return new Promise(resolve => spawn("docker", args, { stdio: "ignore" }).once("close", resolve));
}
async function boot() {
    log = "";
    child = spawn("docker", ["run", "--rm", "-i", "--name", container,
        "-p", `127.0.0.1:${port}:51826`, "-v", `${temp}:/probe`, `orcon-qemu-memtest:${hash}`,
        "qemu-system-xtensa", "-nographic", "-machine", "esp32",
        "-nic", "user,model=open_eth,hostfwd=tcp::51826-:51826",
        "-drive", "file=/probe/flash.bin,if=mtd,format=raw"], { stdio: ["pipe", "pipe", "pipe"] });
    for (const stream of [child.stdout, child.stderr]) {
        stream.setEncoding("utf8").on("data", chunk => { log += chunk; });
    }
    await waitFor(/\[hap-qemu\] hap-ready/, 60000);
}
async function shutDown() {
    client?.close();
    client = undefined;
    if (!child) return;
    if (child.exitCode === null) {
        const exited = once(child, "close");
        await docker(["stop", "-t", "2", container]);
        await exited;
    }
    child = undefined;
}
function connect(keys) {
    return new HttpClient("orcon-qemu", "127.0.0.1", port, keys,
        { usePersistentConnections: true, subscriptionsUseSameConnection: true });
}
async function within(stage, operation, timeout = 15000) {
    const controller = new AbortController();
    try {
        return await Promise.race([operation,
            delay(timeout, undefined, { signal: controller.signal }).then(() => {
                throw new Error(`HAP test timed out at ${stage}`);
            })]);
    } finally {
        controller.abort();
    }
}
const names = ["Stand 1", "Stand 2", "Stand 3", "Auto", "Afwezig"];
const type = value => value.toUpperCase().replace(/^0+(?=[0-9A-F])/, "").split("-")[0];
const outlets = async () => (await client.getAccessories()).accessories[0].services.filter(service => type(service.type) === "47");
const char = (service, short) => service.characteristics.find(characteristic => type(characteristic.type) === short);
const id = (service, short) => `1.${char(service, short).iid}`;

try {
    await boot();
    client = connect();
    const started = performance.now();
    await within("Pair Setup", client.pairSetup(profilePin, PairMethods.PairSetup), 30000);
    const pairMs = Math.round(performance.now() - started);
    const keys = client.getLongTermData();
    const original = await within("accessory inventory", outlets());
    assert.deepEqual(original.map(service => char(service, "E3").value), names);
    const on = original.map(service => id(service, "25"));
    // The HAP SDK suppresses notification of the written characteristic to its writer.
    await within("subscription", client.subscribeCharacteristics([on[3]]));
    const notify = once(client, "event", { signal: AbortSignal.timeout(8000) });
    await within("selection", client.setCharacteristics({ [on[1]]: true }));
    const [event] = await notify;
    assert.ok(event.characteristics.some(item => `${item.aid}.${item.iid}` === on[3] && !item.value));
    await within("selection", client.setCharacteristics({ [on[1]]: true }));
    await delay(650);
    await within("broad selection", client.setCharacteristics(Object.fromEntries(on.map(identifier => [identifier, true]))));
    await delay(650);
    assert.deepEqual((await within("readback", client.getCharacteristics(on))).characteristics.map(item => Boolean(item.value)),
        [false, true, false, false, false]);
    await within("rename", client.setCharacteristics({ [id(original[0], "E3")]: "QEMU eigen naam" }));
    child.stdin.write("m");
    await waitFor(/hap_pair_started":1.*commits=1/);
    client.close();
    client = undefined;
    child.stdin.write("s");
    await waitFor(/\[hap-qemu\] hap-stopped/);
    await writeFile(join(out, "paired.log"), log);
    await shutDown();

    await boot();
    client = connect(keys);
    const restored = await within("Pair Verify after restart", outlets());
    assert.deepEqual(restored.map(service => service.iid), original.map(service => service.iid));
    assert.deepEqual(restored.map(service => char(service, "E3").value), ["QEMU eigen naam", ...names.slice(1)]);
    await writeFile(join(out, "restart.log"), log);
    console.log(`Native ESP32 HAP: encrypted pairing (${pairMs} ms in QEMU), events, exclusivity, duplicate/conflict rejection and retained identity and names after reboot passed`);
} catch (error) {
    await writeFile(join(out, "failed.log"), log);
    throw error;
} finally {
    await shutDown();
    await rm(temp, { recursive: true, force: true });
}
