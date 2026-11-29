#pragma once

#include <cstddef>
#include <cstdint>

inline constexpr size_t kAuthenticatorCapacity = 12;
inline constexpr size_t kAuthenticatorNameBytes = 48; // UTF-8, excluding the terminator
inline constexpr size_t kAuthenticatorSecretTextBytes = 160;

enum class AuthenticatorSave { Ok, InvalidName, InvalidSecret, DuplicateName, Full, StorageError };

AuthenticatorSave authenticator_save(const char *name, const char *secret);
bool authenticator_count(size_t &count);
bool authenticator_name(size_t index, char *out, size_t size);
bool authenticator_code(size_t index, uint64_t epoch, char out[7]);
