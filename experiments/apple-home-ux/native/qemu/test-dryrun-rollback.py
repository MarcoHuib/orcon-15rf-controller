#!/usr/bin/env python3
"""The board's own bootloader returns from an unconfirmed candidate to beta 2 (release/README.md, rollback evidence).

  test-dryrun-rollback.py <candidate firmware.bin> <beta 2 image> <board bootloader.bin> <board partitions.bin> [state]

state (optional): a flash image whose stored data (NVS, Matter's KVS and the HAP region) is copied in first, for
example test-combined.mjs trial's paired-state-flash.bin (a commissioned Matter fabric and a HAP pairing). Beta 2
starts alone on it once first, up to its own stop at QEMU's missing Wi-Fi PHY, as on the board, where beta 2 always
ran before: the fixture leaves the default NVS partition blank, and on a blank partition a first start formats it and
stores what a first boot stores (net.cpp loadConfig: a generated RAMSES serial; the Wi-Fi driver's defaults). Against that
settled state the regions must be byte for byte the same when the power is cut during the candidate (only the
candidate ran) and after the crash path (the candidate, then beta 2's start) (Codex R2-08). The fixture holds no
Orcon keys in NVS (Wi-Fi, owner, RF profiles): for those this shows only that the partition is left as it was.

The flash holds exactly the board's pinned bootloader (Arduino-ESP32 2.0.16, rollback enabled) and partition table,
beta 2 as the confirmed image (VALID) in one slot and the candidate in the other, selected as NEW: the state right after
an OTA from beta 2. QEMU has no Wi-Fi PHY, so every real image stops there (panic and reset): the crash path. A second
case cuts the power (kills QEMU) while the candidate runs and starts a fresh emulator on the same flash. Both slot
layouts are checked. After each case beta 2 must be the image that starts, its slot byte for byte unchanged, and the
candidate's otadata entry ABORTED or INVALID.
"""
import hashlib, os, re, subprocess, sys, tempfile, time, zlib
from pathlib import Path

PINS = {'bootloader': 'ef4ea64b8c5175a23427d78ce4c635a2d8d1b6811750c2597c46c5d458d2494a',
        'partitions': '1d9cca96de0fe07ad7fc0648b9878ddecd9ce565e38b589ad20fea698ed4c80c'}
SLOTS = {0: 0x10000, 1: 0x340000}
OTADATA, SLOT_SIZE = 0xE000, 0x330000
RUN = 'blank'   # the run's tag in kept console names: blank, or the state file's name (Codex R4-06)
SHARED = (('nvs', 0x9000, 0xE000), ('matter-kvs', 0x670000, 0x67C000), ('hap', 0x67C000, 0x688000),
          ('sentinel', 0x7EE000, 0x7F0000))   # the ownership sentinel: spiffs' last two sectors (owner_store.cpp)
NEW, PENDING, VALID, INVALID, ABORTED = 0, 1, 2, 3, 4
STATE = {0: 'NEW', 1: 'PENDING_VERIFY', 2: 'VALID', 3: 'INVALID', 4: 'ABORTED', 0xFFFFFFFF: 'UNDEFINED'}
HERE = Path(__file__).resolve().parent
IMAGE = 'orcon-qemu-memtest:' + hashlib.sha256((HERE.parents[3] / 'test/qemu/Dockerfile').read_bytes()).hexdigest()[:12]


def entry(seq, state):   # esp_ota_select_entry_t; crc = esp_rom_crc32_le(UINT32_MAX, &ota_seq, 4)
    s = seq.to_bytes(4, 'little')
    return s + b'\xff' * 20 + state.to_bytes(4, 'little') + zlib.crc32(s, 0xFFFFFFFF).to_bytes(4, 'little')


def otadata(flash):
    out = []
    for i in range(2):
        e = flash[OTADATA + i * 0x1000:OTADATA + i * 0x1000 + 32]
        seq, state = int.from_bytes(e[:4], 'little'), int.from_bytes(e[24:28], 'little')
        crc_ok = int.from_bytes(e[28:32], 'little') == zlib.crc32(e[:4], 0xFFFFFFFF)
        out.append((seq, STATE.get(state, hex(state)), crc_ok))
    return out


def make_flash(candidate, beta2, boot, table, cand_slot, state=None):
    f = bytearray(b'\xff' * 0x800000)
    for _, start, end in SHARED if state else ():
        f[start:end] = state[start:end]
    f[0x1000:0x1000 + len(boot)] = boot
    f[0x8000:0x8000 + len(table)] = table
    beta_slot = 1 - cand_slot
    f[SLOTS[beta_slot]:SLOTS[beta_slot] + len(beta2)] = beta2
    f[SLOTS[cand_slot]:SLOTS[cand_slot] + len(candidate)] = candidate
    # seq N selects slot (N-1) % 2. Beta 2 confirmed with seq b; the OTA wrote the candidate's entry with seq b+1, NEW.
    b = 2 if beta_slot == 1 else 1
    entries = {beta_slot: entry(b, VALID), cand_slot: entry(b + 1, NEW)}
    # otadata sector i holds the entry whose seq maps to it: (seq-1) % 2 (esp_rewrite_ota_data)
    for seq_entry in entries.values():
        i = (int.from_bytes(seq_entry[:4], 'little') - 1) % 2
        f[OTADATA + i * 0x1000:OTADATA + i * 0x1000 + 32] = seq_entry
    return f


def qemu(work, name):
    subprocess.run(['docker', 'rm', '-f', name], capture_output=True)
    subprocess.run(['docker', 'run', '-d', '--rm', '--name', name, '-v', f'{work}:/w', '--entrypoint', 'qemu-system-xtensa',
                    IMAGE, '-nographic', '-machine', 'esp32', '-nic', 'none', '-monitor', 'none',
                    '-drive', 'file=/w/flash.bin,if=mtd,format=raw', '-serial', 'file:/w/serial.log'],
                   check=True, capture_output=True)


def wait(log, pattern, timeout, start=0):
    end = time.time() + timeout
    while time.time() < end:
        text = log.read_text(errors='replace') if log.exists() else ''
        m = re.search(pattern, text[start:], re.S)
        if m: return text, m
        time.sleep(0.3)
    raise AssertionError(f'missing {pattern!r} after {timeout}s:\n{(log.read_text(errors="replace") if log.exists() else "")[-2500:]}')


def stop(name):
    subprocess.run(['docker', 'rm', '-f', name], capture_output=True)


def version(image):   # esp_app_desc_t.version: the board's bootloader logs nothing, so each boot is known by the app's banner
    assert image[32:36] == bytes.fromhex('3254cdab'), 'no ESP-IDF app description'
    return image[48:80].split(b'\0', 1)[0].decode()


def app_banner(image):
    # Recovery and beta 2 share their app version. The embedded ELF digest distinguishes them.
    prefix = image[0xb0:0xb8].hex()
    return rf'App version:[ \t]+{re.escape(version(image))}\r?\n(?:(?!App version:).)*?app_init: ELF file SHA256:[ \t]+{prefix[:8]}'


def first_elf(text):
    return re.search(r'app_init: ELF file SHA256:[ \t]+([a-f0-9]{8})', text).group(1)


def firmware_banner(image):
    return re.escape(version(image).removeprefix('matter-dev-').split('-')[0])


def settle(state, beta2, boot, table):
    """The stored state as beta 2 leaves it: one start of beta 2 alone (app1, VALID, app0 empty) on it."""
    f = bytearray(b'\xff' * 0x800000)
    for _, start, end in SHARED:
        f[start:end] = state[start:end]
    f[0x1000:0x1000 + len(boot)] = boot
    f[0x8000:0x8000 + len(table)] = table
    f[SLOTS[1]:SLOTS[1] + len(beta2)] = beta2
    f[OTADATA + 0x1000:OTADATA + 0x1000 + 32] = entry(2, VALID)   # seq 2 selects slot 1, in otadata sector 1
    with tempfile.TemporaryDirectory(prefix='orcon-settle-') as t:
        work = Path(t)
        (work / 'flash.bin').write_bytes(f)
        try:
            qemu(work, 'orcon-dryrun-settle')
            wait(work / 'serial.log', rf'fw={firmware_banner(beta2)}.*(Guru Meditation|abort\(\) was called|Rebooting)', 120)
        finally:
            stop('orcon-dryrun-settle')
        settled = (work / 'flash.bin').read_bytes()
    print('settled: beta 2 started on the state once; changed by it: ' +
          (', '.join(name for name, start, end in SHARED if settled[start:end] != state[start:end]) or 'nothing'))
    return settled


def sentinel(state):
    """The ownership sentinel exactly as the firmware reads it (provision.cpp decodeSentinel and chooseSentinel; Codex
    R4-06, R5-07): each record empty (erased, or more than 2 bits off the magic), corrupt (magic bits off, version,
    reserved bytes, unknown flags, CRC-32 over bytes 0..11) or valid; the valid one with the newer sequence, compared
    wrap-aware, record 0 on a tie. (owned, pending); None when absent; 'unreadable' when corrupt with none valid."""
    recs = []
    for at in (0x7EE000, 0x7EF000):
        r = state[at:at + 16]
        off = sum(bin(x ^ y).count('1') for x, y in zip(r[:4], b'ORCS'))
        if r == b'\xff' * 16 or off > 2: recs.append(('empty', None)); continue
        if off or r[4] != 1 or r[6] or r[7] or r[5] & ~3 or zlib.crc32(r[:12]) != int.from_bytes(r[12:16], 'little'):
            recs.append(('corrupt', None)); continue
        recs.append(('valid', (int.from_bytes(r[8:12], 'little'), bool(r[5] & 1), bool(r[5] & 2))))
    (sa, ra), (sb, rb) = recs
    if sa == 'valid' and (sb != 'valid' or (ra[0] - rb[0]) & 0xFFFFFFFF < 0x80000000): return ra[1:]   # int32_t(a - b) >= 0
    if sb == 'valid': return rb[1:]
    return 'unreadable' if 'corrupt' in (sa, sb) else None


def reset_pending(state):
    """The trial holds on this state as the firmware's trialMayStart does: a pending reset, or a marker it cannot read."""
    s = sentinel(state)
    return s == 'unreadable' or bool(s and s[1])


def _sentinel_selftest():   # the firmware's choices, record by record (R5-07)
    def rec(seq, flags=1, ver=1, crc=None, magic=b'ORCS'):
        body = magic + bytes([ver, flags, 0, 0]) + seq.to_bytes(4, 'little')
        return body + (zlib.crc32(body) if crc is None else crc).to_bytes(4, 'little')
    def st(a, b):
        f = bytearray(b'\xff' * 0x800000); f[0x7EE000:0x7EE010] = a; f[0x7EF000:0x7EF010] = b; return bytes(f)
    e = b'\xff' * 16
    assert sentinel(st(e, e)) is None
    assert sentinel(st(rec(5, 1), rec(6, 3))) == (True, True)
    assert sentinel(st(rec(0xFFFFFFFF, 3), rec(0, 1))) == (True, False), 'sequence wrap: 0 is newer than 0xFFFFFFFF'
    assert sentinel(st(rec(7, 3), rec(7, 1))) == (True, True), 'a tie: record 0'
    assert sentinel(st(rec(5, 1, crc=0), e)) == 'unreadable' and reset_pending(st(rec(5, 1, crc=0), e))
    assert sentinel(st(rec(5, 1 | 8), rec(4, 1))) == (True, False), 'unknown flag bits: corrupt, the other record counts'
    assert sentinel(st(rec(5, 1, magic=b'XYZW'), e)) is None, 'far from the magic: empty, never ours'


def pending_reset_case(candidate, beta2, boot, table, cand_slot, state):
    """A factory reset is pending in the stored state: the unconfirmed image leaves it to the previous image. The
    candidate runs alone (beta 2 must not settle this state: it completes the reset), 60 s: a reset it ran would erase at
    once, before Wi-Fi. It must say so, stay PENDING_VERIFY and leave every stored region as it was."""
    title = f'candidate in app{cand_slot}, beta 2 in app{1 - cand_slot}: a factory reset pending'
    with tempfile.TemporaryDirectory(prefix='orcon-dryrun-') as t:
        work = Path(t); flash = work / 'flash.bin'; log = work / 'serial.log'
        flash.write_bytes(make_flash(candidate, beta2, boot, table, cand_slot, state))
        stored = flash.read_bytes()
        name = f'orcon-dryrun-reset-{cand_slot}'
        beta_at = SLOTS[1 - cand_slot]
        try:
            qemu(work, name)
            wait(log, app_banner(candidate) + r'.*(?:dry run|trial): a factory reset is pending', 60)
            time.sleep(45)
        finally:
            stop(name)
            if keep := os.environ.get('ORCON_DRYRUN_KEEP'):
                Path(keep).mkdir(parents=True, exist_ok=True)
                (Path(keep) / f'{RUN}-{name}-serial.log').write_bytes(log.read_bytes() if log.exists() else b'')
        after = flash.read_bytes()
        shared_unchanged(stored, after, 'while a pending factory reset met the unconfirmed image')
        states = otadata(after)
        cand = [s for seq, s, ok in states if ok and seq != 0xFFFFFFFF and (seq - 1) % 2 == cand_slot]
        beta = [s for seq, s, ok in states if ok and seq != 0xFFFFFFFF and (seq - 1) % 2 != cand_slot]
        assert cand == ['PENDING_VERIFY'], f'the candidate entry {states}'
        assert beta == ['VALID'], f'the beta 2 entry {states}'                                       # Codex R4-06
        assert after[beta_at:beta_at + SLOT_SIZE] == stored[beta_at:beta_at + SLOT_SIZE], 'beta 2 slot changed'
        print(f'PASS  {title}: left to the previous image, nothing erased, beta 2 VALID and unchanged; otadata {states}')


def shared_unchanged(before, after, when):
    changed = [name for name, start, end in SHARED if before[start:end] != after[start:end]]
    assert not changed, f'stored data changed {when}: {changed}'


def case(candidate, beta2, boot, table, cand_slot, power_cut, state=None):
    title = f"candidate in app{cand_slot}, beta 2 in app{1 - cand_slot}: {'power cut while it runs' if power_cut else 'crash in the trial boot'}"
    with tempfile.TemporaryDirectory(prefix='orcon-dryrun-') as t:
        work = Path(t); flash = work / 'flash.bin'; log = work / 'serial.log'
        flash.write_bytes(make_flash(candidate, beta2, boot, table, cand_slot, state))
        stored = flash.read_bytes()
        beta_at, cand_at = SLOTS[1 - cand_slot], SLOTS[cand_slot]
        before = flash.read_bytes()[beta_at:beta_at + SLOT_SIZE]
        name = f'orcon-dryrun-{cand_slot}-{int(power_cut)}'
        cv, bv = app_banner(candidate), app_banner(beta2)
        try:
            qemu(work, name)
            wait(log, cv + r'.*Orcon 15RF emulator starting', 60)   # the candidate's own code runs
            if power_cut:
                stop(name)                                                         # power cut
                if state: shared_unchanged(stored, flash.read_bytes(), 'while only the candidate ran')
                states = otadata(flash.read_bytes())
                assert [s for seq, s, ok in states if ok and seq != 0xFFFFFFFF and (seq - 1) % 2 == cand_slot] == ['PENDING_VERIFY'], \
                    f'the bootloader did not mark the candidate\'s own entry for the trial: {states}'   # R5-07
                log.rename(work / 'serial-1.log')
                qemu(work, name)                                                   # power back
                text, _ = wait(log, r'app_init: ELF file SHA256:[ \t]+[a-f0-9]{8}', 60)
                assert first_elf(text) == beta2[0xb0:0xb4].hex(), f'after power cut the bootloader started {first_elf(text)}'
            else:   # QEMU has no Wi-Fi PHY: the candidate panics there and resets, like a crash in a real trial boot
                wait(log, cv + r'.*' + bv, 120)   # the bootloader chose beta 2
                # QEMU keeps a timer alarm the candidate left pending (mmdiag's 100 ms sampler always has one) across
                # the soft reset: beta 2's esp_timer_init then takes that interrupt before its handler exists (PC 0 in
                # esp_timer_impl_init <- esp_intr_alloc, decoded with beta 2's ELF on 2026-12-10). Hardware resets the
                # timers on restart. Beta 2's own start is therefore checked in a fresh emulator on the same flash.
                stop(name)
                log.rename(work / 'serial-1.log')
                qemu(work, name)
                text, _ = wait(log, r'app_init: ELF file SHA256:[ \t]+[a-f0-9]{8}', 60)
                assert first_elf(text) == beta2[0xb0:0xb4].hex(), f'after a crash the bootloader started {first_elf(text)}'
            wait(log, bv + rf'.*fw={firmware_banner(beta2)}', 60)    # beta 2's own code runs
        finally:
            stop(name)
            if keep := os.environ.get('ORCON_DRYRUN_KEEP'):   # the raw console of each case, kept (Codex R3-08, R4-06)
                Path(keep).mkdir(parents=True, exist_ok=True)
                for f in sorted(work.glob('serial*.log')):
                    (Path(keep) / f'{RUN}-{name}-{f.name}').write_bytes(f.read_bytes())
        after = flash.read_bytes()
        states = otadata(after)
        cand_state = [s for seq, s, ok in states if seq != 0xFFFFFFFF and (seq - 1) % 2 == cand_slot]
        beta_state = [s for seq, s, ok in states if seq != 0xFFFFFFFF and (seq - 1) % 2 != cand_slot]
        assert all(ok for seq, _, ok in states if seq != 0xFFFFFFFF), f'an otadata entry with a bad CRC: {states}'   # R3-08
        assert after[beta_at:beta_at + SLOT_SIZE] == before, 'beta 2 slot changed'
        assert cand_state and cand_state[0] in ('ABORTED', 'INVALID'), f'candidate entry {states}'
        assert beta_state == ['VALID'], f'beta 2 entry {states}'
        if state: shared_unchanged(stored, after, 'after the candidate and beta 2 started')
        print(f'PASS  {title}: beta 2 starts again, its slot unchanged{", stored data unchanged" if state else ""}; '
              f'otadata {states}')


def main():
    if len(sys.argv) not in (5, 6): sys.exit(__doc__)
    candidate, beta2, boot, table = (Path(p).read_bytes() for p in sys.argv[1:5])
    state = Path(sys.argv[5]).read_bytes() if len(sys.argv) == 6 else None
    assert state is None or len(state) == 0x800000, 'state must be an 8 MB flash image'
    for k, b in (('bootloader', boot), ('partitions', table)):   # before anything runs, every case (Codex R4-06)
        if hashlib.sha256(b).hexdigest() != PINS[k]: sys.exit(f'{k}.bin is not the pinned board file')
    assert b'ORCON-RELEASE 1001000-beta.2;' in beta2, 'not a beta 2 image'
    print(f'candidate {hashlib.sha256(candidate).hexdigest()}, beta 2 {hashlib.sha256(beta2).hexdigest()}, '
          f'board bootloader {PINS["bootloader"][:16]}, table {PINS["partitions"][:16]}')
    if state:
        global RUN
        RUN = Path(sys.argv[5]).stem
        _sentinel_selftest()
        print(f'stored state {RUN} ({hashlib.sha256(state).hexdigest()}): sentinel {sentinel(state)}; ' + ', '.join(
            f'{name} {hashlib.sha256(state[start:end]).hexdigest()[:12]}' for name, start, end in SHARED))
        if reset_pending(state):
            for cand_slot in (0, 1):
                pending_reset_case(candidate, beta2, boot, table, cand_slot, state)
            return
        state = settle(state, beta2, boot, table)
    for cand_slot in (0, 1):
        for power_cut in (False, True):
            case(candidate, beta2, boot, table, cand_slot, power_cut, state)


if __name__ == '__main__':
    main()
