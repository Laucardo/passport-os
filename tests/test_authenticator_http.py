"""Run the phone import HTTP handler with fragmented transport and an in-memory store."""
import os
from pathlib import Path
import subprocess
import tempfile

repo = Path(__file__).resolve().parents[1]
source = (repo / "main/apps/home/home_upload.cc").read_text(encoding="utf-8")
handler = source[source.index("static bool flat_authenticator_json("):source.index("static esp_err_t handler_setup(")]
fixture = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstring>
#include <string>
#include "apps/authenticator/authenticator_store.h"
#include "phone_time.h"

using esp_err_t = int;
constexpr int ESP_OK = 0;
struct httpd_req_t {
    std::string body;
    size_t content_len;
    size_t received = 0;
    explicit httpd_req_t(std::string data) : body(data), content_len(body.size()) {}
};
static bool authorized = true, protected_client = true, disconnect = false, expire_during_read = false;
static std::atomic<int64_t> s_finish_at{0};
static int status, saves, syncs;
static std::string response, saved_name, saved_secret;
static AuthenticatorSave save_result = AuthenticatorSave::Ok;
static AuthenticatorSave save_mock(const char *name, const char *secret) {
    ++saves;
    saved_name = name;
    saved_secret = secret;
    return save_result;
}
AuthenticatorSave authenticator_save(const char *name, const char *secret) { return save_mock(name, secret); }
extern "C" void passport_phone_time(int64_t epoch, int minutes) {
    assert(epoch == 1800000000 && minutes == 480);
    ++syncs;
}
static int httpd_req_to_sockfd(httpd_req_t *) { return 3; }
struct WifiManager {
    static WifiManager &GetInstance() { static WifiManager wifi; return wifi; }
    bool IsProtectedApClient(int fd) const { assert(fd == 3); return protected_client; }
};
static int64_t esp_timer_get_time() { return 0; }
static bool token_ok(httpd_req_t *) { return authorized; }
static int send_json(httpd_req_t *, int code, const char *json) {
    status = code;
    response = json;
    return ESP_OK;
}
static int httpd_req_get_hdr_value_str(httpd_req_t *, const char *key, char *out, size_t size) {
    assert(std::strcmp(key, "Content-Type") == 0 && size >= sizeof("application/json"));
    std::strcpy(out, "application/json");
    return ESP_OK;
}
static int httpd_req_recv(httpd_req_t *req, char *out, size_t size) {
    if (disconnect && req->received) return 0;
    if (expire_during_read) protected_client = false;
    size = std::min({size, size_t(7), req->body.size() - req->received});
    std::memcpy(out, req->body.data() + req->received, size);
    req->received += size;
    return static_cast<int>(size);
}
static void mbedtls_platform_zeroize(void *p, size_t n) { std::memset(p, 0, n); }
'''
cases = r'''
int main() {
    const std::string good = R"({"name":"Work [A]","secret":"JBSWY3DPEHPK3PXP","epoch":1800000000,"tz_minutes":480})";
    auto check = [&](std::string body, int expected, const char *result, size_t *received = nullptr) {
        httpd_req_t req(body);
        status = 0;
        handler_authenticator_post(&req);
        assert(status == expected && response.find(result) != std::string::npos);
        assert(response.find("JBSWY3DPEHPK3PXP") == std::string::npos);
        if (received) *received = req.received;
    };
    size_t bytes = 0;
    check(good, 200, "true", &bytes);
    assert(bytes == good.size() && saves == 1 && syncs == 1 && saved_name == "Work [A]" && saved_secret == "JBSWY3DPEHPK3PXP");
    authorized = false; check(good, 401, "unauthorized", &bytes); assert(bytes == 0);
    authorized = true; protected_client = false; check(good, 403, "authenticator_window", &bytes); assert(bytes == 0);
    protected_client = true; s_finish_at = 1; check(good, 403, "authenticator_window", &bytes); assert(bytes == 0);
    s_finish_at = 0; expire_during_read = true; check(good, 403, "authenticator_window");
    expire_during_read = false; protected_client = true; disconnect = true; check(good, 400, "recv"); disconnect = false;
    check(std::string(512, 'a'), 400, "size", &bytes); assert(bytes == 0);
    check("{\"name\":{\"a\":1},\"secret\":\"1234\"}", 400, "json");
    check(good + "extra", 400, "json");
    check(good + std::string(1, '\0'), 400, "json");
    check(R"({"name":"A\u0000B","secret":"ABCD"})", 400, "json");
    check(R"({"name":"A"})", 400, "authenticator_secret");
    check(R"({"secret":"A"})", 400, "authenticator_name");
    assert(saves == 1 && syncs == 1);
    for (const auto &[result, code, error] : {
        std::tuple{AuthenticatorSave::InvalidSecret,400,"authenticator_secret"},
        std::tuple{AuthenticatorSave::InvalidName,400,"authenticator_name"},
        std::tuple{AuthenticatorSave::DuplicateName,409,"authenticator_duplicate"},
        std::tuple{AuthenticatorSave::Full,409,"authenticator_full"},
        std::tuple{AuthenticatorSave::StorageError,500,"authenticator_store"}}) {
        save_result = result; check(good, code, error);
    }
    assert(syncs == 1);
}
'''
with tempfile.TemporaryDirectory(prefix="passport-2fa-http-") as temp:
    work = Path(temp)
    (work / "test.cc").write_text("#include <tuple>\n" + fixture + handler + cases, encoding="utf-8")
    json = repo / "tests/vendor/cjson"
    binary = work / ("test.exe" if os.name == "nt" else "test")
    subprocess.run([os.environ.get("CC", "cc"), "-c", str(json / "cJSON.c"), "-o", str(work / "json.o")], check=True)
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-I", str(repo / "main"), "-I", str(repo / "components/esp-wifi-connect/include"), "-I", str(json),
                    str(work / "test.cc"), str(work / "json.o"), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("2FA HTTP: protected session, bounded fragmented POST, validation, storage results and phone time: PASS")
