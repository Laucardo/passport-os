#pragma once
#include <cstddef>
#include <cstdint>
constexpr int MBEDTLS_MD_SHA1 = 1;
const int *mbedtls_md_info_from_type(int);
int mbedtls_md_hmac(const int *, const uint8_t *, size_t, const uint8_t *, size_t, uint8_t *);
