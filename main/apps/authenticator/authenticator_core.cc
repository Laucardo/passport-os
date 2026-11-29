#include "authenticator_core.h"
#include "authenticator_store.h"

#include "mbedtls/md.h"
#include "mbedtls/platform_util.h"

namespace authenticator {
bool decode_seed(const char *text, uint8_t (&seed)[kMaxSeedBytes], uint8_t &length) {
    length = 0;
    if (!text) return false;
    size_t letters = 0, padding = 0, used = 0;
    unsigned bits = 0, accumulator = 0;
    for (size_t i = 0; text[i]; ++i) {
        if (i >= kAuthenticatorSecretTextBytes) return false;
        char c = text[i];
        if (c == ' ') continue;
        if (c == '=') {
            ++padding;
            continue;
        }
        if (padding) return false;
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        unsigned value;
        if (c >= 'A' && c <= 'Z') value = c - 'A';
        else if (c >= '2' && c <= '7') value = c - '2' + 26;
        else return false;
        ++letters;
        accumulator = (accumulator << 5) | value;
        bits += 5;
        if (bits >= 8) {
            if (used == kMaxSeedBytes) return false;
            bits -= 8;
            seed[used++] = static_cast<uint8_t>(accumulator >> bits);
            accumulator &= (1U << bits) - 1;
        }
    }
    // A full extra character or nonzero pad bits cannot encode whole octets.
    if (!used || bits >= 5 || accumulator) return false;
    if (padding && padding != (8 - letters % 8) % 8) return false;
    length = static_cast<uint8_t>(used);
    return true;
}

bool totp(const uint8_t *seed, size_t length, uint64_t epoch, char out[7]) {
    if (!out) return false;
    out[0] = '\0';
    if (!seed || !length || length > kMaxSeedBytes) return false;
    uint8_t counter[8];
    uint64_t step = epoch / 30;
    for (size_t i = sizeof(counter); i > 0; --i) {
        counter[i - 1] = static_cast<uint8_t>(step);
        step >>= 8;
    }
    const auto *sha1 = mbedtls_md_info_from_type(MBEDTLS_MD_SHA1);
    uint8_t digest[20]{};
    if (!sha1 || mbedtls_md_hmac(sha1, seed, length, counter, sizeof(counter), digest) != 0) {
        mbedtls_platform_zeroize(digest, sizeof(digest));
        return false;
    }
    const unsigned off = digest[19] & 0x0f;
    uint32_t number = (static_cast<uint32_t>(digest[off] & 0x7f) << 24) |
                      (static_cast<uint32_t>(digest[off + 1]) << 16) |
                      (static_cast<uint32_t>(digest[off + 2]) << 8) | digest[off + 3];
    mbedtls_platform_zeroize(digest, sizeof(digest));
    out[6] = '\0';
    for (unsigned i = 6; i > 0; --i) {
        out[i - 1] = static_cast<char>('0' + number % 10);
        number /= 10;
    }
    return true;
}
}
