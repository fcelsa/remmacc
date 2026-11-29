/*
 * Noise_XXpsk3_25519_AESGCM_SHA256 (Noise Protocol Framework, revision 34), portable C99.
 * Shared by the Windows client (src/, backend noise_cng.c) and the Mac server (mac/server/,
 * backend crypto.swift). Checked against the cacophony test vector in both self-tests.
 *
 *   -> e                    (msg 1, initiator: the client)
 *   <- e, ee, s, es         (msg 2, responder: the server)
 *   -> s, se, psk           (msg 3)
 *
 * The PSK is mixed in at the end of message 3, after the responder has learned the initiator's
 * static key: the server picks the PSK for that key (the one-time pairing secret for an unknown
 * client, the long-term secret agreed at pairing for a known one) through a callback.
 */
#ifndef REMMACC_NOISE_H
#define REMMACC_NOISE_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define NOISE_KEY 32
#define NOISE_TAG 16
#define NOISE_MAX_MSG 65535

/* ---- crypto backend: implemented once per platform ---- */
bool nc_random(uint8_t *p, size_t n);
bool nc_x25519_pub(const uint8_t priv[32], uint8_t pub[32]);
bool nc_x25519(const uint8_t priv[32], const uint8_t peer[32], uint8_t out[32]);
/* SHA-256 of a || b (b may be NULL / 0). */
void nc_sha256(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen, uint8_t out[32]);
/* AES-256-GCM, 96-bit nonce given; ct gets len + 16 bytes (tag last). */
bool nc_aesgcm_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *ad, size_t adlen,
                    const uint8_t *pt, size_t len, uint8_t *ct);
bool nc_aesgcm_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *ad, size_t adlen,
                    const uint8_t *ct, size_t len_with_tag, uint8_t *pt);
void nc_wipe(void *p, size_t n);

/* ---- Noise ---- */
typedef struct noise_cipher {
    uint8_t k[32];
    bool has_k;
    uint64_t n;
} noise_cipher;

/* Responder: the PSK for this initiator static key; false = refuse the handshake. */
typedef bool (*noise_psk_fn)(void *ctx, const uint8_t rs[32], uint8_t psk[32]);

typedef struct noise_hs {
    bool initiator;
    int step;                       /* messages processed so far, 0..3 */
    bool failed;
    noise_cipher cs;
    uint8_t ck[32], h[32];
    uint8_t s_priv[32], s_pub[32];
    uint8_t e_priv[32], e_pub[32];
    bool fixed_e;                   /* tests: ephemeral key given */
    uint8_t rs[32], re[32];
    uint8_t psk[32];
    bool has_psk;
    noise_psk_fn psk_fn;
    void *psk_ctx;
} noise_hs;

/* s_priv: this side's static private key. */
bool noise_init(noise_hs *hs, bool initiator, const uint8_t *prologue, size_t plen, const uint8_t s_priv[32]);
void noise_set_psk(noise_hs *hs, const uint8_t psk[32]);                      /* initiator */
void noise_set_psk_fn(noise_hs *hs, noise_psk_fn fn, void *ctx);              /* responder */
void noise_set_ephemeral(noise_hs *hs, const uint8_t e_priv[32]);             /* tests only */

/* Next handshake message: write when it is our turn, read otherwise. Payloads are optional. */
bool noise_write(noise_hs *hs, const uint8_t *payload, size_t plen, uint8_t *out, size_t cap, size_t *outlen);
bool noise_read(noise_hs *hs, const uint8_t *in, size_t len, uint8_t *payload, size_t cap, size_t *plen);
bool noise_done(const noise_hs *hs);
bool noise_my_turn(const noise_hs *hs);
/* After message 3: transport ciphers and the handshake hash; wipes the handshake state. */
bool noise_split(noise_hs *hs, noise_cipher *send, noise_cipher *recv, uint8_t hash[32]);
void noise_wipe_hs(noise_hs *hs);

/* Transport: ct = pt + 16-byte tag; nonce = counter. ad may be NULL. */
bool noise_encrypt(noise_cipher *c, const uint8_t *ad, size_t adlen, const uint8_t *pt, size_t len, uint8_t *ct);
bool noise_decrypt(noise_cipher *c, const uint8_t *ad, size_t adlen, const uint8_t *ct, size_t len, uint8_t *pt);

/* HKDF-SHA256 as Noise defines it (2 or 3 outputs); also used for the long-term pairing secret. */
void noise_hkdf(const uint8_t ck[32], const uint8_t *ikm, size_t ikmlen, int nout, uint8_t o1[32], uint8_t o2[32],
                uint8_t o3[32]);

#endif
