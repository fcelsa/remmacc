/*
 * Crypto backend for shared/noise.c on Windows: CNG only.
 *
 * X25519 through BCRYPT_ECDH_ALGORITHM with the curve25519 named curve (Windows 10+). Findings
 * (RFC 7748 vectors, 2026-11-25): keys are in RFC byte order, the private scalar must be clamped
 * before import (otherwise STATUS_INVALID_PARAMETER), and BCRYPT_KDF_RAW_SECRET returns the shared
 * secret byte-reversed.
 */
#include "common.h"
#include "noise.h"
#include <bcrypt.h>

#ifndef BCRYPT_ECDH_ALGORITHM
#define BCRYPT_ECDH_ALGORITHM L"ECDH"
#endif
#ifndef BCRYPT_ECC_CURVE_NAME
#define BCRYPT_ECC_CURVE_NAME L"ECCCurveName"
#endif
#ifndef BCRYPT_ECC_CURVE_25519
#define BCRYPT_ECC_CURVE_25519 L"curve25519"
#endif
#ifndef BCRYPT_ECDH_PUBLIC_GENERIC_MAGIC
#define BCRYPT_ECDH_PUBLIC_GENERIC_MAGIC 0x504B4345
#define BCRYPT_ECDH_PRIVATE_GENERIC_MAGIC 0x564B4345
#endif
#ifndef BCRYPT_KDF_RAW_SECRET
#define BCRYPT_KDF_RAW_SECRET L"TRUNCATE"
#endif

static BCRYPT_ALG_HANDLE g_ecdh, g_sha, g_aes;
static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static bool g_ok;

static BOOL CALLBACK open_algs(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    g_ok = BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&g_ecdh, BCRYPT_ECDH_ALGORITHM, NULL, 0)) &&
           BCRYPT_SUCCESS(BCryptSetProperty(g_ecdh, BCRYPT_ECC_CURVE_NAME, (PUCHAR)BCRYPT_ECC_CURVE_25519,
                                            sizeof(BCRYPT_ECC_CURVE_25519), 0)) &&
           BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&g_sha, BCRYPT_SHA256_ALGORITHM, NULL, 0)) &&
           BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&g_aes, BCRYPT_AES_ALGORITHM, NULL, 0)) &&
           BCRYPT_SUCCESS(BCryptSetProperty(g_aes, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_GCM,
                                            sizeof(BCRYPT_CHAIN_MODE_GCM), 0));
    return TRUE;
}

static bool ready(void)
{
    InitOnceExecuteOnce(&g_once, open_algs, NULL, NULL);
    return g_ok;
}

void nc_wipe(void *p, size_t n) { SecureZeroMemory(p, n); }

bool nc_random(uint8_t *p, size_t n)
{
    return BCRYPT_SUCCESS(BCryptGenRandom(NULL, p, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

/* Private key handle from a raw 32-byte scalar (clamped as X25519 does anyway). */
static BCRYPT_KEY_HANDLE import_priv(const uint8_t priv[32])
{
    uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB) + 96];
    BCRYPT_ECCKEY_BLOB *h = (BCRYPT_ECCKEY_BLOB *)blob;
    BCRYPT_KEY_HANDLE k = NULL;
    uint8_t *d = blob + sizeof *h + 64;
    memset(blob, 0, sizeof blob);
    h->dwMagic = BCRYPT_ECDH_PRIVATE_GENERIC_MAGIC;
    h->cbKey = 32;
    memcpy(d, priv, 32);
    d[0] &= 248;
    d[31] &= 127;
    d[31] |= 64;
    if (!BCRYPT_SUCCESS(BCryptImportKeyPair(g_ecdh, NULL, BCRYPT_ECCPRIVATE_BLOB, &k, blob, sizeof blob, 0))) k = NULL;
    SecureZeroMemory(blob, sizeof blob);
    return k;
}

bool nc_x25519_pub(const uint8_t priv[32], uint8_t pub[32])
{
    uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB) + 64];
    BCRYPT_KEY_HANDLE k;
    ULONG n = 0;
    bool ok;
    if (!ready() || !(k = import_priv(priv))) return false;
    ok = BCRYPT_SUCCESS(BCryptExportKey(k, NULL, BCRYPT_ECCPUBLIC_BLOB, blob, sizeof blob, &n, 0)) &&
         n >= sizeof(BCRYPT_ECCKEY_BLOB) + 32 && ((BCRYPT_ECCKEY_BLOB *)blob)->cbKey == 32;
    if (ok) memcpy(pub, blob + sizeof(BCRYPT_ECCKEY_BLOB), 32);
    BCryptDestroyKey(k);
    return ok;
}

bool nc_x25519(const uint8_t priv[32], const uint8_t peer[32], uint8_t out[32])
{
    uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB) + 64], sec[32], acc = 0;
    BCRYPT_ECCKEY_BLOB *h = (BCRYPT_ECCKEY_BLOB *)blob;
    BCRYPT_KEY_HANDLE kp = NULL, kr = NULL;
    BCRYPT_SECRET_HANDLE s = NULL;
    ULONG n = 0;
    bool ok = false;
    if (!ready()) return false;
    memset(blob, 0, sizeof blob);
    h->dwMagic = BCRYPT_ECDH_PUBLIC_GENERIC_MAGIC;
    h->cbKey = 32;
    memcpy(blob + sizeof *h, peer, 32);
    if ((kp = import_priv(priv)) &&
        BCRYPT_SUCCESS(BCryptImportKeyPair(g_ecdh, NULL, BCRYPT_ECCPUBLIC_BLOB, &kr, blob, sizeof blob, 0)) &&
        BCRYPT_SUCCESS(BCryptSecretAgreement(kp, kr, &s, 0)) &&
        BCRYPT_SUCCESS(BCryptDeriveKey(s, BCRYPT_KDF_RAW_SECRET, NULL, sec, sizeof sec, &n, 0)) && n == 32) {
        for (int i = 0; i < 32; i++) out[i] = sec[31 - i];      /* CNG returns it reversed */
        for (int i = 0; i < 32; i++) acc |= out[i];
        ok = acc != 0;     /* an all-zero result means a low-order peer key: refuse */
    }
    SecureZeroMemory(sec, sizeof sec);
    if (s) BCryptDestroySecret(s);
    if (kp) BCryptDestroyKey(kp);
    if (kr) BCryptDestroyKey(kr);
    return ok;
}

void nc_sha256(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen, uint8_t out[32])
{
    BCRYPT_HASH_HANDLE h = NULL;
    uint8_t tmp[32];
    if (!ready() || !BCRYPT_SUCCESS(BCryptCreateHash(g_sha, &h, NULL, 0, NULL, 0, 0))) {
        memset(out, 0, 32);     /* never happens on a working system; the handshake then fails */
        return;
    }
    if (alen) BCryptHashData(h, (PUCHAR)a, (ULONG)alen, 0);
    if (b && blen) BCryptHashData(h, (PUCHAR)b, (ULONG)blen, 0);
    BCryptFinishHash(h, tmp, 32, 0);       /* out may alias a or b */
    BCryptDestroyHash(h);
    memcpy(out, tmp, 32);
}

static bool gcm(bool seal, const uint8_t key[32], const uint8_t nonce[12], const uint8_t *ad, size_t adlen,
                const uint8_t *in, size_t len, uint8_t *outp, uint8_t tag[16])
{
    BCRYPT_KEY_HANDLE k = NULL;
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai;
    ULONG n = 0;
    NTSTATUS st;
    if (!ready() || !BCRYPT_SUCCESS(BCryptGenerateSymmetricKey(g_aes, &k, NULL, 0, (PUCHAR)key, 32, 0))) return false;
    BCRYPT_INIT_AUTH_MODE_INFO(ai);
    ai.pbNonce = (PUCHAR)nonce;
    ai.cbNonce = 12;
    ai.pbAuthData = (PUCHAR)ad;
    ai.cbAuthData = (ULONG)adlen;
    ai.pbTag = tag;
    ai.cbTag = 16;
    st = seal ? BCryptEncrypt(k, (PUCHAR)in, (ULONG)len, &ai, NULL, 0, outp, (ULONG)len, &n, 0)
              : BCryptDecrypt(k, (PUCHAR)in, (ULONG)len, &ai, NULL, 0, outp, (ULONG)len, &n, 0);
    BCryptDestroyKey(k);
    return BCRYPT_SUCCESS(st) && n == len;
}

bool nc_aesgcm_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *ad, size_t adlen,
                    const uint8_t *pt, size_t len, uint8_t *ct)
{
    return gcm(true, key, nonce, ad, adlen, pt, len, ct, ct + len);
}

bool nc_aesgcm_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *ad, size_t adlen,
                    const uint8_t *ct, size_t len_with_tag, uint8_t *pt)
{
    uint8_t tag[16];
    size_t len;
    bool ok;
    if (len_with_tag < 16) return false;
    len = len_with_tag - 16;
    memcpy(tag, ct + len, 16);
    ok = gcm(false, key, nonce, ad, adlen, ct, len, pt, tag);
    if (!ok) SecureZeroMemory(pt, len);    /* never hand out unauthenticated plaintext */
    return ok;
}
