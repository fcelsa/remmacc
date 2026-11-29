/* Noise_XXpsk3_25519_AESGCM_SHA256: see noise.h. Follows the specification's pseudocode closely. */
#include "noise.h"
#include <string.h>

static const char k_name[] = "Noise_XXpsk3_25519_AESGCM_SHA256";

/* ---------- HMAC / HKDF (SHA-256, block 64) ---------- */

static void hmac(const uint8_t key[32], const uint8_t *msg, size_t len, uint8_t out[32])
{
    uint8_t pad[64], inner[32];
    memset(pad, 0, sizeof pad);
    memcpy(pad, key, 32);
    for (int i = 0; i < 64; i++) pad[i] ^= 0x36;
    nc_sha256(pad, 64, msg, len, inner);
    for (int i = 0; i < 64; i++) pad[i] ^= 0x36 ^ 0x5c;
    nc_sha256(pad, 64, inner, 32, out);
    nc_wipe(pad, sizeof pad);
    nc_wipe(inner, sizeof inner);
}

void noise_hkdf(const uint8_t ck[32], const uint8_t *ikm, size_t ikmlen, int nout, uint8_t o1[32], uint8_t o2[32],
                uint8_t o3[32])
{
    uint8_t tk[32], buf[33], a[32], b[32];
    hmac(ck, ikm, ikmlen, tk);
    buf[0] = 1;
    hmac(tk, buf, 1, a);
    memcpy(buf, a, 32);
    buf[32] = 2;
    hmac(tk, buf, 33, b);
    if (nout == 3) {
        memcpy(buf, b, 32);
        buf[32] = 3;
        hmac(tk, buf, 33, o3);
    }
    memcpy(o1, a, 32);
    memcpy(o2, b, 32);
    nc_wipe(tk, sizeof tk);
    nc_wipe(buf, sizeof buf);
    nc_wipe(a, sizeof a);
    nc_wipe(b, sizeof b);
}

/* ---------- CipherState ---------- */

static void nonce_of(uint64_t n, uint8_t nonce[12])
{
    memset(nonce, 0, 4);
    for (int i = 0; i < 8; i++) nonce[4 + i] = (uint8_t)(n >> (56 - 8 * i));
}

static void cipher_init(noise_cipher *c, const uint8_t k[32])
{
    memcpy(c->k, k, 32);
    c->has_k = true;
    c->n = 0;
}

static bool encrypt_ad(noise_cipher *c, const uint8_t *ad, size_t adlen, const uint8_t *pt, size_t len, uint8_t *ct)
{
    uint8_t nonce[12];
    if (!c->has_k) { memmove(ct, pt, len); return true; }
    if (c->n == UINT64_MAX) return false;            /* the spec reserves 2^64-1 */
    nonce_of(c->n, nonce);
    if (!nc_aesgcm_seal(c->k, nonce, ad, adlen, pt, len, ct)) return false;
    c->n++;
    return true;
}

static bool decrypt_ad(noise_cipher *c, const uint8_t *ad, size_t adlen, const uint8_t *ct, size_t len, uint8_t *pt)
{
    uint8_t nonce[12];
    if (!c->has_k) { memmove(pt, ct, len); return true; }
    if (len < NOISE_TAG || c->n == UINT64_MAX) return false;
    nonce_of(c->n, nonce);
    if (!nc_aesgcm_open(c->k, nonce, ad, adlen, ct, len, pt)) return false;
    c->n++;
    return true;
}

bool noise_encrypt(noise_cipher *c, const uint8_t *ad, size_t adlen, const uint8_t *pt, size_t len, uint8_t *ct)
{
    if (!c->has_k || len > NOISE_MAX_MSG - NOISE_TAG) return false;
    return encrypt_ad(c, ad, adlen, pt, len, ct);
}

bool noise_decrypt(noise_cipher *c, const uint8_t *ad, size_t adlen, const uint8_t *ct, size_t len, uint8_t *pt)
{
    if (!c->has_k || len > NOISE_MAX_MSG) return false;
    return decrypt_ad(c, ad, adlen, ct, len, pt);
}

/* ---------- SymmetricState ---------- */

static void mix_hash(noise_hs *hs, const uint8_t *data, size_t len)
{
    nc_sha256(hs->h, 32, data, len, hs->h);
}

static void mix_key(noise_hs *hs, const uint8_t *ikm, size_t len)
{
    uint8_t tk[32];
    noise_hkdf(hs->ck, ikm, len, 2, hs->ck, tk, NULL);
    cipher_init(&hs->cs, tk);
    nc_wipe(tk, sizeof tk);
}

static void mix_key_and_hash(noise_hs *hs, const uint8_t *ikm, size_t len)
{
    uint8_t th[32], tk[32];
    noise_hkdf(hs->ck, ikm, len, 3, hs->ck, th, tk);
    mix_hash(hs, th, 32);
    cipher_init(&hs->cs, tk);
    nc_wipe(th, sizeof th);
    nc_wipe(tk, sizeof tk);
}

static bool encrypt_and_hash(noise_hs *hs, const uint8_t *pt, size_t len, uint8_t *out)
{
    uint8_t ad[32];
    size_t n = len + (hs->cs.has_k ? NOISE_TAG : 0);
    memcpy(ad, hs->h, 32);
    if (!encrypt_ad(&hs->cs, ad, 32, pt, len, out)) return false;
    mix_hash(hs, out, n);
    return true;
}

static bool decrypt_and_hash(noise_hs *hs, const uint8_t *in, size_t len, uint8_t *out)
{
    uint8_t ad[32];
    if (hs->cs.has_k && len < NOISE_TAG) return false;
    memcpy(ad, hs->h, 32);
    if (!decrypt_ad(&hs->cs, ad, 32, in, len, out)) return false;
    mix_hash(hs, in, len);
    return true;
}

static bool dh(const uint8_t priv[32], const uint8_t pub[32], noise_hs *hs)
{
    uint8_t out[32];
    if (!nc_x25519(priv, pub, out)) return false;
    mix_key(hs, out, 32);
    nc_wipe(out, sizeof out);
    return true;
}

/* ---------- HandshakeState ---------- */

bool noise_init(noise_hs *hs, bool initiator, const uint8_t *prologue, size_t plen, const uint8_t s_priv[32])
{
    memset(hs, 0, sizeof *hs);
    hs->initiator = initiator;
    /* InitializeSymmetric: a name of at most HASHLEN bytes is used as is, zero-padded (ours is exactly 32). */
    if (sizeof k_name - 1 <= 32) memcpy(hs->h, k_name, sizeof k_name - 1);
    else nc_sha256((const uint8_t *)k_name, sizeof k_name - 1, NULL, 0, hs->h);
    memcpy(hs->ck, hs->h, 32);
    mix_hash(hs, prologue, plen);
    memcpy(hs->s_priv, s_priv, 32);
    return nc_x25519_pub(hs->s_priv, hs->s_pub);
}

void noise_set_psk(noise_hs *hs, const uint8_t psk[32])
{
    memcpy(hs->psk, psk, 32);
    hs->has_psk = true;
}

void noise_set_psk_fn(noise_hs *hs, noise_psk_fn fn, void *ctx)
{
    hs->psk_fn = fn;
    hs->psk_ctx = ctx;
}

void noise_set_ephemeral(noise_hs *hs, const uint8_t e_priv[32])
{
    memcpy(hs->e_priv, e_priv, 32);
    hs->fixed_e = true;
}

bool noise_done(const noise_hs *hs) { return hs->step == 3 && !hs->failed; }

bool noise_my_turn(const noise_hs *hs) { return hs->initiator ? hs->step != 1 : hs->step == 1; }

static bool new_ephemeral(noise_hs *hs)
{
    if (!hs->fixed_e && !nc_random(hs->e_priv, 32)) return false;
    return nc_x25519_pub(hs->e_priv, hs->e_pub);
}

/* "e" in a PSK handshake: MixHash, then MixKey with the same public key. */
static void token_e_mix(noise_hs *hs, const uint8_t pub[32])
{
    mix_hash(hs, pub, 32);
    mix_key(hs, pub, 32);
}

static bool fail(noise_hs *hs)
{
    hs->failed = true;
    return false;
}

bool noise_write(noise_hs *hs, const uint8_t *payload, size_t plen, uint8_t *out, size_t cap, size_t *outlen)
{
    size_t n = 0, need;
    if (hs->failed || hs->step >= 3 || !noise_my_turn(hs)) return fail(hs);
    need = (hs->step == 0 ? 32 : hs->step == 1 ? 32 + 48 : 48) + plen + NOISE_TAG;
    if (need > cap || need > NOISE_MAX_MSG) return fail(hs);
    switch (hs->step) {
    case 0:     /* initiator: e */
        if (!new_ephemeral(hs)) return fail(hs);
        memcpy(out, hs->e_pub, 32);
        n = 32;
        token_e_mix(hs, hs->e_pub);
        break;
    case 1:     /* responder: e, ee, s, es */
        if (!new_ephemeral(hs)) return fail(hs);
        memcpy(out, hs->e_pub, 32);
        n = 32;
        token_e_mix(hs, hs->e_pub);
        if (!dh(hs->e_priv, hs->re, hs)) return fail(hs);
        if (!encrypt_and_hash(hs, hs->s_pub, 32, out + n)) return fail(hs);
        n += 48;
        if (!dh(hs->s_priv, hs->re, hs)) return fail(hs);
        break;
    case 2:     /* initiator: s, se, psk */
        if (!hs->has_psk) return fail(hs);
        if (!encrypt_and_hash(hs, hs->s_pub, 32, out)) return fail(hs);
        n = 48;
        if (!dh(hs->s_priv, hs->re, hs)) return fail(hs);
        mix_key_and_hash(hs, hs->psk, 32);
        break;
    }
    if (!encrypt_and_hash(hs, payload, plen, out + n)) return fail(hs);
    n += plen + NOISE_TAG;
    *outlen = n;
    hs->step++;
    return true;
}

bool noise_read(noise_hs *hs, const uint8_t *in, size_t len, uint8_t *payload, size_t cap, size_t *plen)
{
    size_t n = 0, min;
    if (hs->failed || hs->step >= 3 || noise_my_turn(hs) || len > NOISE_MAX_MSG) return fail(hs);
    min = (hs->step == 0 ? 32 : hs->step == 1 ? 32 + 48 : 48) + NOISE_TAG;
    if (len < min || len - min > cap) return fail(hs);
    switch (hs->step) {
    case 0:     /* responder reads e */
        memcpy(hs->re, in, 32);
        n = 32;
        token_e_mix(hs, hs->re);
        break;
    case 1:     /* initiator reads e, ee, s, es */
        memcpy(hs->re, in, 32);
        n = 32;
        token_e_mix(hs, hs->re);
        if (!dh(hs->e_priv, hs->re, hs)) return fail(hs);
        if (!decrypt_and_hash(hs, in + n, 48, hs->rs)) return fail(hs);
        n += 48;
        if (!dh(hs->e_priv, hs->rs, hs)) return fail(hs);
        break;
    case 2:     /* responder reads s, se, psk */
        if (!decrypt_and_hash(hs, in, 48, hs->rs)) return fail(hs);
        n = 48;
        if (!dh(hs->e_priv, hs->rs, hs)) return fail(hs);
        if (!hs->has_psk) {
            if (!hs->psk_fn || !hs->psk_fn(hs->psk_ctx, hs->rs, hs->psk)) return fail(hs);
            hs->has_psk = true;
        }
        mix_key_and_hash(hs, hs->psk, 32);
        break;
    }
    if (!decrypt_and_hash(hs, in + n, len - n, payload)) return fail(hs);
    *plen = len - n - NOISE_TAG;
    hs->step++;
    return true;
}

bool noise_split(noise_hs *hs, noise_cipher *send, noise_cipher *recv, uint8_t hash[32])
{
    uint8_t k1[32], k2[32];
    if (!noise_done(hs)) return false;
    noise_hkdf(hs->ck, NULL, 0, 2, k1, k2, NULL);
    cipher_init(hs->initiator ? send : recv, k1);
    cipher_init(hs->initiator ? recv : send, k2);
    if (hash) memcpy(hash, hs->h, 32);
    nc_wipe(k1, sizeof k1);
    nc_wipe(k2, sizeof k2);
    noise_wipe_hs(hs);
    return true;
}

void noise_wipe_hs(noise_hs *hs)
{
    bool initiator = hs->initiator;
    int step = hs->step;
    uint8_t rs[32];
    memcpy(rs, hs->rs, 32);
    nc_wipe(hs, sizeof *hs);
    /* keep what the caller still needs: who we are, how far we got, the peer's static key */
    hs->initiator = initiator;
    hs->step = step;
    memcpy(hs->rs, rs, 32);
}
