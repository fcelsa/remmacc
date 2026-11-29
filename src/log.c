/* Minimal thread-safe protocol log (enabled with --log <file>). Never logs secrets. */
#include "common.h"
#include <stdio.h>
#include <stdarg.h>

static FILE *g_log;
static CRITICAL_SECTION g_log_cs;
static bool g_log_cs_init;

void log_open(const wchar_t *path)
{
    if (!g_log_cs_init) { InitializeCriticalSection(&g_log_cs); g_log_cs_init = true; }
    if (g_log) return;
    g_log = _wfopen(path, L"a");
}

void log_close(void)
{
    if (g_log) { fclose(g_log); g_log = NULL; }
}

bool log_enabled(void) { return g_log != NULL; }

void log_printf(const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    SYSTEMTIME st;
    int n;

    if (!g_log) return;
    GetLocalTime(&st);
    n = snprintf(line, sizeof line, "%02u:%02u:%02u.%03u ", st.wHour, st.wMinute, st.wSecond,
                 st.wMilliseconds);
    if (n < 0) return;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - (size_t)n, fmt, ap);
    va_end(ap);

    EnterCriticalSection(&g_log_cs);
    fputs(line, g_log);
    fputc('\n', g_log);
    fflush(g_log);
    LeaveCriticalSection(&g_log_cs);
}

void log_hex(const char *label, const void *data, size_t n)
{
    static const char hx[] = "0123456789abcdef";
    char buf[3 * 64 + 1];
    const u8 *p = data;
    size_t i, k = 0, lim = MIN(n, (size_t)64);

    if (!g_log) return;
    for (i = 0; i < lim; i++) {
        buf[k++] = hx[p[i] >> 4];
        buf[k++] = hx[p[i] & 15];
        buf[k++] = ' ';
    }
    buf[k] = 0;
    log_printf("%s (%zu bytes): %s%s", label, n, buf, n > lim ? "..." : "");
}
