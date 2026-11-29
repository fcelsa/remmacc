/*
 * Known-answer tests for shared/noise.c and the platform backend, run by the Windows self-tests
 * and by the Mac server's `remmaccd selftest`:
 *   - X25519: RFC 7748 section 6.1 (Alice, Bob, shared secret);
 *   - Noise_XXpsk3_25519_AESGCM_SHA256: the cacophony vector (3 handshake messages, handshake
 *     hash, 3 transport messages), with the same keys, prologue and PSK;
 *   - negative cases: a flipped bit, a wrong PSK, a refused initiator key.
 * Returns the number of failures; each one is reported through `fail`.
 */
#include "noise.h"
#include <stdio.h>
#include <string.h>

static int g_bad;
static void (*g_report)(const char *msg);

static void check(bool ok, const char *what)
{
    if (!ok) {
        g_bad++;
        if (g_report) g_report(what);
    }
}

static size_t unhex(const char *h, uint8_t *out, size_t cap)
{
    size_t n = 0;
    while (h[0] && h[1] && n < cap) {
        unsigned v = 0;
        for (int i = 0; i < 2; i++) {
            char c = h[i];
            v = v * 16 + (unsigned)(c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c - 'A' + 10);
        }
        out[n++] = (uint8_t)v;
        h += 2;
    }
    return n;
}

static void test_x25519(void)
{
    uint8_t a[32], ap[32], b[32], bp[32], want[32], got[32], pub[32];
    unhex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a", a, 32);
    unhex("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a", ap, 32);
    unhex("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb", b, 32);
    unhex("de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f", bp, 32);
    unhex("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742", want, 32);
    check(nc_x25519_pub(a, pub) && !memcmp(pub, ap, 32), "X25519 RFC 7748: Alice's public key");
    check(nc_x25519_pub(b, pub) && !memcmp(pub, bp, 32), "X25519 RFC 7748: Bob's public key");
    check(nc_x25519(a, bp, got) && !memcmp(got, want, 32), "X25519 RFC 7748: shared secret (Alice)");
    check(nc_x25519(b, ap, got) && !memcmp(got, want, 32), "X25519 RFC 7748: shared secret (Bob)");
}

/* cacophony vectors/cacophony.txt, "Noise_XXpsk3_25519_AESGCM_SHA256" */
static const char k_prologue[] = "4a6f686e2047616c74";
static const char k_psk[] = "54686973206973206d7920417573747269616e20706572737065637469766521";
static const char k_init_static[] = "e61ef9919cde45dd5f82166404bd08e38bceb5dfdfded0a34c8df7ed542214d1";
static const char k_init_eph[] = "893e28b9dc6ca8d611ab664754b8ceb7bac5117349a4439a6b0569da977c464a";
static const char k_resp_static[] = "4a3acbfdb163dec651dfa3194dece676d437029c62a408b4c5ea9114246e4893";
static const char k_resp_eph[] = "bbdb4cdbd309f1a1f2e1456967fe288cadd6f712d65dc7b7793d5e63da6b375b";
static const char k_hash[] = "033c8317037cb66a83308d5ae57ebbbea254e7ef2267f296c40baa4beaae4fcc";
static const char *const k_msgs[6][2] = {
    { "4c756477696720766f6e204d69736573",
      "ca35def5ae56cec33dc2036731ab14896bc4c75dbb07a61f879f8e3afa4c7944ad6766e442bec99c94ff573cd5316da008cbcc1ebcf47fbe43991ed633bcbb75" },
    { "4d757272617920526f746862617264",
      "95ebc60d2b1fa672c1f46a8aa265ef51bfe38e7ccb39ec5be34069f14480884336a2439b0bafb5e97fee2c19b6f9f741125f810ad98e7e9659c48ca3e19652d316d1121073a281e0402b7bc1acb476caa1e7308faad7f75337b30f12435c98303cac63cac1d69ac11f2e1971e138ac" },
    { "462e20412e20486179656b",
      "2504a7905dbd6a56820581eb314085df196fda55aa5e77745d61c0b526355733d5ee67b9a4f345be7dc7c6583d3807626eb0f42c69388955ff0c9f35b03951129db18848a76f6a4d270022" },
    { "4361726c204d656e676572", "b20ca762013411bc55d65fc7137a2e719d432cd549cb037f5e9c84" },
    { "4a65616e2d426170746973746520536179", "6b10e774950e93bc7cc50f225a105e656eb418310c00c374a81c1452b48cb12000" },
    { "457567656e2042f6686d20766f6e2042617765726b", "6d617e8fd817a630755b8dffdee52ad3c39964bdca895a56847fd5f1edb49d14f555cc314b" },
};

typedef struct pair { noise_hs i, r; uint8_t psk[32]; bool refuse; } pair;

static bool resp_psk(void *ctx, const uint8_t rs[32], uint8_t psk[32])
{
    pair *p = ctx;
    (void)rs;
    if (p->refuse) return false;
    memcpy(psk, p->psk, 32);
    return true;
}

/* Sets up both sides with the vector's keys; resp_psk_wrong flips a PSK bit on the responder. */
static void setup(pair *p, bool resp_psk_wrong)
{
    uint8_t pro[16], s[32], e[32];
    size_t pl = unhex(k_prologue, pro, sizeof pro);
    memset(p, 0, sizeof *p);
    unhex(k_init_static, s, 32);
    check(noise_init(&p->i, true, pro, pl, s), "noise_init (initiator)");
    unhex(k_init_eph, e, 32);
    noise_set_ephemeral(&p->i, e);
    unhex(k_psk, p->psk, 32);
    noise_set_psk(&p->i, p->psk);
    unhex(k_resp_static, s, 32);
    check(noise_init(&p->r, false, pro, pl, s), "noise_init (responder)");
    unhex(k_resp_eph, e, 32);
    noise_set_ephemeral(&p->r, e);
    if (resp_psk_wrong) p->psk[0] ^= 1;
    noise_set_psk_fn(&p->r, resp_psk, p);
}

static void test_vector(void)
{
    pair p;
    uint8_t buf[512], want[512], pl[256], got[256], hi[32], hr[32], hw[32], ipub[32], s[32];
    size_t n, wn, gn;
    noise_cipher is, ir, rs, rr;
    char what[96];
    setup(&p, false);
    for (int m = 0; m < 3; m++) {
        noise_hs *w = m == 1 ? &p.r : &p.i, *rd = m == 1 ? &p.i : &p.r;
        size_t plen = unhex(k_msgs[m][0], pl, sizeof pl);
        wn = unhex(k_msgs[m][1], want, sizeof want);
        snprintf(what, sizeof what, "Noise vector: handshake message %d", m + 1);
        check(noise_write(w, pl, plen, buf, sizeof buf, &n) && n == wn && !memcmp(buf, want, n), what);
        snprintf(what, sizeof what, "Noise vector: reading handshake message %d", m + 1);
        check(noise_read(rd, buf, n, got, sizeof got, &gn) && gn == plen && !memcmp(got, pl, plen), what);
    }
    unhex(k_init_static, s, 32);
    nc_x25519_pub(s, ipub);
    check(!memcmp(p.r.rs, ipub, 32), "Noise vector: the responder learned the initiator's static key");
    check(noise_split(&p.i, &is, &ir, hi) && noise_split(&p.r, &rs, &rr, hr), "Noise vector: split");
    unhex(k_hash, hw, 32);
    check(!memcmp(hi, hw, 32) && !memcmp(hr, hw, 32), "Noise vector: handshake hash");
    for (int m = 3; m < 6; m++) {
        bool from_i = m % 2 == 0;     /* the vectors keep alternating senders after the handshake */
        size_t plen = unhex(k_msgs[m][0], pl, sizeof pl);
        wn = unhex(k_msgs[m][1], want, sizeof want);
        snprintf(what, sizeof what, "Noise vector: transport message %d", m - 2);
        check(noise_encrypt(from_i ? &is : &rs, NULL, 0, pl, plen, buf) && plen + 16 == wn && !memcmp(buf, want, wn), what);
        check(noise_decrypt(from_i ? &rr : &ir, NULL, 0, buf, wn, got) && !memcmp(got, pl, plen), what);
    }
    /* a flipped bit in a transport message must fail, and must not advance the nonce */
    {
        size_t plen = unhex(k_msgs[3][0], pl, sizeof pl);
        check(noise_encrypt(&is, NULL, 0, pl, plen, buf), "Noise: encrypt for the tamper test");
        buf[3] ^= 0x10;
        check(!noise_decrypt(&rr, NULL, 0, buf, plen + 16, got), "Noise: a tampered transport message is refused");
    }
}

static void test_negative(void)
{
    pair p;
    uint8_t buf[512], got[256];
    size_t n, gn;
    /* wrong PSK on the responder: message 3 must not authenticate */
    setup(&p, true);
    check(noise_write(&p.i, NULL, 0, buf, sizeof buf, &n) && noise_read(&p.r, buf, n, got, sizeof got, &gn) &&
          noise_write(&p.r, NULL, 0, buf, sizeof buf, &n) && noise_read(&p.i, buf, n, got, sizeof got, &gn) &&
          noise_write(&p.i, NULL, 0, buf, sizeof buf, &n), "Noise: messages 1-3 with a wrong PSK are produced");
    check(!noise_read(&p.r, buf, n, got, sizeof got, &gn) && !noise_done(&p.r), "Noise: a wrong PSK is refused");
    /* the responder refuses the initiator's static key */
    setup(&p, false);
    p.refuse = true;
    noise_write(&p.i, NULL, 0, buf, sizeof buf, &n);
    noise_read(&p.r, buf, n, got, sizeof got, &gn);
    noise_write(&p.r, NULL, 0, buf, sizeof buf, &n);
    noise_read(&p.i, buf, n, got, sizeof got, &gn);
    noise_write(&p.i, NULL, 0, buf, sizeof buf, &n);
    check(!noise_read(&p.r, buf, n, got, sizeof got, &gn), "Noise: an unknown initiator key is refused");
    /* a flipped bit in message 2 */
    setup(&p, false);
    noise_write(&p.i, NULL, 0, buf, sizeof buf, &n);
    noise_read(&p.r, buf, n, got, sizeof got, &gn);
    noise_write(&p.r, NULL, 0, buf, sizeof buf, &n);
    buf[40] ^= 1;
    check(!noise_read(&p.i, buf, n, got, sizeof got, &gn), "Noise: a tampered handshake message is refused");
}

int noise_selftest(void (*report)(const char *msg))
{
    g_bad = 0;
    g_report = report;
    test_x25519();
    test_vector();
    test_negative();
    return g_bad;
}
