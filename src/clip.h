/*
 * Apple pasteboard archive (the decompressed payload of message 0x1f), from iShareScreen and
 * Vesper's notes (big-endian):
 *   u32 count, then per flavour:
 *   u32 uti_len, uti, u32 reserved, u32 alias_count, (u32 len, name, u32 len, value) x alias_count,
 *   u32 data_len, data
 * Pure functions: no Windows clipboard here (see clipsync.c), so the self-tests cover them.
 */
#ifndef REMMACC_CLIP_H
#define REMMACC_CLIP_H
#include "common.h"

#define CLIP_MAX_FLAVORS 32
#define CLIP_UTI_TEXT    "public.utf8-plain-text"
#define CLIP_UTI_PNG     "public.png"
#define CLIP_UTI_TIFF    "public.tiff"
#define CLIP_UTI_RTF     "public.rtf"
#define CLIP_UTI_HTML    "public.html"

typedef struct clip_flavor {
    char uti[128];
    const u8 *data;     /* points into the archive */
    u32 len;
    u32 reserved;       /* as parsed (clip_build writes 0) */
    u32 aliases;        /* as parsed: alias pairs at alias_p, alias_len bytes (clip_build writes the Mac's own set) */
    const u8 *alias_p;
    u32 alias_len;
} clip_flavor;

/* Returns the number of flavours (0..max), or -1 if the archive is malformed. */
int clip_parse(const u8 *buf, size_t len, clip_flavor *out, int max);
const clip_flavor *clip_find(const clip_flavor *f, int n, const char *uti);
/* Builds an archive; the caller frees it. */
u8 *clip_build(const clip_flavor *f, int n, size_t *outlen);

/* Plain text -> minimal RTF (for apps that ask for RTF when the Mac only had text). Caller frees. */
char *clip_rtf_from_text(const wchar_t *w, size_t max_bytes, size_t *outlen);

/* zlib stream of stored deflate blocks ending in a sync flush, as Apple's viewer frames it (no compressor needed). Caller frees. */
u8 *clip_zlib_stored(const u8 *src, size_t n, size_t *outlen);

/* Text: Mac UTF-8 with \n  <->  Windows UTF-16 with \r\n. Caller frees; NULL on invalid input. */
wchar_t *clip_text_from_mac(const u8 *utf8, size_t len, size_t max_bytes);
u8 *clip_text_to_mac(const wchar_t *w, size_t max_bytes, size_t *outlen);

/* HTML (UTF-8) -> Windows "HTML Format": the header with byte offsets, the document with its fragment
   marked (a bare fragment is wrapped in <html><body>). NUL-terminated; *outlen without the NUL. Caller frees. */
char *clip_html_to_cf(const u8 *html, size_t len, size_t *outlen);
/* "HTML Format" -> the HTML from StartHTML to EndHTML (or the fragment). Caller frees; NULL if malformed. */
u8 *clip_html_from_cf(const u8 *cf, size_t len, size_t *outlen);

#endif
