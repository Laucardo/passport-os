#include "apps/authenticator/authenticator_core.h"
#include "apps/authenticator/authenticator_store.h"
#include "nvs.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using Bytes = std::vector<uint8_t>;
using Namespace = std::map<std::string, Bytes>;
static Namespace partitions[3], pending[3];
static unsigned fail_commit = 0, next_random = 0;
static constexpr char seed[] = "GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ"; // RFC 6238 test key

int nvs_open(const char *label, int mode, nvs_handle_t *h) {
    assert(std::string(label) == "passport_2fa" || std::string(label) == "passport_2fakey");
    const unsigned index = std::string(label) == "passport_2fa" ? 1 : 2;
    if (mode == NVS_READONLY && partitions[index].empty()) return ESP_ERR_NVS_NOT_FOUND;
    *h = index;
    return ESP_OK;
}
void nvs_close(nvs_handle_t h) { pending[h].clear(); }
int nvs_get_blob(nvs_handle_t h, const char *k, void *out, size_t *size) {
    const auto it = partitions[h].find(k);
    if (it == partitions[h].end()) return ESP_ERR_NVS_NOT_FOUND;
    if (out) {
        if (*size < it->second.size()) return ESP_ERR_INVALID_SIZE;
        std::memcpy(out, it->second.data(), it->second.size());
    }
    *size = it->second.size();
    return ESP_OK;
}
int nvs_set_blob(nvs_handle_t h, const char *k, const void *data, size_t size) {
    const auto *p = static_cast<const uint8_t *>(data);
    pending[h][k] = Bytes(p, p + size);
    return ESP_OK;
}
int nvs_commit(nvs_handle_t h) {
    if (h == fail_commit) { fail_commit = 0; return ESP_FAIL; }
    for (const auto &record : pending[h]) partitions[h][record.first] = record.second;
    return ESP_OK;
}
void esp_fill_random(void *dest, size_t n) {
    auto *p = static_cast<uint8_t *>(dest);
    while (n--) *p++ = static_cast<uint8_t>(++next_random);
}

#ifndef AUTHENTICATOR_REAL_CRYPTO
#include "mbedtls/md.h"
#include "mbedtls/gcm.h"
// Standard-library-only host runs use precomputed HMAC-SHA1 responses to the
// RFC's public key and counters. Firmware uses mbed TLS for both HMAC and GCM.
const int *mbedtls_md_info_from_type(int type) { assert(type == MBEDTLS_MD_SHA1); return &MBEDTLS_MD_SHA1; }
int mbedtls_md_hmac(const int *, const uint8_t *k, size_t len, const uint8_t *msg, size_t n, uint8_t *out) {
    static const std::map<uint64_t, std::string> digests = {
        {0, "cc93cf18508d94934c64b65d8ba7667fb7cde4b0"}, {1, "75a48a19d4cbe100644e8ac1397eea747a2d33ab"},
        {2, "0bacb7fa082fef30782211938bc1c5e70416ff44"}, {37037036, "278c02e53610f84c40bd9135acd4101012410a14"},
        {37037037, "b0092b21d048af209da0a1ddd498ade8a79487ed"}, {41152263, "907cd1a9116564ecb9d5d1780325f246173fe703"},
        {66666666, "25a326d31fc366244cad054976020c7b56b13d5f"}, {666666666, "ab07e97e2c1278769dbcd75783aabde75ed8550a"},
    };
    assert(len == 20 && std::memcmp(k, "12345678901234567890", len) == 0 && n == 8);
    uint64_t step = 0;
    for (size_t i = 0; i < n; ++i) step = step * 256 + msg[i];
    const auto &hex = digests.at(step);
    for (size_t i = 0; i < 20; ++i) out[i] = static_cast<uint8_t>(std::stoul(hex.substr(2 * i, 2), nullptr, 16));
    return 0;
}
// This stand-in verifies the full set of inputs supplied at seal/open time.
// It checks storage protocol and error behavior, without implementing crypto.
using Captured = std::array<Bytes, 5>; // key, nonce, AAD, tag, ciphertext
static std::map<Captured, Bytes> captured;
void mbedtls_gcm_init(mbedtls_gcm_context *c) { *c = {}; }
void mbedtls_gcm_free(mbedtls_gcm_context *c) { *c = {}; }
int mbedtls_gcm_setkey(mbedtls_gcm_context *c, int cipher, const uint8_t *k, unsigned bits) {
    assert(bits == 256 && cipher == MBEDTLS_CIPHER_ID_AES);
    std::memcpy(c->key, k, 32);
    return 0;
}
static Captured inputs(const mbedtls_gcm_context *c, const uint8_t *iv, size_t n,
                       const uint8_t *aad, size_t a, const uint8_t *tag, size_t t,
                       const uint8_t *ciphertext, size_t length) {
    assert(n == 12 && t == 16 && a > 0);
    return {Bytes(c->key, c->key + 32), Bytes(iv, iv + n), Bytes(aad, aad + a),
            Bytes(tag, tag + t), Bytes(ciphertext, ciphertext + length)};
}
int mbedtls_gcm_crypt_and_tag(mbedtls_gcm_context *c, int mode, size_t length, const uint8_t *iv,
                              size_t n, const uint8_t *aad, size_t a, const uint8_t *in,
                              uint8_t *out, size_t t, uint8_t *tag) {
    assert(mode == MBEDTLS_GCM_ENCRYPT);
    std::fill_n(tag, t, 0x5a);
    std::fill_n(out, length, 0xa5);
    const auto inserted = captured.emplace(inputs(c, iv, n, aad, a, tag, t, out, length), Bytes(in, in + length));
    assert(inserted.second);
    return 0;
}
int mbedtls_gcm_auth_decrypt(mbedtls_gcm_context *c, size_t length, const uint8_t *iv, size_t n,
                             const uint8_t *aad, size_t a, const uint8_t *tag, size_t t,
                             const uint8_t *in, uint8_t *out) {
    const auto it = captured.find(inputs(c, iv, n, aad, a, tag, t, in, length));
    if (it == captured.end()) return -1;
    std::copy(it->second.begin(), it->second.end(), out);
    return 0;
}
#endif

int main() {
    uint8_t decoded[authenticator::kMaxSeedBytes]{}, bytes = 0;
    assert(authenticator::decode_seed("mZ xW6===", decoded, bytes) && bytes == 3 && std::memcmp(decoded, "foo", 3) == 0);
    for (const char *bad : {"", "A", "AB", "MZXW6====", "MZ=XW6", "AAA", "=A", "0001", "otpauth://test"})
        assert(!authenticator::decode_seed(bad, decoded, bytes));
    assert(!authenticator::decode_seed(std::string(104, 'A').c_str(), decoded, bytes));
    assert(authenticator::decode_seed(seed, decoded, bytes));
    char code[7], name[49];
    const struct { uint64_t t; const char *code; } vectors[] = {
        {29, "755224"}, {30, "287082"}, {59, "287082"}, {60, "359152"},
        {1111111109, "081804"}, {1111111111, "050471"}, {1234567890, "005924"},
        {2000000000, "279037"}, {20000000000ULL, "353130"}};
    for (const auto &v : vectors) {
        assert(authenticator::totp(decoded, bytes, v.t, code));
        assert(std::strcmp(v.code, code) == 0);
    }
    using R = AuthenticatorSave;
    size_t count = 0;
    assert(authenticator_count(count) && count == 0 && !authenticator_code(0, 59, code));
    for (const char *bad : {"", "  ", "A\nB", "\xc0\xff"}) assert(authenticator_save(bad, seed) == R::InvalidName);
    assert(authenticator_save(std::string(49, 'z').c_str(), seed) == R::InvalidName);
    assert(authenticator_save("Test", "000") == R::InvalidSecret);
    fail_commit = 2;
    assert(authenticator_save("Test", seed) == R::StorageError && partitions[1].empty());
    fail_commit = 1;
    assert(authenticator_save("Test", seed) == R::StorageError && partitions[1].empty());
    const auto original_keys = partitions[2];
    assert(authenticator_save("Test", seed) == R::Ok && original_keys == partitions[2]);
    const auto original_records = partitions[1];
    assert(authenticator_save("Test", seed) == R::Ok && partitions[1] == original_records);
    assert(authenticator_save("Test", "MY======") == R::DuplicateName);
    assert(authenticator_count(count) && count == 1 && authenticator_name(0, name, sizeof(name)) && std::strcmp(name, "Test") == 0);
    assert(!authenticator_name(0, name, 4) && name[0] == '\0');
    assert(authenticator_code(0, 59, code) && std::strcmp(code, "287082") == 0);
    partitions[2].clear();
    assert(authenticator_save("Other", seed) == R::StorageError && partitions[2].empty());
    assert(!authenticator_code(0, 59, code) && code[0] == '\0');
    partitions[2] = original_keys;
    partitions[1]["acc0"].back() ^= 1;
    assert(!authenticator_code(0, 59, code) && code[0] == '\0');
    assert(authenticator_save("Other", seed) == R::StorageError);
    partitions[1] = original_records;
    for (size_t i = 1; i < kAuthenticatorCapacity; ++i) {
        const std::string label = "Account " + std::to_string(i);
        assert(authenticator_save(label.c_str(), seed) == R::Ok);
    }
    assert(authenticator_save("Too many", seed) == R::Full && authenticator_count(count) && count == kAuthenticatorCapacity);
    std::swap(partitions[1]["acc0"], partitions[1]["acc1"]);
    assert(!authenticator_code(0, 59, code));
    partitions[1].erase("acc0");
    assert(!authenticator_count(count) && count == 0);
    assert(authenticator_save("Hole", seed) == R::StorageError);
    std::puts("Authenticator vectors, persistence, retry and corruption tests passed.");
}
