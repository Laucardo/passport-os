#pragma once

#include <cstddef>
#include <cstdint>

namespace authenticator {
inline constexpr size_t kMaxSeedBytes = 64;

// Accept standard Base32, including lowercase letters, spaces and optional padding.
bool decode_seed(const char *text, uint8_t (&seed)[kMaxSeedBytes], uint8_t &length);
bool totp(const uint8_t *seed, size_t length, uint64_t epoch, char out[7]);
}
