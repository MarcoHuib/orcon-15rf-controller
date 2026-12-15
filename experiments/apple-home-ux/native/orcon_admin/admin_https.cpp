#include "admin_https.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>

#include <esp_heap_caps.h>
#include <esp_https_server.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <mbedtls/platform_util.h>
#include <qrcode.h>
extern "C" {
#include <hap.h>
}

#include "admin_boot.h"
#include "admin_json.h"
#include "admin_page.h"
#include "orcon_hap.h"
#include "tls_identity.h"

namespace admin_https {
namespace {
// Only the management boot needs this, so it is one heap block from start() on, not static RAM.
struct State {
    Host host;
    tls_identity::Identity identity;   // esp_tls reads certificate and key per connection
    adminboot::Sessions sessions;
    adminboot::Throttle throttle;
    char origin[80];
    char rootFingerprint[96];   // what the owner compares with the operating system's certificate view
};
State* st;
httpd_handle_t server;
std::atomic<uint32_t> activity{0};
std::atomic<bool> leaving{false}, proving{false};

uint32_t now() { return uint32_t(esp_timer_get_time() / 1000); }
void random(uint8_t* out, size_t n) { esp_fill_random(out, n); }

esp_err_t send(httpd_req_t* req, const char* status, const char* type, const char* body) {
    // Owner data is never cached, framed or sniffed. No HSTS: it would also bind the plain HTTP
    // interface on port 80 of the same name to HTTPS, which only exists in this boot.
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, type);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(req, "Referrer-Policy", "no-referrer");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    httpd_resp_set_hdr(req, "Content-Security-Policy",
        "default-src 'self'; img-src 'self' data:; style-src 'self' 'unsafe-inline'; frame-ancestors 'none'; "
        "form-action 'none'; base-uri 'none'");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}
esp_err_t json(httpd_req_t* req, const char* status, const char* body) { return send(req, status, "application/json", body); }

bool header(httpd_req_t* req, const char* name, char* out, size_t cap) {
    return httpd_req_get_hdr_value_str(req, name, out, cap) == ESP_OK;
}

// Host (DNS rebinding) always; for a mutation also our own Origin and a JSON body (no simple cross-site form).
bool sameSite(httpd_req_t* req, bool mutation) {
    char value[96];
    const size_t n = strlen(st->host.hostname);
    if (!header(req, "Host", value, sizeof(value)) || strncmp(value, st->host.hostname, n) ||
        (value[n] && strcmp(value + n, ":443"))) return false;
    if (!mutation) return true;
    return header(req, "Origin", value, sizeof(value)) && !strcmp(value, st->origin) &&
           header(req, "Content-Type", value, sizeof(value)) && !strncmp(value, "application/json", 16);
}

adminboot::Sessions::Slot* session(httpd_req_t* req, bool mutation) {
    char cookie[200], id[33], csrf[40];
    if (!header(req, "Cookie", cookie, sizeof(cookie)) || !adminboot::cookieSession(cookie, id)) return nullptr;
    auto* slot = st->sessions.find(id, now());
    if (slot && mutation && !(header(req, "X-Orcon-Token", csrf, sizeof(csrf)) && adminboot::Sessions::equal(csrf, slot->csrf)))
        return nullptr;
    return slot;
}

// The whole request body, NUL-terminated; false when it is larger than cap - 1 or incomplete.
bool body(httpd_req_t* req, char* out, size_t cap) {
    if (req->content_len >= cap) return false;
    size_t got = 0;
    for (int timeouts = 0; got < req->content_len && timeouts < 3;) {
        const int n = httpd_req_recv(req, out + got, req->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) { ++timeouts; continue; }
        if (n <= 0) return false;
        got += size_t(n);
    }
    out[got] = 0;
    return got == req->content_len;
}

// A flat JSON object of string values, decoded in place so the caller can wipe secrets afterwards.
struct Field { const char* key; char* value; };
int strings(char* p, Field* out, int max) {
    auto space = [&] { while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p; };
    auto text = [&](char*& start) {
        if (*p != '"') return false;
        char* w = start = ++p;
        while (*p != '"') {
            if (!*p || static_cast<unsigned char>(*p) < 0x20) return false;
            if (*p == '\\') {
                switch (*++p) {
                case 'n': *w++ = '\n'; break;
                case 'r': *w++ = '\r'; break;
                case 't': *w++ = '\t'; break;
                case '"': case '\\': case '/': *w++ = *p; break;
                default: return false;
                }
                ++p;
            } else *w++ = *p++;
        }
        ++p;
        *w = 0;
        return true;
    };
    int n = 0;
    space();
    if (*p++ != '{') return -1;
    space();
    if (*p == '}') { ++p; space(); return *p ? -1 : 0; }
    for (;;) {
        char *key, *value;
        if (n == max || !text(key)) return -1;
        space();
        if (*p++ != ':') return -1;
        space();
        if (!text(value)) return -1;
        for (int i = 0; i < n; ++i) if (!strcmp(out[i].key, key)) return -1;
        out[n++] = {key, value};
        space();
        if (*p == ',') { ++p; space(); continue; }
        if (*p != '}') return -1;
        ++p;
        space();
        return *p ? -1 : n;
    }
}
const char* get(Field* fields, int n, const char* key) {
    for (int i = 0; i < n; ++i) if (!strcmp(fields[i].key, key)) return fields[i].value;
    return nullptr;
}

// A guarded owner mutation with a small JSON body. On false the refusal was sent.
bool mutation(httpd_req_t* req, char* in, size_t cap) {
    if (!sameSite(req, true)) { json(req, "403 Forbidden", "{\"error\":\"forbidden-request\"}"); return false; }
    if (!session(req, true)) { json(req, "401 Unauthorized", "{\"error\":\"login-required\"}"); return false; }
    if (!body(req, in, cap)) { json(req, "400 Bad Request", "{\"error\":\"request-format\"}"); return false; }
    activity = now();
    return true;
}

// ---- QR code of the HomeKit setup payload, as SVG ----
char* qrTarget;
size_t qrCap;
void qrSvg(esp_qrcode_handle_t qr) {
    const int size = esp_qrcode_get_size(qr);
    int at = snprintf(qrTarget, qrCap, "<svg xmlns='http://www.w3.org/2000/svg' viewBox='-4 -4 %d %d' "
                      "shape-rendering='crispEdges'><rect x='-4' y='-4' width='%d' height='%d' fill='#fff'/><path d='",
                      size + 8, size + 8, size + 8, size + 8);
    for (int y = 0; y < size; ++y)
        for (int x = 0; x < size;) {
            if (!esp_qrcode_get_module(qr, x, y)) { ++x; continue; }
            int run = 1;
            while (x + run < size && esp_qrcode_get_module(qr, x + run, y)) ++run;
            if (at > 0 && size_t(at) < qrCap) at += snprintf(qrTarget + at, qrCap - at, "M%d %dh%dv1h-%dz", x, y, run, run);
            x += run;
        }
    if (at > 0 && size_t(at) < qrCap) snprintf(qrTarget + at, qrCap - at, "'/></svg>");
    if (at <= 0 || size_t(at) >= qrCap) qrTarget[0] = 0;
}

// ---- routes ----
esp_err_t pageRoute(httpd_req_t* req) {
    if (!sameSite(req, false)) return json(req, "403 Forbidden", "{\"error\":\"forbidden-request\"}");
    return send(req, "200 OK", "text/html; charset=utf-8", assets::html);
}
esp_err_t appRoute(httpd_req_t* req) {
    if (!sameSite(req, false)) return json(req, "403 Forbidden", "{\"error\":\"forbidden-request\"}");
    return send(req, "200 OK", "text/javascript; charset=utf-8", assets::js);
}

esp_err_t login(httpd_req_t* req) {
    if (!sameSite(req, true)) return json(req, "403 Forbidden", "{\"error\":\"forbidden-request\"}");
    char retry[64];
    if (const uint32_t wait = st->throttle.waitMs(now())) {
        snprintf(retry, sizeof(retry), "{\"error\":\"login-locked\",\"retry_s\":%u}", unsigned((wait + 999) / 1000));
        return json(req, "429 Too Many Requests", retry);
    }
    constexpr size_t cap = 2048;
    std::unique_ptr<char[]> in(new (std::nothrow) char[cap]);
    if (!in) return json(req, "503 Service Unavailable", "{\"error\":\"memory\"}");
    Field fields[2];
    const int n = body(req, in.get(), cap) ? strings(in.get(), fields, 2) : -1;
    const char* pem = get(fields, n, "pem");
    const char* passphrase = get(fields, n, "passphrase");
    bool ok = false;
    if (n == 2 && pem && passphrase) {
        proving = true;
        ok = st->host.ownerProof(pem, passphrase);
        proving = false;
    }
    mbedtls_platform_zeroize(in.get(), cap);
    if (n != 2 || !pem || !passphrase) return json(req, "400 Bad Request", "{\"error\":\"request-format\"}");
    if (!ok) {
        st->throttle.failure(now());
        snprintf(retry, sizeof(retry), "{\"error\":\"bad-key-or-passphrase\",\"retry_s\":%u}",
                 unsigned((st->throttle.waitMs(now()) + 999) / 1000));
        return json(req, "401 Unauthorized", retry);
    }
    st->throttle.success();
    activity = now();
    const auto& slot = st->sessions.create(now(), random);
    char cookie[96], reply[64];
    snprintf(cookie, sizeof(cookie), "orcon_admin=%s; Path=/; Secure; HttpOnly; SameSite=Strict", slot.id);
    snprintf(reply, sizeof(reply), "{\"ok\":true,\"token\":\"%s\"}", slot.csrf);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
    return json(req, "200 OK", reply);
}

esp_err_t logout(httpd_req_t* req) {
    char in[8];
    if (!mutation(req, in, sizeof(in))) return ESP_OK;
    char cookie[200], id[33];
    if (header(req, "Cookie", cookie, sizeof(cookie)) && adminboot::cookieSession(cookie, id)) st->sessions.remove(id);
    httpd_resp_set_hdr(req, "Set-Cookie", "orcon_admin=; Path=/; Secure; HttpOnly; SameSite=Strict; Max-Age=0");
    return json(req, "200 OK", "{\"ok\":true}");
}

esp_err_t state(httpd_req_t* req) {
    if (!sameSite(req, false)) return json(req, "403 Forbidden", "{\"error\":\"forbidden-request\"}");
    const uint32_t t = now();
    const unsigned left = t < adminboot::MAX_MS ? unsigned((adminboot::MAX_MS - t) / 1000) : 0;
    const auto* slot = session(req, false);
    char out[1400];
    if (!slot) {
        snprintf(out, sizeof(out), "{\"mode\":\"management\",\"login\":false,\"left_s\":%u,\"root_sha256\":\"%s\"}",
                 left, st->rootFingerprint);
        return json(req, "200 OK", out);
    }
    orcon_hap::Controller list[8];
    const int count = orcon_hap::listControllers(list, 8);
    int at = snprintf(out, sizeof(out), "{\"mode\":\"management\",\"login\":true,\"token\":\"%s\",\"left_s\":%u,"
                      "\"root_sha256\":\"%s\",\"hap\":{\"state\":\"%s\",\"paired\":%d,\"window\":\"%s\",\"controllers\":[",
                      slot->csrf, left, st->rootFingerprint, st->host.hapState(), count < 0 ? 0 : count,
                      orcon_hap::pairWindowOpen() ? "open" : "closed");
    at = adminjson::appendControllers(out, sizeof(out), at, list, count);
    if (at <= 0 || size_t(at) + 4 > sizeof(out)) return json(req, "500 Internal Server Error", "{\"error\":\"size\"}");
    strcpy(out + at, "]}}");
    return json(req, "200 OK", out);
}

esp_err_t window(httpd_req_t* req) {
    char in[24];
    if (!mutation(req, in, sizeof(in))) return ESP_OK;
    if (!strcmp(in, "{\"open\":false}")) {
        orcon_hap::closePairWindow();
        return json(req, "200 OK", "{\"window\":\"closed\"}");
    }
    char code[11]{};
    if (strcmp(in, "{\"open\":true}") || !orcon_hap::openPairWindow(code) || !code[0])
        return json(req, "409 Conflict", "{\"error\":\"pair-window-unavailable\"}");
    constexpr size_t cap = 3072;
    std::unique_ptr<char[]> out(new (std::nothrow) char[cap]), svg(new (std::nothrow) char[2400]);
    char payload[32]{};
    esp_err_t sent;
    if (!out || !svg || !orcon_hap::setupPayload(code, payload, sizeof(payload))) {
        orcon_hap::closePairWindow();
        sent = json(req, "503 Service Unavailable", "{\"error\":\"memory\"}");
    } else {
        qrTarget = svg.get();
        qrCap = 2400;
        esp_qrcode_config_t qr{qrSvg, 4, ESP_QRCODE_ECC_MED};
        if (esp_qrcode_generate(&qr, payload) != ESP_OK) svg[0] = 0;
        snprintf(out.get(), cap, "{\"window\":\"open\",\"seconds\":%u,\"code\":\"%s\",\"payload\":\"%s\",\"qr\":\"%s\"}",
                 unsigned(orcon_hap::pairingWindowMs / 1000), code, payload, svg.get());
        sent = json(req, "200 OK", out.get());
        mbedtls_platform_zeroize(out.get(), cap);
        mbedtls_platform_zeroize(svg.get(), 2400);
    }
    mbedtls_platform_zeroize(code, sizeof(code));
    mbedtls_platform_zeroize(payload, sizeof(payload));
    return sent;
}

esp_err_t removeRoute(httpd_req_t* req) {
    char in[128];
    if (!mutation(req, in, sizeof(in))) return ESP_OK;
    Field fields[1];
    const int n = strings(in, fields, 1);
    const char* id = get(fields, n, "id");
    if (n != 1 || !id) return json(req, "400 Bad Request", "{\"error\":\"request-format\"}");
    return orcon_hap::removeController(id) ? json(req, "200 OK", "{\"removed\":true}")
                                           : json(req, "404 Not Found", "{\"error\":\"unknown-controller\"}");
}

esp_err_t setup(httpd_req_t* req) {
    char in[8];
    if (!mutation(req, in, sizeof(in))) return ESP_OK;
    if (strcmp(in, "{}")) return json(req, "400 Bad Request", "{\"error\":\"request-format\"}");
    char out[80];
    if (const char* refused = st->host.provisionHomeKit()) {
        snprintf(out, sizeof(out), "{\"error\":\"%s\"}", refused);
        return json(req, "409 Conflict", out);
    }
    return json(req, "200 OK", "{\"ok\":true}");
}

esp_err_t reset(httpd_req_t* req) {
    char in[40];
    if (!mutation(req, in, sizeof(in))) return ESP_OK;
    if (strcmp(in, "{\"confirm\":\"HomeKit\"}")) return json(req, "400 Bad Request", "{\"error\":\"request-format\"}");
    char out[80];
    if (const char* refused = st->host.resetHomeKit()) {
        snprintf(out, sizeof(out), "{\"error\":\"%s\"}", refused);
        return json(req, "409 Conflict", out);
    }
    orcon_hap::closePairWindow();
    leaving = true;
    return json(req, "202 Accepted", "{\"restart\":\"homekit-reset\"}");
}

esp_err_t exitRoute(httpd_req_t* req) {
    char in[8];
    if (!mutation(req, in, sizeof(in))) return ESP_OK;
    if (strcmp(in, "{}")) return json(req, "400 Bad Request", "{\"error\":\"request-format\"}");
    orcon_hap::closePairWindow();
    leaving = true;
    return json(req, "202 Accepted", "{\"restart\":\"normal\"}");
}
}

esp_err_t start(const Host& h) {
    if (server) return ESP_OK;
    st = new (std::nothrow) State{};
    if (!st) return ESP_ERR_NO_MEM;
    st->host = h;
    activity = now();
    snprintf(st->origin, sizeof(st->origin), "https://%s", st->host.hostname);
    tls_identity::Identity* identity = &st->identity;
    esp_err_t result = tls_identity::load(st->host.hostname, st->host.owner, *identity);
    if (result != ESP_OK) result = tls_identity::issue(st->host.hostname, st->host.owner, *identity);
    if (result != ESP_OK) { stop(); return result; }
    if (!tls_identity::fingerprint(identity->root, st->rootFingerprint)) st->rootFingerprint[0] = 0;
    httpd_ssl_config_t config = HTTPD_SSL_CONFIG_DEFAULT();
    config.servercert = reinterpret_cast<const uint8_t*>(identity->cert);
    config.servercert_len = strlen(identity->cert) + 1;
    config.prvtkey_pem = reinterpret_cast<const uint8_t*>(identity->key);
    config.prvtkey_len = strlen(identity->key) + 1;
    config.httpd.max_open_sockets = 3;
    config.httpd.lru_purge_enable = true;
    config.httpd.ctrl_port = 32770;
    config.httpd.max_resp_headers = 10;
    config.httpd.max_uri_handlers = 10;
    config.httpd.stack_size = 10240;   // the owner key proof (PBKDF2, AES, P-256) runs in this task
    result = httpd_ssl_start(&server, &config);
    if (result != ESP_OK) { server = nullptr; stop(); return result; }
    static const httpd_uri_t routes[] = {
        {"/", HTTP_GET, pageRoute, nullptr},
        {"/app.js", HTTP_GET, appRoute, nullptr},
        {"/api/admin/state", HTTP_GET, state, nullptr},
        {"/api/admin/login", HTTP_POST, login, nullptr},
        {"/api/admin/logout", HTTP_POST, logout, nullptr},
        {"/api/admin/homekit/window", HTTP_POST, window, nullptr},
        {"/api/admin/homekit/remove", HTTP_POST, removeRoute, nullptr},
        {"/api/admin/homekit/setup", HTTP_POST, setup, nullptr},
        {"/api/admin/homekit/reset", HTTP_POST, reset, nullptr},
        {"/api/admin/exit", HTTP_POST, exitRoute, nullptr},
    };
    for (const auto& route : routes) httpd_register_uri_handler(server, &route);
    return ESP_OK;
}

void stop() {
    if (server) httpd_ssl_stop(server);
    server = nullptr;
    if (st) mbedtls_platform_zeroize(st, sizeof(*st));   // sessions and the server key
    delete st;
    st = nullptr;
}

uint32_t lastActivity() { return activity; }
bool cancelled() { return leaving; }
bool busy() { return proving || orcon_hap::pairWindowOpen(); }
}
