/* remmacc - common definitions shared by every module. */
#ifndef REMMACC_COMMON_H
#define REMMACC_COMMON_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00   /* Windows 10+ (target is Windows 11) */
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t  i32;

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))

/* Hard limits used to validate anything coming from the network. */
#define RFB_MAX_DIM        16384      /* max framebuffer width/height   */
#define RFB_MAX_CHUNK      (64u << 20) /* max compressed chunk (64 MiB)  */
#define RFB_MAX_CURSOR_DIM 512

typedef struct rect_t { int x, y, w, h; } rect_t;

static inline u16 rd16(const u8 *p) { return (u16)(((u32)p[0] << 8) | p[1]); }
static inline u32 rd32(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}
static inline void wr16(u8 *p, u16 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static inline void wr32(u8 *p, u32 v)
{
    p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v;
}

static inline void secure_zero(void *p, size_t n) { if (p && n) SecureZeroMemory(p, n); }

/* log.c */
void log_open(const wchar_t *path);
void log_close(void);
bool log_enabled(void);
void log_printf(const char *fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
void log_hex(const char *label, const void *data, size_t n);
#define LOG(...) log_printf(__VA_ARGS__)

#endif
