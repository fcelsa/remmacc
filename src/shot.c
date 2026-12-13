/* Screenshots (see shot.h). */
#include "shot.h"
#include "img.h"
#include <objbase.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <wctype.h>
#include <stdio.h>

#define SHOT_MAX_BUSY 2              /* saves at the same time (a 5K picture is 60 MB in memory) */

typedef struct shot_job {
    HWND owner;
    u32 *px;
    int w, h;
    bool clip;                       /* it went to the clipboard */
    bool ok;
    DWORD err;
    size_t bytes;
    wchar_t dir[MAX_PATH], base[128], name[160];
} shot_job;

static struct {
    HANDLE thread[SHOT_MAX_BUSY];
    shot_job *job[SHOT_MAX_BUSY];
    wchar_t folder[MAX_PATH];
} S;

const wchar_t *shot_folder(void)
{
    PWSTR p = NULL;
    if (S.folder[0]) return S.folder;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Pictures, KF_FLAG_DONT_VERIFY, NULL, &p)) && p &&
        wcslen(p) + 10 < ARRAY_LEN(S.folder))
        _snwprintf(S.folder, ARRAY_LEN(S.folder) - 1, L"%ls\\remmacc", p);
    CoTaskMemFree(p);
    return S.folder;
}

/* The Mac's name as a file name part: letters, digits, '-' and '_' only, at most 40 characters. */
static void name_part(const wchar_t *mac, wchar_t *out, size_t n)
{
    size_t k = 0;
    for (; mac && *mac && k + 1 < n && k < 40; mac++) {
        wchar_t c = *mac;
        if (iswalnum(c) || c == L'-' || c == L'_') out[k++] = c;
        else if ((c == L' ' || c == L'.') && k && out[k - 1] != L'-') out[k++] = L'-';
    }
    while (k && out[k - 1] == L'-') k--;
    out[k] = 0;
    if (!k) _snwprintf(out, n - 1, L"Mac");
}

static DWORD WINAPI save_thread(void *arg)
{
    shot_job *j = arg;
    size_t len = 0;
    u8 *png;
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    png = img_encode_png_opaque(j->px, j->w, j->h, &len);
    free(j->px);
    j->px = NULL;
    if (!png) {
        j->err = ERROR_INVALID_DATA;
    } else {
        for (int k = 1; k < 100; k++) {
            wchar_t path[MAX_PATH + 200];
            HANDLE f;
            if (k == 1) _snwprintf(j->name, ARRAY_LEN(j->name) - 1, L"%ls.png", j->base);
            else _snwprintf(j->name, ARRAY_LEN(j->name) - 1, L"%ls-%d.png", j->base, k);
            j->name[ARRAY_LEN(j->name) - 1] = 0;
            _snwprintf(path, ARRAY_LEN(path) - 1, L"%ls\\%ls", j->dir, j->name);
            path[ARRAY_LEN(path) - 1] = 0;
            f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
            if (f == INVALID_HANDLE_VALUE) {
                j->err = GetLastError();
                if (j->err == ERROR_FILE_EXISTS) continue;
                break;
            }
            {
                DWORD wr = 0;
                bool ok = len <= 0x7FFFFFFF && WriteFile(f, png, (DWORD)len, &wr, NULL) && wr == len;
                if (!ok) j->err = GetLastError();
                CloseHandle(f);
                if (!ok) DeleteFileW(path);
                j->ok = ok;
            }
            break;
        }
        j->bytes = len;
        free(png);
    }
    if (SUCCEEDED(co)) CoUninitialize();
    /* If the window is gone (quit), nobody reads the result: shot_shutdown only closes the handle. */
    if (!PostMessageW(j->owner, WM_APP_SHOT, 0, (LPARAM)j)) free(j);
    return 0;
}

static bool to_clipboard(HWND owner, const u32 *px, int w, int h)
{
    HGLOBAL g = img_to_dib(px, w, h);
    bool ok = false;
    if (!g) return false;
    if (OpenClipboard(owner)) {
        if (EmptyClipboard() && SetClipboardData(CF_DIB, g)) ok = true;
        CloseClipboard();
    }
    if (!ok) GlobalFree(g);
    return ok;
}

void shot_base_name(const wchar_t *mac, wchar_t *out, size_t n)
{
    SYSTEMTIME t;
    wchar_t who[48];
    name_part(mac, who, ARRAY_LEN(who));
    GetLocalTime(&t);
    _snwprintf(out, n - 1, L"remmacc-%ls-%04u-%02u-%02u-%02u%02u%02u", who, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
               t.wSecond);
    out[n - 1] = 0;
}

bool shot_take(HWND owner, u32 *px, int w, int h, const wchar_t *mac, wchar_t *msg, size_t n)
{
    int slot = -1;
    shot_job *j;
    const wchar_t *dir;
    msg[0] = 0;
    if (!px || w <= 0 || h <= 0 || (u64)w * h > IMG_MAX_PIXELS) {
        free(px);
        _snwprintf(msg, n - 1, L"Nessuna immagine del Mac da salvare");
        return false;
    }
    for (int i = 0; i < SHOT_MAX_BUSY; i++) if (!S.thread[i]) { slot = i; break; }
    dir = shot_folder();
    if (slot < 0 || !dir[0] || !(j = calloc(1, sizeof *j))) {
        free(px);
        _snwprintf(msg, n - 1, slot < 0 ? L"Screenshot precedente ancora in salvataggio" : L"Cartella Immagini non disponibile");
        return false;
    }
    CreateDirectoryW(dir, NULL);              /* exists already: fine */
    j->owner = owner;
    j->px = px;
    j->w = w;
    j->h = h;
    j->clip = to_clipboard(owner, px, w, h);
    wcsncpy(j->dir, dir, ARRAY_LEN(j->dir) - 1);
    shot_base_name(mac, j->base, ARRAY_LEN(j->base));
    S.thread[slot] = CreateThread(NULL, 0, save_thread, j, 0, NULL);
    if (!S.thread[slot]) {
        free(j->px);
        free(j);
        _snwprintf(msg, n - 1, L"Screenshot non salvato (thread)");
        return false;
    }
    S.job[slot] = j;
    LOG("shot: %dx%d taken%s", w, h, j->clip ? ", on the clipboard" : ", clipboard busy");
    return true;
}

void shot_finished(LPARAM lp, wchar_t *msg, size_t n)
{
    shot_job *j = (shot_job *)lp;
    msg[0] = 0;
    for (int i = 0; i < SHOT_MAX_BUSY; i++) {
        if (S.job[i] != j) continue;
        WaitForSingleObject(S.thread[i], INFINITE);   /* it has just posted: ends at once */
        CloseHandle(S.thread[i]);
        S.thread[i] = NULL;
        S.job[i] = NULL;
        if (j->ok) {
            LOG("shot: saved, %u KB", (unsigned)(j->bytes / 1024));
            _snwprintf(msg, n - 1, j->clip ? L"Screenshot negli appunti e in Immagini\\remmacc: %ls"
                                           : L"Screenshot in Immagini\\remmacc: %ls", j->name);
        } else {
            LOG("shot: not saved (error %lu)", (unsigned long)j->err);
            _snwprintf(msg, n - 1, j->clip ? L"Screenshot negli appunti, ma non salvato (errore %lu)"
                                           : L"Screenshot non salvato (errore %lu)", (unsigned long)j->err);
        }
        msg[n - 1] = 0;
        free(j);
        return;
    }
}

void shot_shutdown(void)
{
    for (int i = 0; i < SHOT_MAX_BUSY; i++) {
        if (!S.thread[i]) continue;
        WaitForSingleObject(S.thread[i], 5000);
        CloseHandle(S.thread[i]);
        S.thread[i] = NULL;
        S.job[i] = NULL;             /* its message, if any, is never read: the process ends */
    }
}
