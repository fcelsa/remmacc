/* Thin wrappers over Windows CNG (bcrypt.dll). No third-party crypto code. */
#ifndef REMMACC_CRYPTO_H
#define REMMACC_CRYPTO_H
#include "common.h"

bool crypto_random(void *buf, size_t n);
bool crypto_md5(const void *data, size_t n, u8 out[16]);
/* ECB encryption, n must be a multiple of the block size. in may equal out. */
bool crypto_aes128_ecb_encrypt(const u8 key[16], const u8 *in, u8 *out, size_t n);
bool crypto_aes128_ecb_decrypt(const u8 key[16], const u8 *in, u8 *out, size_t n);

/* Streaming AES-128-CBC: the chain (IV) carries over between calls, in place, n % 16 == 0. */
typedef struct aes_cbc { void *alg, *key; u8 iv[16]; } aes_cbc;
bool aes_cbc_init(aes_cbc *a, const u8 key[16], const u8 iv[16]);
bool aes_cbc_encrypt(aes_cbc *a, u8 *buf, size_t n);
bool aes_cbc_decrypt(aes_cbc *a, u8 *buf, size_t n);
void aes_cbc_free(aes_cbc *a);

/* Reusable SHA-1 over the concatenation of two buffers. */
typedef struct sha1_ctx { void *alg, *h; } sha1_ctx;
bool sha1_init(sha1_ctx *s);
bool sha1_2(sha1_ctx *s, const void *a, size_t na, const void *b, size_t nb, u8 out[20]);
void sha1_free(sha1_ctx *s);

/* Constant-time comparison. */
bool crypto_equal(const void *a, const void *b, size_t n);

/*
 * Finite-field Diffie-Hellman with server-supplied group.
 * prime/generator/peer_pub are big-endian, L bytes each (generator left-padded).
 * On success our_pub (L bytes) and secret (L bytes, big-endian, left-padded) are filled.
 */
bool crypto_dh(const u8 *prime, const u8 *generator, size_t L, const u8 *peer_pub,
               u8 *our_pub, u8 *secret);

#endif
