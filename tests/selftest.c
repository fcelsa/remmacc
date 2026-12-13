/* Self-tests for the security- and correctness-critical pure modules. */
#include "common.h"
#include "crypto.h"
#include "inflate.h"
#include "net.h"
#include "mvs.h"
#include "clip.h"
#include <wchar.h>
#include <stdio.h>

static int g_fail;

#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); printf("\n"); g_fail++; } } while (0)

static void unhex(const char *h, u8 *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        sscanf(h + 2 * i, "%2x", &v);
        out[i] = (u8)v;
    }
}

static void test_crypto(void)
{
    u8 key[16], pt[16], ct[16], exp[16], md[16];
    unhex("000102030405060708090a0b0c0d0e0f", key, 16);
    unhex("00112233445566778899aabbccddeeff", pt, 16);
    unhex("69c4e0d86a7b0430d8cdb78070b4c55a", exp, 16);
    CHECK(crypto_aes128_ecb_encrypt(key, pt, ct, 16) && !memcmp(ct, exp, 16), "AES-128 FIPS-197 vector");

    unhex("900150983cd24fb0d6963f7d28e17f72", exp, 16);
    CHECK(crypto_md5("abc", 3, md) && !memcmp(md, exp, 16), "MD5(\"abc\")");
}

static void test_cbc_sha1(void)
{
    /* NIST SP 800-38A F.2.1 (two blocks, encrypted in two calls to test chaining) */
    u8 key[16], iv[16], pt[32], exp[32], buf[32], sha[20], expsha[20];
    aes_cbc a;
    unhex("2b7e151628aed2a6abf7158809cf4f3c", key, 16);
    unhex("000102030405060708090a0b0c0d0e0f", iv, 16);
    unhex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51", pt, 32);
    unhex("7649abac8119b246cee98e9b12e9197d5086cb9b507219ee95db113a917678b2", exp, 32);
    memcpy(buf, pt, 32);
    CHECK(aes_cbc_init(&a, key, iv) && aes_cbc_encrypt(&a, buf, 16) && aes_cbc_encrypt(&a, buf + 16, 16) &&
          !memcmp(buf, exp, 32), "AES-128-CBC SP800-38A, chained across calls");
    aes_cbc_free(&a);
    CHECK(aes_cbc_init(&a, key, iv) && aes_cbc_decrypt(&a, buf, 16) && aes_cbc_decrypt(&a, buf + 16, 16) &&
          !memcmp(buf, pt, 32), "AES-128-CBC decrypt, chained across calls");
    aes_cbc_free(&a);
    {
        u8 k2[16], ct[16], back[16];
        CHECK(crypto_aes128_ecb_encrypt(key, pt, ct, 16) && crypto_aes128_ecb_decrypt(key, ct, back, 16) &&
              !memcmp(back, pt, 16), "AES-128-ECB decrypt round trip");
        (void)k2;
    }
    {
        sha1_ctx s;
        unhex("a9993e364706816aba3e25717850c26c9cd0d89d", expsha, 20);
        CHECK(sha1_init(&s) && sha1_2(&s, "a", 1, "bc", 2, sha) && !memcmp(sha, expsha, 20), "SHA-1(\"abc\")");
        CHECK(sha1_2(&s, "ab", 2, "c", 1, sha) && !memcmp(sha, expsha, 20), "SHA-1 reusable");
        sha1_free(&s);
    }
}

/* Apple record layer over a loopback TCP pair: framing, MAC, chaining, large messages. */
static void test_records(void)
{
    SOCKET ls, as;
    struct sockaddr_in sa;
    int salen = sizeof sa;
    net_conn cli, srv;
    u8 key[16], iv[16];
    static u8 big[200000], got[200000];
    bool ok = true;

    net_global_init();
    ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(ls, (struct sockaddr *)&sa, sizeof sa);
    listen(ls, 1);
    getsockname(ls, (struct sockaddr *)&sa, &salen);
    net_init(&cli, NULL);
    net_init(&srv, NULL);
    {
        char err[128];
        if (!net_connect(&cli, "127.0.0.1", ntohs(sa.sin_port), 2000, err, sizeof err)) { CHECK(0, "loopback: %s", err); return; }
    }
    as = accept(ls, NULL, NULL);
    srv.s = as;
    srv.rbuf = malloc(256 * 1024);
    srv.rcap = 256 * 1024;

    crypto_random(key, 16);
    crypto_random(iv, 16);
    for (size_t i = 0; i < sizeof big; i++) big[i] = (u8)(i * 7 + (i >> 9));
    ok = net_enable_records(&cli, key, iv) && net_enable_records(&srv, key, iv);
    CHECK(ok, "record layer enabled");
    /* small messages both ways, then one message spanning several records */
    ok = net_write(&cli, "\x05\x01\x00\x10\x00\x20", 6) && net_write(&cli, "\x04\x01\x00\x00\x00\x00\xff\xe1", 8);
    ok = ok && net_read(&srv, got, 14) && !memcmp(got, "\x05\x01\x00\x10\x00\x20\x04\x01\x00\x00\x00\x00\xff\xe1", 14);
    CHECK(ok, "records: small messages");
    ok = net_write(&srv, big, sizeof big) && net_read(&cli, got, sizeof got) && !memcmp(big, got, sizeof big);
    CHECK(ok, "records: 200 KB message across records (seq %u)", srv.rout.seq);
    /* tampering must be detected: flip one ciphertext bit in transit */
    {
        u8 rec[2 + 32];
        int r;
        net_write(&srv, "x", 1);                      /* produces exactly one 32-byte record */
        r = recv(cli.s, (char *)rec, sizeof rec, MSG_WAITALL);
        CHECK(r == (int)sizeof rec && rd16(rec) == 32, "records: single-byte record is 32 bytes");
        /* replay the record with a flipped bit through a fresh reader with the right state */
        rec[2 + 5] ^= 1;
        send(srv.s, (const char *)rec, sizeof rec, 0);   /* raw, already "encrypted" */
        CHECK(!net_read(&cli, got, 1) && cli.rec_err[0], "records: tampered record rejected (%s)", cli.rec_err);
    }
    net_close(&cli);
    net_close(&srv);
    closesocket(ls);
    printf("%s record layer (AES-128-CBC + SHA-1, loopback)\n", g_fail ? "FAIL" : "ok  ");
}

static void test_mvs(void)
{
    int out[64];
    int16_t c[64];
    u16 q[64];
    u32 fb[64];
    mvs_state *m = mvs_create();
    const char *err;

    /* IDCT: DC only and the full path agree on a flat block; output level = DC*q/8 + 128 */
    memset(c, 0, sizeof c);
    for (int i = 0; i < 64; i++) q[i] = 16;
    c[0] = 8;                                     /* 8*16/8 + 128 = 144 */
    mvs_idct(c, q, out);
    CHECK(out[0] == 144 && out[63] == 144, "IDCT DC-only level (%d)", out[0]);
    c[1] = 1; c[8] = -1;                           /* small AC: values must stay near the DC */
    mvs_idct(c, q, out);
    CHECK(out[0] > 120 && out[0] < 170 && out[63] > 120 && out[63] < 170, "IDCT with AC terms in range");
    CHECK(mvs_ycbcr(128, 128, 128) == 0xFF808080u, "YCbCr grey -> RGB");
    CHECK(mvs_ycbcr(255, 128, 128) == 0xFFFFFFFFu && mvs_ycbcr(0, 128, 128) == 0xFF000000u, "YCbCr black/white");

    /* Base pass, 8x8 rect, command 0 (white fill), run 1, end markers 0x6d */
    {
        static const u8 body[] = { 0, 0, 0, 0, 0, 8, 0x03, 0x68, 0x6d };
        memset(fb, 0, sizeof fb);
        err = mvs_decode(m, body, sizeof body, fb, 8, 8, 0, 0, 8, 8);
        CHECK(!err && fb[0] == 0xFFFFFFFFu && fb[63] == 0xFFFFFFFFu, "MVS base pass: white fill (%s)", err ? err : "ok");
    }
    /* Command 4: solid fill with an explicit colour Y=128 Cb=Cr=128 */
    {
        static const u8 body[] = { 0, 0, 0, 0, 0, 8, 0x43, 0x68, 0x20, 0x20, 0x81, 0xB4 };
        memset(fb, 0, sizeof fb);
        err = mvs_decode(m, body, sizeof body, fb, 8, 8, 0, 0, 8, 8);
        CHECK(!err && fb[0] == 0xFF808080u && fb[63] == 0xFF808080u, "MVS base pass: solid colour (%s)", err ? err : "ok");
    }
    /* Corrupt end marker must be rejected */
    {
        static const u8 body[] = { 0, 0, 0, 0, 0, 8, 0x03, 0x60, 0x6d };
        err = mvs_decode(m, body, sizeof body, fb, 8, 8, 0, 0, 8, 8);
        CHECK(err != NULL, "MVS: bad end marker rejected");
    }
    /* Quantisation update must be exactly 129 bytes */
    {
        u8 qb[129];
        memset(qb, 1, sizeof qb);
        qb[0] = 2;
        CHECK(mvs_decode(m, qb, sizeof qb, fb, 8, 8, 0, 0, 0, 0) == NULL, "MVS: quant tables accepted");
        CHECK(mvs_decode(m, qb, 100, fb, 8, 8, 0, 0, 0, 0) != NULL, "MVS: short quant tables rejected");
    }
    /* Random garbage: must never crash or write out of bounds */
    {
        u8 junk[512];
        static u32 big[64 * 64];
        for (int i = 0; i < 3000; i++) {
            crypto_random(junk, sizeof junk);
            junk[0] = (u8)(i % 2);
            mvs_decode(m, junk, 6 + (size_t)(i % 500), big, 64, 64, 8, 8, 40, 40);
        }
    }
    mvs_destroy(m);
    printf("%s adaptive codec (IDCT, colour, base pass, fuzz)\n", g_fail ? "FAIL" : "ok  ");
}

/* RFC 3526 / RFC 5054 4096-bit MODP prime: exactly what macOS sends for type 30. */
static const char k_p4096[] =
    "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B139B22514A08798E3404DD"
    "EF9519B3CD3A431B302B0A6DF25F14374FE1356D6D51C245E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7ED"
    "EE386BFB5A899FA5AE9F24117C4B1FE649286651ECE45B3DC2007CB8A163BF0598DA48361C55D39A69163FA8FD24CF5F"
    "83655D23DCA3AD961C62F356208552BB9ED529077096966D670C354E4ABC9804F1746C08CA18217C32905E462E36CE3B"
    "E39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9DE2BCBF6955817183995497CEA956AE515D2261898FA0510"
    "15728E5A8AAAC42DAD33170D04507A33A85521ABDF1CBA64ECFB850458DBEF0A8AEA71575D060C7DB3970F85A6E1E4C7"
    "ABF5AE8CDB0933D71E8C94E04A25619DCEE3D2261AD2EE6BF12FFA06D98A0864D87602733EC86A64521F2B18177B200C"
    "BBE117577A615D6C770988C0BAD946E208E24FA074E5AB3143DB5BFCE0FD108E4B82D120A92108011A723C12A787E6D7"
    "88719A10BDBA5B2699C327186AF4E23C1A946834B6150BDA2583E9CA2AD44CE8DBBBC2DB04DE8EF92E8EFC141FBECAA6"
    "287C59474E6BC05D99B2964FA090C3A2233BA186515BE7ED1F612970CEE2D7AFB81BDD762170481CD0069127D5B05AA9"
    "93B4EA988D8FDDC186FFB7DC90A6C08F4DF435C934063199FFFFFFFFFFFFFFFF";

static void test_dh(void)
{
    enum { L = 512 };
    static u8 p[L], gen[L], peer[L], pub1[L], sec1[L], pub2[L], sec2[L];
    if (strlen(k_p4096) != 2 * L) { CHECK(0, "prime literal length %zu", strlen(k_p4096)); return; }
    unhex(k_p4096, p, L);
    memset(gen, 0, L);
    gen[L - 1] = 5;
    /* With peer = g the shared secret equals our own public value: checks byte order. */
    memcpy(peer, gen, L);
    CHECK(crypto_dh(p, gen, L, peer, pub1, sec1), "DH(4096, g=5) computes");
    CHECK(!memcmp(pub1, sec1, L), "DH raw secret byte order (secret == public when peer == g)");
    /* Two independent agreements must produce different keys. */
    CHECK(crypto_dh(p, gen, L, pub1, pub2, sec2), "DH with peer public");
    CHECK(memcmp(pub1, pub2, L) != 0, "DH keys are random");
}

static u8 *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    u8 *buf;
    long sz;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = malloc((size_t)sz + 1);
    if (buf && fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); buf = NULL; }
    fclose(f);
    *n = (size_t)sz;
    return buf;
}

static void test_inflate_file(const char *dir, const char *name)
{
    char pz[512], pr[512];
    size_t nz, nr, off = 0, got = 0;
    u8 *z, *r;
    inflater inf;
    int chunks = 0;
    double t0, t1;
    LARGE_INTEGER f, a, b;

    snprintf(pz, sizeof pz, "%s/%s.z", dir, name);
    snprintf(pr, sizeof pr, "%s/%s.raw", dir, name);
    z = slurp(pz, &nz);
    r = slurp(pr, &nr);
    if (!z || !r) { printf("skip %s (vectors missing)\n", name); free(z); free(r); return; }
    inflater_init(&inf);
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    while (off + 4 <= nz) {
        u32 len = rd32(z + off);
        const u8 *out;
        size_t outlen;
        const char *err = NULL;
        off += 4;
        if (off + len > nz) { CHECK(0, "%s: truncated vector", name); break; }
        if (!inflater_run(&inf, z + off, len, 16u << 20, &out, &outlen, &err)) {
            CHECK(0, "%s: chunk %d: %s", name, chunks, err ? err : "?");
            break;
        }
        if (got + outlen > nr || memcmp(r + got, out, outlen) != 0) {
            CHECK(0, "%s: chunk %d: output mismatch", name, chunks);
            break;
        }
        got += outlen;
        off += len;
        chunks++;
    }
    QueryPerformanceCounter(&b);
    t0 = (double)a.QuadPart; t1 = (double)b.QuadPart;
    CHECK(got == nr, "%s: produced %zu of %zu bytes", name, got, nr);
    if (got == nr)
        printf("ok   inflate %-14s %4d chunks %9zu bytes  %7.1f MB/s\n", name, chunks, nr,
               (double)nr / 1e6 / ((t1 - t0) / (double)f.QuadPart));
    inflater_free(&inf);
    free(z);
    free(r);
}

static void test_inflate_garbage(void)
{
    /* Random input must be rejected or decoded within limits, never crash. */
    u8 buf[4096];
    int rejected = 0;
    for (int i = 0; i < 2000; i++) {
        inflater inf;
        const u8 *out;
        size_t outlen;
        crypto_random(buf, sizeof buf);
        buf[0] = 0x78; buf[1] = 0x9c;
        inflater_init(&inf);
        if (!inflater_run(&inf, buf, 1 + (size_t)(i % (int)sizeof buf), 1u << 20, &out, &outlen, NULL)) rejected++;
        inflater_free(&inf);
    }
    printf("ok   inflate fuzz: %d/2000 random streams rejected, no crash\n", rejected);
}

static void test_clip(void)
{
    /* archive round trip, stored zlib through our own inflater, text conversion, truncation fuzz */
    static const u8 png[] = { 0x89, 'P', 'N', 'G', 1, 2, 3 };
    clip_flavor in[2], out[4];
    u8 *arch, *z, *big;
    size_t alen = 0, zlen = 0, mlen = 0;
    int n, bad = 0;
    inflater inf;
    const u8 *dec;
    size_t declen;
    wchar_t *w;
    u8 *m;

    strcpy(in[0].uti, CLIP_UTI_TEXT); in[0].data = (const u8 *)"ciao\nMac"; in[0].len = 8;
    strcpy(in[1].uti, CLIP_UTI_PNG); in[1].data = png; in[1].len = sizeof png;
    arch = clip_build(in, 2, &alen);
    n = clip_parse(arch, alen, out, 4);
    CHECK(n == 2 && !strcmp(out[1].uti, CLIP_UTI_PNG) && out[1].len == sizeof png &&
          !memcmp(out[0].data, "ciao\nMac", 8), "clip archive round trip (%d)", n);
    CHECK(n == 2 && out[0].aliases == 3 && out[1].aliases == 4 && out[0].alias_len == 4 + 16 + 4 + 4 + 4 + 23 + 4 + 18 + 4 + 16 + 4 + 24,
          "clip archive: the Mac's aliases on our flavours (%u, %u)", n == 2 ? out[0].aliases : 0, n == 2 ? out[1].aliases : 0);
    for (size_t cut = 0; cut < alen; cut++)                /* every truncation is rejected, never read past */
        if (clip_parse(arch, cut, out, 4) >= 0 && cut != 0) bad++;
    CHECK(bad == 0, "clip archive truncations accepted: %d", bad);

    big = malloc(200000);                                  /* 4 stored blocks */
    for (int i = 0; i < 200000; i++) big[i] = (u8)(i * 7);
    z = clip_zlib_stored(big, 200000, &zlen);
    inflater_init(&inf);
    CHECK(inflater_run(&inf, z, zlen, 200000, &dec, &declen, NULL) && declen == 200000 && !memcmp(dec, big, 200000),
          "stored zlib round trip");
    CHECK(zlen > 7 && z[0] == 0x78 && z[1] == 0xDA && !memcmp(z + zlen - 5, "\x00\x00\x00\xff\xff", 5),
          "stored zlib framed like Apple's viewer (sync flush, no final block)");
    inflater_free(&inf);
    free(z);
    z = clip_zlib_stored(big, 0, &zlen);                   /* empty pasteboard */
    inflater_init(&inf);
    CHECK(inflater_run(&inf, z, zlen, 16, &dec, &declen, NULL) && declen == 0, "stored zlib empty");
    inflater_free(&inf);
    free(z);
    free(big);

    w = clip_text_from_mac((const u8 *)"a\nb\rc\r\nd\xc3\xa8", 10, 1u << 20);
    CHECK(w && !wcscmp(w, L"a\r\nb\r\nc\r\nd\x00e8"), "clip text from Mac");
    CHECK(!clip_text_from_mac((const u8 *)"\xc3\x28", 2, 100), "clip invalid UTF-8 rejected");
    m = clip_text_to_mac(L"x\r\ny\rz\x00e8", 16, &mlen);
    CHECK(m && mlen == 7 && !memcmp(m, "x\ny\nz\xc3\xa8", 7), "clip text to Mac");
    CHECK(!clip_text_to_mac(L"abcdef", 3, &mlen), "clip text limit");
    free(w);
    free(m);
    free(arch);
    {
        size_t rl = 0;
        char *rtf = clip_rtf_from_text(L"a{b}\\c\r\nd\x00e8\t", 1000, &rl);
        CHECK(rtf && strstr(rtf, "a\\{b\\}\\\\c\\par\r\nd\\u232?\\tab }") && rl == strlen(rtf), "clip RTF from text");
        free(rtf);
    }
    {   /* HTML: Mac public.html <-> Windows "HTML Format", offsets checked by parsing them back */
        static const char doc[] = "<html><head><meta charset=\"utf-8\"></head><BODY class=x><b>ciao</b> \xc3\xa8</BODY></html>";
        static const char frag[] = "<i>solo</i>";
        size_t cl = 0, hl = 0;
        char *cf = clip_html_to_cf((const u8 *)doc, strlen(doc), &cl);
        u8 *back = cf ? clip_html_from_cf((const u8 *)cf, cl, &hl) : NULL;
        const char *fs = cf ? strstr(cf, "StartFragment:") : NULL, *fe = cf ? strstr(cf, "EndFragment:") : NULL;
        CHECK(cf && cl == strlen(cf) && !strncmp(cf, "Version:0.9\r\n", 13), "clip HTML to CF_HTML header");
        CHECK(fs && fe && !strncmp(cf + atol(fs + 14), "<b>ciao</b>", 11) && !strncmp(cf + atol(fe + 12), "<!--EndFragment-->", 18),
              "clip HTML fragment offsets");
        CHECK(back && strstr((const char *)back, "<b>ciao</b> \xc3\xa8") && !strncmp((const char *)back, "<html>", 6) &&
              hl == strlen((const char *)back), "clip CF_HTML back to HTML");
        free(cf);
        free(back);
        cf = clip_html_to_cf((const u8 *)frag, strlen(frag), &cl);
        fs = cf ? strstr(cf, "StartFragment:") : NULL;
        CHECK(cf && strstr(cf, "<html><body>") && fs && !strncmp(cf + atol(fs + 14), frag, strlen(frag)), "clip HTML bare fragment wrapped");
        free(cf);
        CHECK(!clip_html_from_cf((const u8 *)"Version:0.9\r\nStartHTML:9999\r\nEndHTML:99999\r\n", 44, &hl),
              "clip CF_HTML with offsets past the end refused");
        CHECK(!clip_html_from_cf((const u8 *)"garbage", 7, &hl), "clip CF_HTML without a header refused");
    }
    printf("%s clipboard archive, stored zlib, text\n", g_fail ? "FAIL" : "ok  ");
}

int noise_selftest(void (*report)(const char *msg));     /* shared/noise_test.c */
int rmcp_selftest(void (*report)(const char *msg));      /* shared/rmcp.c */

static void noise_fail(const char *msg)
{
    printf("FAIL: %s\n", msg);
    g_fail++;
}

int wmain(int argc, wchar_t **argv)
{
    static const char *names[] = { "text_l6", "pixels_l1", "pixels_l9", "random_stored", "random_l6",
                                   "fixed", "rle", "huffonly", "tiny", "big" };
    char dir[260] = "build/vectors";
    if (argc > 1) WideCharToMultiByte(CP_UTF8, 0, argv[1], -1, dir, sizeof dir, NULL, NULL);

    test_crypto();
    test_dh();
    test_cbc_sha1();
    test_records();
    test_mvs();
    test_clip();
    {
        int before = g_fail;
        noise_selftest(noise_fail);
        rmcp_selftest(noise_fail);
        printf("%s Noise_XXpsk3_25519_AESGCM_SHA256 (RFC 7748, cacophony vector, tampering), rmcp codec\n",
               g_fail > before ? "FAIL" : "ok  ");
    }
    printf("%s crypto (AES, MD5, DH-4096)\n", g_fail ? "FAIL" : "ok  ");
    for (size_t i = 0; i < ARRAY_LEN(names); i++) test_inflate_file(dir, names[i]);
    test_inflate_garbage();
    printf(g_fail ? "\n%d FAILURES\n" : "\nall tests passed\n", g_fail);
    return g_fail ? 1 : 0;
}
