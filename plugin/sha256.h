/* SHA-256 (FIPS 180-4) and HMAC-SHA256 (RFC 2104). Pure: host-tested against known vectors. */
#ifndef VWA_SHA256_H
#define VWA_SHA256_H
#include "pure.h"

typedef struct { uint32_t h[8]; uint64_t bytes; uint8_t block[64]; uint32_t fill; } Sha256;
void sha256_init(Sha256 *s);
void sha256_update(Sha256 *s, const void *data, size_t n);
void sha256_final(Sha256 *s, uint8_t out[32]);
void hmac_sha256(const uint8_t *key, size_t klen, const void *msg, size_t mlen, uint8_t out[32]);
/* constant-time equality */
int ct_equal(const uint8_t *a, const uint8_t *b, size_t n);

#endif
