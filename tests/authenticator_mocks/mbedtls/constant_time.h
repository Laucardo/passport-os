#pragma once
#include <string.h>
inline int mbedtls_ct_memcmp(const void *a, const void *b, size_t size) { return memcmp(a, b, size); }
