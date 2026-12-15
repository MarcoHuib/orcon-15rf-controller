// Host tests for the signed-OTA rules (manifest, variants, streamed image checks). Synthetic data only.
#include "ota_policy.h"
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>
using namespace otap;
static int checks = 0, fails = 0;
#define CHECK(x, m) do { ++checks; if (!(x)) { ++fails; printf("FAIL %s (line %d)\n", m, __LINE__); } } while (0)
static const char* MAC = "02:00:00:00:00:08";
static const char* NONCE = "00112233445566778899aabbccddeeff";
static const char* COMMIT = "0123456789abcdef0123456789abcdef01234567";
static const char* SHA = "aa00000000000000000000000000000000000000000000000000000000000055";
static std::string manifest(const char* variant = "rx-only", const char* env = "heltec_v2_sx1276", bool tx = false,
                            unsigned size = 4096, const char* mac = MAC, const char* extra = "") {
    char b[600];
    snprintf(b, sizeof(b), "{\"v\":1,\"mac\":\"%s\",\"env\":\"%s\",\"variant\":\"%s\",\"allow_tx\":%s,\"commit\":\"%s\",\"size\":%u,"
             "\"sha256\":\"%s\",\"nonce\":\"%s\"%s}", mac, env, variant, tx ? "true" : "false", COMMIT, size, SHA, NONCE, extra);
    return b;
}
// Every current image of the ownership model carries OWNER_MODEL_MARKER and OWNER_KEY_MARKER; owner=false builds one from
// before the model, ownerKey=false one without owner-key recovery (an older owner image, or a build without the model).
static std::vector<uint8_t> image(std::initializer_list<const char*> parts, size_t pad = 3000, bool owner = true, bool ownerKey = true) {
    std::vector<uint8_t> v(pad, 0xA5);
    for (const char* p : parts) { v.insert(v.end(), p, p + strlen(p)); v.insert(v.end(), 97, 0x00); }
    if (owner) { v.insert(v.end(), OWNER_MODEL_MARKER, OWNER_MODEL_MARKER + strlen(OWNER_MODEL_MARKER)); v.insert(v.end(), 50, 0x00); }
    if (ownerKey) { v.insert(v.end(), OWNER_KEY_MARKER, OWNER_KEY_MARKER + strlen(OWNER_KEY_MARKER)); v.insert(v.end(), 50, 0x00); }
    return v;
}
static std::string release(const char* variant = "control", const char* env = "heltec_v2_sx1276_control", bool tx = true,
                           unsigned version = 7, const char* extra = "", const char* kind = "orcon-release") {
    char b[600];
    snprintf(b, sizeof(b), "{\"v\":2,\"kind\":\"%s\",\"env\":\"%s\",\"variant\":\"%s\",\"allow_tx\":%s,\"commit\":\"%s\","
             "\"version\":%u,\"size\":4096,\"sha256\":\"%s\"%s}", kind, env, variant, tx ? "true" : "false", COMMIT, version, SHA, extra);
    return b;
}
static Scanner scan(const std::vector<uint8_t>& img, size_t chunk) {
    Scanner s(COMMIT);
    for (size_t i = 0; i < img.size(); i += chunk) s.feed(img.data() + i, std::min(chunk, img.size() - i));
    return s;
}
int main() {
    Manifest m;
    // ---- parsing ----
    CHECK(!parseManifest(manifest().c_str(), m) && m.variant == Variant::RxOnly && !m.allowTx && m.size == 4096 &&
          m.sha256[0] == 0xaa && m.sha256[31] == 0x55 && !strcmp(m.mac, MAC), "valid RX-only manifest parsed");
    CHECK(!strcmp(parseManifest(manifest("rx-only", "heltec_v2_sx1276", false, 4096, MAC, ",\"x\":1").c_str(), m), "unknown-field"), "unknown field refused");
    CHECK(!strcmp(parseManifest("{\"v\":1}", m), "missing-field"), "missing fields refused");
    CHECK(!strcmp(parseManifest("not json", m), "bad-manifest"), "garbage refused");
    CHECK(!strcmp(parseManifest(manifest("rf-unlimited").c_str(), m), "variant-not-approved"), "unapproved variant refused");
    { std::string s = manifest(); s.replace(s.find(COMMIT), 3, "xyz"); CHECK(!strcmp(parseManifest(s.c_str(), m), "bad-manifest"), "non-hex commit refused"); }
    // ---- manifest against the device ----
    parseManifest(manifest().c_str(), m);
    CHECK(!checkManifest(m, MAC, NONCE, 0x330000), "RX-only manifest for this board accepted");
    CHECK(!checkManifest(m, "02:00:00:00:00:08", NONCE, 0x330000), "MAC compare");
    { Manifest u; parseManifest(manifest("rx-only", "heltec_v2_sx1276", false, 4096, "02:00:00:00:00:0A").c_str(), u);
      CHECK(!checkManifest(u, "02:00:00:00:00:0a", NONCE, 0x330000), "MAC case-insensitive"); }
    CHECK(!strcmp(checkManifest(m, "02:00:00:00:00:09", NONCE, 0x330000), "wrong-board"), "other board refused");
    CHECK(!strcmp(checkManifest(m, MAC, "ffffffffffffffffffffffffffffffff", 0x330000), "nonce-mismatch"), "replayed/old nonce refused");
    CHECK(!strcmp(checkManifest(m, MAC, "", 0x330000), "nonce-required"), "expired nonce refused");
    CHECK(!strcmp(checkManifest(m, MAC, NONCE, 4095), "image-too-large"), "image larger than the slot refused");
    { Manifest z; parseManifest(manifest("rx-only", "heltec_v2_sx1276", false, 0).c_str(), z); CHECK(!strcmp(checkManifest(z, MAC, NONCE, 0x330000), "image-too-large"), "empty image refused"); }
    { Manifest x; parseManifest(manifest("rx-only", "heltec_v2_sx1276", true).c_str(), x); CHECK(!strcmp(checkManifest(x, MAC, NONCE, 0x330000), "variant-mismatch"), "RX-only claiming TX refused"); }
    { Manifest x; parseManifest(manifest("rf-test", "heltec_v2_sx1276_rftest", false).c_str(), x); CHECK(!strcmp(checkManifest(x, MAC, NONCE, 0x330000), "variant-mismatch"), "RF test without allow_tx refused"); }
    { Manifest x; parseManifest(manifest("rf-test", "heltec_v2_sx1276_webctl", true).c_str(), x); CHECK(!strcmp(checkManifest(x, MAC, NONCE, 0x330000), "variant-mismatch"), "uncapped RF env refused"); }
    { Manifest x; parseManifest(manifest("rx-only", "heltec_v2_sx1276_rftest", false).c_str(), x); CHECK(!strcmp(checkManifest(x, MAC, NONCE, 0x330000), "variant-mismatch"), "RX label on the RF env refused"); }
    // ---- streamed image ----
    const auto rx = image({COMMIT, "SX1276 direct RX (TX disabled)", "RX-ONLY TEST FIRMWARE", SIGNED_OTA_MARKER});
    Manifest mr; parseManifest(manifest("rx-only", "heltec_v2_sx1276", false, (unsigned)rx.size()).c_str(), mr);
    for (size_t chunk : {1u, 7u, 63u, 64u, 65u, 255u, 256u, 257u, 1436u, 100000u}) {
        const Scanner s = scan(rx, chunk);
        CHECK(s.rxRadio && s.rxBanner && s.signedOta && s.commitStamp && !s.txCode && !s.rfTest && !s.legacyOta && !s.dryRun,
              "markers found for every chunk size (patterns straddle chunk boundaries)");
        CHECK(!checkImage(mr, s, (uint32_t)rx.size(), mr.sha256), "RX-only image accepted");
    }
    { const Scanner s = scan(rx, 512);
      CHECK(!strcmp(checkImage(mr, s, (uint32_t)rx.size() - 1, mr.sha256), "size-mismatch"), "truncated upload refused");
      uint8_t bad[32]; memcpy(bad, mr.sha256, 32); bad[5] ^= 1;
      CHECK(!strcmp(checkImage(mr, s, (uint32_t)rx.size(), bad), "hash-mismatch"), "corrupted image refused"); }
    { const auto noOta = image({COMMIT, "SX1276 direct RX (TX disabled)", "RX-ONLY TEST FIRMWARE"});
      Manifest x; parseManifest(manifest("rx-only", "heltec_v2_sx1276", false, (unsigned)noOta.size()).c_str(), x);
      CHECK(!strcmp(checkImage(x, scan(noOta, 300), (uint32_t)noOta.size(), x.sha256), "image-without-signed-ota"),
            "image that would remove the WiFi update path refused"); }
    { const auto legacy = image({COMMIT, "SX1276 direct RX (TX disabled)", "RX-ONLY TEST FIRMWARE", SIGNED_OTA_MARKER, "ArduinoOTA"});
      Manifest x; parseManifest(manifest("rx-only", "heltec_v2_sx1276", false, (unsigned)legacy.size()).c_str(), x);
      CHECK(!strcmp(checkImage(x, scan(legacy, 300), (uint32_t)legacy.size(), x.sha256), "image-has-unauthenticated-ota"), "unauthenticated OTA refused"); }
    { const auto other = image({"fedcba9876543210fedcba9876543210fedcba98", "SX1276 direct RX (TX disabled)", "RX-ONLY TEST FIRMWARE", SIGNED_OTA_MARKER});
      Manifest x; parseManifest(manifest("rx-only", "heltec_v2_sx1276", false, (unsigned)other.size()).c_str(), x);
      CHECK(!strcmp(checkImage(x, scan(other, 300), (uint32_t)other.size(), x.sha256), "commit-not-in-image"), "image of another commit refused"); }
    const auto rf = image({COMMIT, "SX1276 direct RX + txpoc packet TX (RF TEST: max 50 packets per boot)", SIGNED_OTA_MARKER});
    { Manifest x; parseManifest(manifest("rx-only", "heltec_v2_sx1276", false, (unsigned)rf.size()).c_str(), x);
      CHECK(!strcmp(checkImage(x, scan(rf, 300), (uint32_t)rf.size(), x.sha256), "image-not-rx-only"), "RF image labelled RX-only refused (no silent TX)"); }
    { Manifest x; parseManifest(manifest("rf-test", "heltec_v2_sx1276_rftest", true, (unsigned)rf.size()).c_str(), x);
      CHECK(!checkManifest(x, MAC, NONCE, 0x330000) && !checkImage(x, scan(rf, 999), (uint32_t)rf.size(), x.sha256), "explicit RF test image accepted");
      Manifest y; parseManifest(manifest("rf-test", "heltec_v2_sx1276_rftest", true, (unsigned)rx.size()).c_str(), y);
      CHECK(!strcmp(checkImage(y, scan(rx, 300), (uint32_t)rx.size(), y.sha256), "image-not-rf-test"), "RX image labelled RF refused"); }
    { const auto uncapped = image({COMMIT, "SX1276 direct RX + txpoc packet TX", SIGNED_OTA_MARKER});
      Manifest x; parseManifest(manifest("rf-test", "heltec_v2_sx1276_rftest", true, (unsigned)uncapped.size()).c_str(), x);
      CHECK(!strcmp(checkImage(x, scan(uncapped, 300), (uint32_t)uncapped.size(), x.sha256), "image-not-rf-test"), "uncapped RF image refused"); }
    { const auto dry = image({COMMIT, "SX1276 direct RX (TX disabled)", "RX-ONLY TEST FIRMWARE", "tx-poc-dryrun", SIGNED_OTA_MARKER});
      Manifest x; parseManifest(manifest("rx-only", "heltec_v2_sx1276", false, (unsigned)dry.size()).c_str(), x);
      CHECK(!strcmp(checkImage(x, scan(dry, 300), (uint32_t)dry.size(), x.sha256), "image-not-rx-only"), "dry-run image not accepted as RX-only"); }
    // ---- the daily-use control image: its own variant, env, TX statement and marker ----
    const auto ctl = image({COMMIT, "SX1276 direct RX + txpoc packet TX (CONTROL: max 10/min, 60/h)", SIGNED_OTA_MARKER});
    { Manifest x;
      CHECK(!parseManifest(manifest("control", "heltec_v2_sx1276_control", true, (unsigned)ctl.size()).c_str(), x) &&
            x.variant == Variant::Control && !strcmp(variantName(x.variant), "control"), "control manifest parsed");
      CHECK(!checkManifest(x, MAC, NONCE, 0x330000), "control manifest for this board accepted");
      for (size_t chunk : {1u, 63u, 64u, 65u, 256u, 1436u}) {
          const Scanner s = scan(ctl, chunk);
          CHECK(s.control && s.txCode && !s.rfTest && !s.rxRadio && !s.dryRun, "control marker found for every chunk size");
          CHECK(!checkImage(x, s, (uint32_t)ctl.size(), x.sha256), "control image accepted");
      } }
    { Manifest x; parseManifest(manifest("control", "heltec_v2_sx1276_control", false).c_str(), x);
      CHECK(!strcmp(checkManifest(x, MAC, NONCE, 0x330000), "variant-mismatch"), "control without allow_tx refused"); }
    { Manifest x; parseManifest(manifest("control", "heltec_v2_sx1276_rftest", true).c_str(), x);
      CHECK(!strcmp(checkManifest(x, MAC, NONCE, 0x330000), "variant-mismatch"), "control label on the RF test env refused"); }
    { Manifest x; parseManifest(manifest("rf-test", "heltec_v2_sx1276_control", true).c_str(), x);
      CHECK(!strcmp(checkManifest(x, MAC, NONCE, 0x330000), "variant-mismatch"), "RF test label on the control env refused"); }
    { Manifest x; parseManifest(manifest("control", "heltec_v2_sx1276_control", true, (unsigned)rf.size()).c_str(), x);
      CHECK(!strcmp(checkImage(x, scan(rf, 300), (uint32_t)rf.size(), x.sha256), "image-not-control"), "capped RF test image labelled control refused"); }
    { Manifest x; parseManifest(manifest("control", "heltec_v2_sx1276_control", true, (unsigned)rx.size()).c_str(), x);
      CHECK(!strcmp(checkImage(x, scan(rx, 300), (uint32_t)rx.size(), x.sha256), "image-not-control"), "RX-only image labelled control refused"); }
    { const auto uncapped = image({COMMIT, "SX1276 direct RX + txpoc packet TX", SIGNED_OTA_MARKER});
      Manifest x; parseManifest(manifest("control", "heltec_v2_sx1276_control", true, (unsigned)uncapped.size()).c_str(), x);
      CHECK(!strcmp(checkImage(x, scan(uncapped, 300), (uint32_t)uncapped.size(), x.sha256), "image-not-control"), "unbudgeted RF image refused"); }
    // ---- the control firmware with Matter: its own variant, env and marker, never one without the other (docs/MATTER.md)
    const auto mtr = image({COMMIT, "SX1276 direct RX + txpoc packet TX (CONTROL: max 10/min, 60/h)", "ORCON-MATTER-FIRMWARE v1", SIGNED_OTA_MARKER});
    { Manifest x;
      CHECK(!parseManifest(manifest("control-matter", "heltec_v2_matter", true, (unsigned)mtr.size()).c_str(), x) &&
            x.variant == Variant::ControlMatter && !strcmp(variantName(x.variant), "control-matter"), "Matter manifest parsed");
      CHECK(!checkManifest(x, MAC, NONCE, 0x330000), "Matter manifest for this board accepted");
      for (size_t chunk : {1u, 23u, 24u, 25u, 256u, 1436u}) {
          const Scanner s = scan(mtr, chunk);
          CHECK(s.matter && s.control && s.txCode && !s.rfTest && !s.rxRadio, "Matter marker found for every chunk size");
          CHECK(!checkImage(x, s, (uint32_t)mtr.size(), x.sha256), "Matter image accepted as control-matter");
      }
      Manifest y; parseManifest(manifest("control-matter", "heltec_v2_matter", true, (unsigned)ctl.size()).c_str(), y);
      CHECK(!strcmp(checkImage(y, scan(ctl, 300), (uint32_t)ctl.size(), y.sha256), "image-not-control-matter"), "control image labelled control-matter refused"); }
    { Manifest x; parseManifest(manifest("control", "heltec_v2_sx1276_control", true, (unsigned)mtr.size()).c_str(), x);
      CHECK(!strcmp(checkImage(x, scan(mtr, 300), (uint32_t)mtr.size(), x.sha256), "image-not-control"), "Matter image labelled control refused: never Matter unseen");
      CHECK(!scan(ctl, 300).matter, "the control image carries no Matter marker"); }
    // ---- a private migration build (it holds a Matter identity itself): installable, never kept after a factory reset
    { const auto mig = image({COMMIT, "SX1276 direct RX + txpoc packet TX (CONTROL: max 10/min, 60/h)", "ORCON-MATTER-FIRMWARE v1",
                              "ORCON-MATTER-EMBEDDED-IDENTITY v1", SIGNED_OTA_MARKER});
      Manifest x; parseManifest(manifest("control-matter", "heltec_v2_matter", true, (unsigned)mig.size()).c_str(), x);
      bool all = true;
      for (size_t chunk : {1u, 32u, 33u, 34u, 256u, 1436u}) {
          const Scanner s = scan(mig, chunk);
          all = all && s.matter && s.matterIdentity && ownerRecovery(s) && !keepAfterReset(s) &&
                !checkImage(x, s, (uint32_t)mig.size(), x.sha256);
      }
      CHECK(all, "migration build: its identity marker found for every chunk size; installable, never kept after a reset");
      const Scanner u = scan(mtr, 300), c = scan(ctl, 300);
      CHECK(!u.matterIdentity && keepAfterReset(u), "the universal Matter image holds no identity marker: it stays the rollback target");
      CHECK(!c.matterIdentity && keepAfterReset(c), "the control image neither"); }
    { Manifest x; parseManifest(manifest("control-matter", "heltec_v2_sx1276_control", true).c_str(), x);
      CHECK(!strcmp(checkManifest(x, MAC, NONCE, 0x330000), "variant-mismatch"), "control-matter with the control env refused"); }
    { Manifest x; parseManifest(manifest("control-matter", "heltec_v2_matter", false).c_str(), x);
      CHECK(!strcmp(checkManifest(x, MAC, NONCE, 0x330000), "variant-mismatch"), "control-matter without TX refused"); }
    { Manifest x; parseManifest(manifest("control", "heltec_v2_matter", true).c_str(), x);
      CHECK(!strcmp(checkManifest(x, MAC, NONCE, 0x330000), "variant-mismatch"), "control with the Matter env refused"); }
    { Manifest x; parseManifest(release("control-matter", "heltec_v2_matter", true, 9).c_str(), x);
      CHECK(!checkManifest(x, "", "", 0x330000, 7), "a Matter release (v2): one signature for every board, as the control release"); }
    // ---- a local install of another variant only with the owner's explicit confirmation
    CHECK(variantChange(Variant::ControlMatter, "control-matter", false) == nullptr, "same variant: no confirmation needed");
    CHECK(!strcmp(variantChange(Variant::Control, "control-matter", false), "variant-change-unconfirmed"), "with -> without Matter: confirmation needed");
    CHECK(!strcmp(variantChange(Variant::ControlMatter, "control", false), "variant-change-unconfirmed"), "without -> with Matter: confirmation needed");
    CHECK(!strcmp(variantChange(Variant::RxOnly, "control", false), "variant-change-unconfirmed"), "control -> RX-only: confirmation needed");
    CHECK(!variantChange(Variant::Control, "control-matter", true) && !variantChange(Variant::RxOnly, "control", true), "confirmed: allowed");
    CHECK(!strcmp(variantChange(Variant::Control, "other", false), "variant-change-unconfirmed") &&
          !strcmp(variantChange(Variant::Control, nullptr, false), "variant-change-unconfirmed"), "an unknown own variant always asks");
    { Manifest x; parseManifest(manifest("rx-only", "heltec_v2_sx1276", false, (unsigned)ctl.size()).c_str(), x);
      CHECK(!strcmp(checkImage(x, scan(ctl, 300), (uint32_t)ctl.size(), x.sha256), "image-not-rx-only"), "control image labelled RX-only refused (no silent TX)");
      Manifest y; parseManifest(manifest("rf-test", "heltec_v2_sx1276_rftest", true, (unsigned)ctl.size()).c_str(), y);
      CHECK(!strcmp(checkImage(y, scan(ctl, 300), (uint32_t)ctl.size(), y.sha256), "image-not-rf-test"), "control image labelled RF test refused"); }
    // ---- ownership model: images that predate it never come back over the air ----
    { const auto oldRx = image({COMMIT, "SX1276 direct RX (TX disabled)", "RX-ONLY TEST FIRMWARE", SIGNED_OTA_MARKER}, 3000, false);
      Manifest x; parseManifest(manifest("rx-only", "heltec_v2_sx1276", false, (unsigned)oldRx.size()).c_str(), x);
      CHECK(!strcmp(checkImage(x, scan(oldRx, 300), (uint32_t)oldRx.size(), x.sha256), "image-predates-owner-model"),
            "pre-owner image refused (its recovery would trust the release key)");
      const auto split = image({COMMIT, "SX1276 direct RX (TX disabled)", "RX-ONLY TEST FIRMWARE", SIGNED_OTA_MARKER});
      Manifest y; parseManifest(manifest("rx-only", "heltec_v2_sx1276", false, (unsigned)split.size()).c_str(), y);
      bool all = true;
      for (size_t ch : {1u, 7u, 13u, 64u, 255u}) all = all && !checkImage(y, scan(split, ch), (uint32_t)split.size(), y.sha256);
      CHECK(all, "owner-model marker found across any chunk boundary");
      // A build without the ownership model also contains OWNER_MODEL_MARKER (the scanner's own copy), but never the
      // owner-key marker: it would confirm on a keyless board without owner recovery (Codex legacy r3).
      const auto noKey = image({COMMIT, "SX1276 direct RX (TX disabled)", "RX-ONLY TEST FIRMWARE", SIGNED_OTA_MARKER}, 3000, true, false);
      Manifest z; parseManifest(manifest("rx-only", "heltec_v2_sx1276", false, (unsigned)noKey.size()).c_str(), z);
      all = true;
      for (size_t ch : {1u, 7u, 13u, 64u, 255u}) all = all && !strcmp(checkImage(z, scan(noKey, ch), (uint32_t)noKey.size(), z.sha256), "image-without-owner-key");
      CHECK(all, "image without the owner-key marker refused, at any chunk size");
      Scanner k(""); k.feed(split.data(), split.size()); Scanner n(""); n.feed(noKey.data(), noKey.size());
      CHECK(k.ownerKey && !n.ownerKey && n.ownerModel, "the encoded owner-key pattern matches the plain marker only"); }
    // ---- trial boot: confirm only when healthy (the caller adds the owner key), at most once a second, rollback at the deadline ----
    { const uint32_t C = 60000, R = 300000; uint32_t last = 0;
      CHECK(trialStep(59999, true, last, C, R) == Trial::Wait && last == 0, "trial: no confirmation before 60 s");
      CHECK(trialStep(60000, true, last, C, R) == Trial::TryConfirm && last == 60000, "trial: healthy at 60 s: one attempt");
      CHECK(trialStep(60500, true, last, C, R) == Trial::Wait, "trial: a failed attempt (e.g. no owner key) is retried after 1 s, not every pass");
      CHECK(trialStep(61000, true, last, C, R) == Trial::TryConfirm, "trial: the next attempt reads the key again");
      CHECK(trialStep(200000, false, last, C, R) == Trial::Wait, "trial: unhealthy before the deadline: wait");
      CHECK(trialStep(300000, false, last, C, R) == Trial::Rollback, "trial: unhealthy at 300 s: rollback");
      last = 299800;
      CHECK(trialStep(300000, true, last, C, R) == Trial::Rollback, "trial: attempts keep failing past 300 s: rollback");
      last = 290000;
      CHECK(trialStep(300100, true, last, C, R) == Trial::Rollback, "trial: the deadline wins over a due attempt (Codex legacy r3)");
      last = 0; bool rolled = false; uint32_t tries = 0;   // slow passes (>= 1 s apart), every attempt failing (no owner key)
      for (uint32_t t = 297500; t <= 310000 && !rolled; t += 1500) { const Trial d = trialStep(t, true, last, C, R); tries += d == Trial::TryConfirm; rolled = d == Trial::Rollback && t >= R && t < R + 1500; }
      CHECK(rolled && tries == 2, "trial: slow passes with due attempts still roll back at the first pass past 300 s");
      last = 0;
      CHECK(trialStep(4000000000u, false, last, C, R) == Trial::Rollback, "trial: never confirmed: rollback whatever the clock");
      // A held trial (POST /api/ota/hold, or a trial-only dry run from boot on: ota_signed.cpp g_hold) is never healthy.
      bool tried = false, waited = true; last = 0;
      for (uint32_t t = 0; t < R; t += 100) { const Trial d = trialStep(t, false, last, C, R); tried |= d == Trial::TryConfirm; waited &= d == Trial::Wait; }
      CHECK(!tried && waited && trialStep(R, false, last, C, R) == Trial::Rollback, "trial: held from boot: no attempt in 300 s, then rollback"); }
    { uint32_t since = 0, last = 0;
      CHECK(!trialHealthyFor(55000, true, since, 60000), "trial: late readiness starts a fresh interval");
      CHECK(!trialHealthyFor(114999, true, since, 60000), "trial: one millisecond short of sustained health");
      CHECK(!trialHealthyFor(115000, false, since, 60000) && since == 0, "trial: failed check clears the interval");
      CHECK(!trialHealthyFor(116000, true, since, 60000), "trial: recovery starts a new interval");
      CHECK(trialHealthyFor(176000, true, since, 60000), "trial: full healthy interval completed");
      CHECK(trialStep(300000, true, last, 60000, 300000) == Trial::Rollback, "trial: deadline wins even after sustained health"); }
    // ---- trial-only dry run: read-only for the owner (ota_signed.cpp middleware) ----
    CHECK(dryRunRequestAllowed(true, "/api/profiles") && dryRunRequestAllowed(true, "/api/connect"), "dry run: every GET passes");
    CHECK(dryRunRequestAllowed(false, "/api/auth/login") && dryRunRequestAllowed(false, "/api/auth/logout") && dryRunRequestAllowed(false, "/api/setup/restart"),
          "dry run: login, logout and restart (back to the previous image) pass");
    { bool none = true;
      for (const char* u : std::initializer_list<const char*>{"/api/profiles/delete", "/api/profiles/save", "/api/wifi", "/api/setup/wifi/forget", "/api/auth/password",
                            "/api/connect/remove", "/api/connect/window", "/api/connect/activate", "/api/native-probe", "/api/native-probe/hap-reset",
                            "/api/provision/key", "/api/update/channel", "/api/ota/begin", "/api/siri/key", "/api/oled", "/api/auth/login/x",
                            "/api/auth/logi", "", nullptr})
          none = none && !dryRunRequestAllowed(false, u);
      CHECK(none, "dry run: every other request is refused (profiles, Wi-Fi, password, Matter fabrics, HomeKit, keys, updates)"); }
    CHECK(!dryRunRequestAllowed(false, "/api/remote/send"), "dry run: the web RF command is refused by default");
    CHECK(dryRunRequestAllowed(false, "/api/remote/send", true) && !dryRunRequestAllowed(false, "/api/remote/sendx", true) &&
          !dryRunRequestAllowed(false, "/api/profiles/save", true) && dryRunRequestAllowed(false, "/api/auth/login", true) &&
          dryRunRequestAllowed(false, "/api/native-probe/hap-pair/open", true) && dryRunRequestAllowed(false, "/api/native-probe/hap-pair/close", true) &&
          !dryRunRequestAllowed(false, "/api/native-probe/hap-reset", true) && !dryRunRequestAllowed(false, "/api/native-probe/hap-setup", true) &&
          !dryRunRequestAllowed(false, "/api/native-probe", true),
          "final validation trial: only the web RF command and HomeKit's pairing window pass in addition (no storage write)");
    CHECK(!dryRunRequestAllowed(false, "/api/native-probe/hap-pair/open") && !dryRunRequestAllowed(false, "/api/native-probe/hap-pair/close"),
          "dry run: HomeKit's pairing window is refused by default");
    // ---- the running image's OTA state (Codex legacy r6): only a positive VALID/UNDEFINED read opens the writer ----
    CHECK(runState(true, 2) == RunState::Settled && runState(true, 0xFFFFFFFFu) == RunState::Settled, "state: VALID and UNDEFINED (boot_app0) are settled");
    CHECK(runState(true, 1) == RunState::Trial, "state: PENDING_VERIFY is a trial");
    CHECK(runState(true, 0) == RunState::Unknown && runState(true, 3) == RunState::Unknown && runState(true, 4) == RunState::Unknown &&
          runState(true, 7) == RunState::Unknown, "state: NEW, INVALID, ABORTED and any other value stay unknown");
    CHECK(runState(false, 2) == RunState::Unknown && runState(false, 1) == RunState::Unknown && runState(false, 0xFFFFFFFFu) == RunState::Unknown,
          "state: a failed read is unknown, whatever the output holds");
    // ---- the removed Legacy recovery: an image with the release-key password reset is never written again ----
    { const auto withReset = image({COMMIT, "SX1276 direct RX (TX disabled)", "RX-ONLY TEST FIRMWARE", SIGNED_OTA_MARKER, "orcon-auth-reset"});
      Manifest x; parseManifest(manifest("rx-only", "heltec_v2_sx1276", false, (unsigned)withReset.size()).c_str(), x);
      bool all = true;
      for (size_t ch : {1u, 5u, 9u, 64u, 300u})
          all = all && !strcmp(checkImage(x, scan(withReset, ch), (uint32_t)withReset.size(), x.sha256), "image-has-release-key-recovery");
      CHECK(all, "an image with the release-key password reset is refused, across any chunk boundary");
      Scanner s(""); s.feed(withReset.data(), withReset.size());
      CHECK(s.ownerModel && s.signedOta && !s.legacyOta && s.releaseKeyReset && ownerRecovery(s), "it still reads as an owner-model image (a valid rollback target)");
      // A build without the ownership model carried OWNER_MODEL_MARKER before the owner-key marker existed: not a rollback target.
      const auto modelOnly = image({COMMIT, "SX1276 direct RX (TX disabled)", "RX-ONLY TEST FIRMWARE", SIGNED_OTA_MARKER}, 3000, true, false);
      const auto current = image({COMMIT, "SX1276 direct RX (TX disabled)", "RX-ONLY TEST FIRMWARE", SIGNED_OTA_MARKER});
      const auto preOwner = image({COMMIT, "SX1276 direct RX (TX disabled)", "RX-ONLY TEST FIRMWARE", SIGNED_OTA_MARKER, "orcon-auth-reset"}, 3000, false, false);
      Scanner a(""), b(""), c(""); a.feed(modelOnly.data(), modelOnly.size()); b.feed(current.data(), current.size()); c.feed(preOwner.data(), preOwner.size());
      CHECK(!ownerRecovery(a) && ownerRecovery(b) && !ownerRecovery(c), "rollback targets: this firmware and the older owner images, never a model-only build or a pre-owner image (Codex legacy r4)"); }
    // ---- v2 release manifests: one signature for every board ----
    { Manifest r;
      CHECK(!parseManifest(release().c_str(), r) && r.v == 2 && r.version == 7 && r.variant == Variant::Control && r.allowTx && !r.mac[0] && !r.nonce[0],
            "release manifest parsed (no board, no nonce)");
      CHECK(!checkManifest(r, MAC, "", 0x330000, 7) && !checkManifest(r, "02:00:00:00:00:77", "", 0x330000, 0),
            "release: any board, no nonce, same or newer version");
      CHECK(!strcmp(checkManifest(r, MAC, "", 0x330000, 8), "older-release"), "release: never older than the running release");
      CHECK(!strcmp(checkManifest(r, MAC, "", 4095, 0), "image-too-large"), "release: slot size still checked");
      Manifest t; parseManifest(release("rf-test", "heltec_v2_sx1276_rftest", true).c_str(), t);
      CHECK(!strcmp(checkManifest(t, MAC, "", 0x330000, 0), "variant-not-released"), "release: the RF test image is never published");
      Manifest rx; parseManifest(release("rx-only", "heltec_v2_sx1276", false).c_str(), rx);
      CHECK(!checkManifest(rx, MAC, "", 0x330000, 0), "release: RX-only accepted");
      Manifest lie; parseManifest(release("rx-only", "heltec_v2_sx1276", true).c_str(), lie);
      CHECK(!strcmp(checkManifest(lie, MAC, "", 0x330000, 0), "variant-mismatch"), "release: RX-only claiming TX refused");
      Manifest z;
      CHECK(!strcmp(parseManifest(release("control", "heltec_v2_sx1276_control", true, 7, "", "orcon-auth-reset").c_str(), z), "bad-manifest"),
            "release: wrong kind refused");
      CHECK(!strcmp(parseManifest(release("control", "heltec_v2_sx1276_control", true, 7, ",\"mac\":\"02:00:00:00:00:08\"").c_str(), z), "unknown-field"),
            "release: v1 fields are not mixed in");
      std::string noVer = release(); noVer.replace(noVer.find("\"version\":7,"), 12, "\"versio\":7,");
      CHECK(!strcmp(parseManifest(noVer.c_str(), z), "unknown-field"), "release: version required");
      std::string neg = release(); neg.replace(neg.find("\"version\":7"), 11, "\"version\":-1");
      CHECK(!strcmp(parseManifest(neg.c_str(), z), "bad-manifest"), "release: negative version refused");
      // A v1 manifest is not a release: it still needs this board and a nonce.
      Manifest v1; parseManifest(manifest().c_str(), v1);
      CHECK(!strcmp(checkManifest(v1, MAC, "", 0x330000, 0), "nonce-required"), "targeted manifest still needs its nonce");
      std::string v3 = manifest(); v3.replace(v3.find("\"v\":1"), 5, "\"v\":3");
      Manifest m3; CHECK(!parseManifest(v3.c_str(), m3) && !strcmp(checkManifest(m3, MAC, NONCE, 0x330000), "manifest-version"), "unknown version refused"); }
    printf("ota policy: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
