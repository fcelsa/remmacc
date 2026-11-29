/* RFB security types used against macOS. */
#include "rfb_internal.h"
#include "crypto.h"

/*
 * Type 30 - "Mac OS X authentication" (Apple Diffie-Hellman).
 *   server: u16 generator | u16 keylen L | prime[L] | server_pub[L]
 *   client: AES128-ECB(MD5(shared_secret), creds[128]) | client_pub[L]
 *   creds:  username (UTF-8, NUL) at 0, password (UTF-8, NUL) at 64, rest random.
 * macOS 26 uses the RFC 5054 4096-bit group with g = 5 (L = 512).
 */
bool rfb_auth_ard(rfb_client *c)
{
    u8 hdr[4], *mem = NULL, *prime, *peer, *gen, *ourpub, *secret, *msg;
    u8 key[16], creds[128];
    size_t L, ulen, plen;
    u16 g;
    bool ok = false;

    if (!rfb_read(c, hdr, 4)) return false;
    g = rd16(hdr);
    L = rd16(hdr + 2);
    LOG("ARD auth: generator=%u keylen=%zu", g, L);
    if (L < 64 || L > 512 || (L % 8))
        return rfb_fail(c, "Lunghezza chiave Diffie-Hellman non supportata (%zu byte)", L);
    if (g < 2) return rfb_fail(c, "Generatore Diffie-Hellman non valido");

    ulen = strlen(c->cfg.user);
    plen = strlen(c->cfg.pass);
    if (ulen == 0) return rfb_fail(c, "Nome utente richiesto per l'autenticazione macOS");
    if (ulen > 63 || plen > 63) return rfb_fail(c, "Nome utente o password troppo lunghi (max 63 byte)");

    /* prime | peer | gen | ourpub | secret | msg(128+L) */
    mem = calloc(1, 6 * L + 128);
    if (!mem) return rfb_fail(c, "Memoria insufficiente");
    prime = mem; peer = prime + L; gen = peer + L; ourpub = gen + L; secret = ourpub + L;
    msg = secret + L;

    if (!rfb_read(c, prime, L) || !rfb_read(c, peer, L)) goto out;
    gen[L - 2] = (u8)(g >> 8);
    gen[L - 1] = (u8)g;

    /* Sanity: the prime must be odd and the peer value must lie in [2, p-2]. */
    if (!(prime[L - 1] & 1) || !(prime[0] & 0x80)) { rfb_fail(c, "Gruppo DH del server non valido"); goto out; }
    {
        bool gt1 = peer[L - 1] > 1;
        int cmp;
        for (size_t i = 0; i < L - 1 && !gt1; i++) gt1 = peer[i] != 0;
        prime[L - 1] ^= 1;               /* prime - 1 (prime is odd) */
        cmp = memcmp(peer, prime, L);
        prime[L - 1] ^= 1;
        if (!gt1 || cmp >= 0) { rfb_fail(c, "Chiave pubblica DH del server non valida"); goto out; }
    }

    if (!crypto_dh(prime, gen, L, peer, ourpub, secret)) {
        rfb_fail(c, "Scambio Diffie-Hellman fallito (CNG)");
        goto out;
    }
    if (!crypto_md5(secret, L, key)) { rfb_fail(c, "MD5 fallito"); goto out; }
    /* The same key later unwraps the Apple session key (encoding 1103). */
    memcpy(c->wrap_key, key, 16);
    c->have_wrap_key = true;

    if (!crypto_random(creds, sizeof creds)) { rfb_fail(c, "Generatore casuale non disponibile"); goto out; }
    memcpy(creds, c->cfg.user, ulen);
    creds[ulen] = 0;
    memcpy(creds + 64, c->cfg.pass, plen);
    creds[64 + plen] = 0;

    if (!crypto_aes128_ecb_encrypt(key, creds, msg, sizeof creds)) { rfb_fail(c, "AES fallito"); goto out; }
    memcpy(msg + 128, ourpub, L);
    ok = rfb_write(c, msg, 128 + L);

out:
    secure_zero(key, sizeof key);
    secure_zero(creds, sizeof creds);
    if (mem) { secure_zero(mem, 6 * L + 128); free(mem); }
    secure_zero(c->cfg.pass, sizeof c->cfg.pass);
    return ok;
}
