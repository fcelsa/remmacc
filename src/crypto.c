#include "crypto.h"
#include <bcrypt.h>

#ifndef NT_SUCCESS
#define NT_SUCCESS(s) (((NTSTATUS)(s)) >= 0)
#endif

bool crypto_random(void *buf, size_t n)
{
    if (n > 0xFFFFFFFFu) return false;
    return NT_SUCCESS(BCryptGenRandom(NULL, buf, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

bool crypto_md5(const void *data, size_t n, u8 out[16])
{
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE h = NULL;
    bool ok = false;

    if (n > 0xFFFFFFFFu) return false;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_MD5_ALGORITHM, NULL, 0))) return false;
    if (NT_SUCCESS(BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0)) &&
        NT_SUCCESS(BCryptHashData(h, (PUCHAR)data, (ULONG)n, 0)) &&
        NT_SUCCESS(BCryptFinishHash(h, out, 16, 0)))
        ok = true;
    if (h) BCryptDestroyHash(h);
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

static bool sym_ecb(LPCWSTR algname, const u8 *key, ULONG keylen, ULONG block, const u8 *in,
                    u8 *out, size_t n, bool decrypt)
{
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_KEY_HANDLE k = NULL;
    ULONG got = 0;
    bool ok = false;

    if (n == 0 || n % block || n > 0xFFFFFFFFu) return false;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, algname, NULL, 0))) return false;
    if (NT_SUCCESS(BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB,
                                     sizeof(BCRYPT_CHAIN_MODE_ECB), 0)) &&
        NT_SUCCESS(BCryptGenerateSymmetricKey(alg, &k, NULL, 0, (PUCHAR)key, keylen, 0)) &&
        NT_SUCCESS(decrypt
                       ? BCryptDecrypt(k, (PUCHAR)in, (ULONG)n, NULL, NULL, 0, out, (ULONG)n, &got, 0)
                       : BCryptEncrypt(k, (PUCHAR)in, (ULONG)n, NULL, NULL, 0, out, (ULONG)n, &got, 0)) &&
        got == n)
        ok = true;
    if (k) BCryptDestroyKey(k);
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

bool crypto_aes128_ecb_encrypt(const u8 key[16], const u8 *in, u8 *out, size_t n)
{
    return sym_ecb(BCRYPT_AES_ALGORITHM, key, 16, 16, in, out, n, false);
}

bool crypto_aes128_ecb_decrypt(const u8 key[16], const u8 *in, u8 *out, size_t n)
{
    return sym_ecb(BCRYPT_AES_ALGORITHM, key, 16, 16, in, out, n, true);
}

/* ---------- AES-128-CBC with a persistent chain ---------- */

bool aes_cbc_init(aes_cbc *a, const u8 key[16], const u8 iv[16])
{
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_KEY_HANDLE k = NULL;
    memset(a, 0, sizeof *a);
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, NULL, 0))) return false;
    if (!NT_SUCCESS(BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_CBC,
                                      sizeof(BCRYPT_CHAIN_MODE_CBC), 0)) ||
        !NT_SUCCESS(BCryptGenerateSymmetricKey(alg, &k, NULL, 0, (PUCHAR)key, 16, 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    a->alg = alg;
    a->key = k;
    memcpy(a->iv, iv, 16);
    return true;
}

bool aes_cbc_encrypt(aes_cbc *a, u8 *buf, size_t n)
{
    u8 iv[16];
    ULONG got = 0;
    bool ok;
    if (!a->key || n == 0 || n % 16 || n > 0xFFFFFFFFu) return false;
    memcpy(iv, a->iv, 16);   /* CNG may modify the IV buffer: the chain is managed here */
    ok = NT_SUCCESS(BCryptEncrypt((BCRYPT_KEY_HANDLE)a->key, buf, (ULONG)n, NULL, iv, 16, buf, (ULONG)n, &got, 0)) &&
         got == n;
    if (ok) memcpy(a->iv, buf + n - 16, 16);
    return ok;
}

bool aes_cbc_decrypt(aes_cbc *a, u8 *buf, size_t n)
{
    u8 iv[16], next[16];
    ULONG got = 0;
    bool ok;
    if (!a->key || n == 0 || n % 16 || n > 0xFFFFFFFFu) return false;
    memcpy(iv, a->iv, 16);
    memcpy(next, buf + n - 16, 16);
    ok = NT_SUCCESS(BCryptDecrypt((BCRYPT_KEY_HANDLE)a->key, buf, (ULONG)n, NULL, iv, 16, buf, (ULONG)n, &got, 0)) &&
         got == n;
    if (ok) memcpy(a->iv, next, 16);
    return ok;
}

void aes_cbc_free(aes_cbc *a)
{
    if (a->key) BCryptDestroyKey((BCRYPT_KEY_HANDLE)a->key);
    if (a->alg) BCryptCloseAlgorithmProvider((BCRYPT_ALG_HANDLE)a->alg, 0);
    secure_zero(a, sizeof *a);
}

/* ---------- reusable SHA-1 ---------- */

bool sha1_init(sha1_ctx *s)
{
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE h = NULL;
    memset(s, 0, sizeof *s);
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, NULL, BCRYPT_HASH_REUSABLE_FLAG)))
        return false;
    if (!NT_SUCCESS(BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, BCRYPT_HASH_REUSABLE_FLAG))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    s->alg = alg;
    s->h = h;
    return true;
}

bool sha1_2(sha1_ctx *s, const void *a, size_t na, const void *b, size_t nb, u8 out[20])
{
    if (!s->h || na > 0xFFFFFFFFu || nb > 0xFFFFFFFFu) return false;
    return NT_SUCCESS(BCryptHashData((BCRYPT_HASH_HANDLE)s->h, (PUCHAR)a, (ULONG)na, 0)) &&
           NT_SUCCESS(BCryptHashData((BCRYPT_HASH_HANDLE)s->h, (PUCHAR)b, (ULONG)nb, 0)) &&
           NT_SUCCESS(BCryptFinishHash((BCRYPT_HASH_HANDLE)s->h, out, 20, 0));
}

void sha1_free(sha1_ctx *s)
{
    if (s->h) BCryptDestroyHash((BCRYPT_HASH_HANDLE)s->h);
    if (s->alg) BCryptCloseAlgorithmProvider((BCRYPT_ALG_HANDLE)s->alg, 0);
    memset(s, 0, sizeof *s);
}

bool crypto_equal(const void *a, const void *b, size_t n)
{
    const volatile u8 *x = a, *y = b;
    u8 d = 0;
    for (size_t i = 0; i < n; i++) d |= (u8)(x[i] ^ y[i]);
    return d == 0;
}

bool crypto_dh(const u8 *prime, const u8 *generator, size_t L, const u8 *peer_pub, u8 *our_pub,
               u8 *secret)
{
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_KEY_HANDLE priv = NULL, peer = NULL;
    BCRYPT_SECRET_HANDLE sec = NULL;
    u8 *blob = NULL, *raw = NULL;
    size_t blobsz;
    ULONG got = 0;
    bool ok = false;

    /* CNG supports 512..4096 bit groups in 64-bit steps. */
    if (L < 64 || L > 512 || (L % 8)) return false;
    blobsz = sizeof(BCRYPT_DH_KEY_BLOB) + 3 * L;
    blob = calloc(1, blobsz);
    raw = calloc(1, L);
    if (!blob || !raw) goto out;

    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_DH_ALGORITHM, NULL, 0))) goto out;
    if (!NT_SUCCESS(BCryptGenerateKeyPair(alg, &priv, (ULONG)(L * 8), 0))) goto out;

    {   /* custom group parameters */
        BCRYPT_DH_PARAMETER_HEADER *ph = (BCRYPT_DH_PARAMETER_HEADER *)blob;
        ph->cbLength = (ULONG)(sizeof *ph + 2 * L);
        ph->dwMagic = BCRYPT_DH_PARAMETERS_MAGIC;
        ph->cbKeyLength = (ULONG)L;
        memcpy(blob + sizeof *ph, prime, L);
        memcpy(blob + sizeof *ph + L, generator, L);
        if (!NT_SUCCESS(BCryptSetProperty(priv, BCRYPT_DH_PARAMETERS, blob, ph->cbLength, 0)))
            goto out;
    }
    if (!NT_SUCCESS(BCryptFinalizeKeyPair(priv, 0))) goto out;

    {   /* export our public value */
        BCRYPT_DH_KEY_BLOB *kb = (BCRYPT_DH_KEY_BLOB *)blob;
        memset(blob, 0, blobsz);
        if (!NT_SUCCESS(BCryptExportKey(priv, NULL, BCRYPT_DH_PUBLIC_BLOB, blob, (ULONG)blobsz,
                                        &got, 0)))
            goto out;
        if (got != blobsz || kb->dwMagic != BCRYPT_DH_PUBLIC_MAGIC || kb->cbKey != L) goto out;
        memcpy(our_pub, blob + sizeof *kb + 2 * L, L);
    }

    {   /* import peer public value */
        BCRYPT_DH_KEY_BLOB *kb = (BCRYPT_DH_KEY_BLOB *)blob;
        kb->dwMagic = BCRYPT_DH_PUBLIC_MAGIC;
        kb->cbKey = (ULONG)L;
        memcpy(blob + sizeof *kb, prime, L);
        memcpy(blob + sizeof *kb + L, generator, L);
        memcpy(blob + sizeof *kb + 2 * L, peer_pub, L);
        if (!NT_SUCCESS(BCryptImportKeyPair(alg, NULL, BCRYPT_DH_PUBLIC_BLOB, &peer, blob,
                                            (ULONG)blobsz, 0)))
            goto out;
    }

    if (!NT_SUCCESS(BCryptSecretAgreement(priv, peer, &sec, 0))) goto out;
    got = 0;
    /* RAW_SECRET is returned little-endian. */
    if (!NT_SUCCESS(BCryptDeriveKey(sec, BCRYPT_KDF_RAW_SECRET, NULL, raw, (ULONG)L, &got, 0)))
        goto out;
    if (got == 0 || got > L) goto out;
    memset(secret, 0, L);
    for (ULONG i = 0; i < got; i++) secret[L - 1 - i] = raw[i];
    ok = true;

out:
    if (sec) BCryptDestroySecret(sec);
    if (peer) BCryptDestroyKey(peer);
    if (priv) BCryptDestroyKey(priv);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    if (raw) { secure_zero(raw, L); free(raw); }
    if (blob) { secure_zero(blob, blobsz); free(blob); }
    return ok;
}
