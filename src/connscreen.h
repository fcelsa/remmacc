/*
 * Connection screen: a dark card drawn with the canvas (same look as the full-screen bar), with
 * the saved Macs and the address / user / password form. Text fields are drawn here rather than
 * with EDIT controls, so the password lives only in a buffer this module wipes.
 * UI thread only; coordinates are relative to the card.
 */
#ifndef REMMACC_CONNSCREEN_H
#define REMMACC_CONNSCREEN_H
#include "common.h"

#define CS_MAX_MACS 8

typedef struct cs_mac {
    wchar_t host[256];
    wchar_t user[64];
    wchar_t name[64];       /* the Mac's name, learnt on connect */
    int port;
} cs_mac;

enum { CS_IDLE, CS_BUSY, CS_ERROR };                           /* states */
enum { CS_NONE, CS_REDRAW, CS_CONNECT, CS_CANCEL, CS_FORGET, CS_CLOSE };   /* actions */
enum { CS_CURSOR_ARROW, CS_CURSOR_IBEAM, CS_CURSOR_HAND };

typedef struct connscreen connscreen;

connscreen *cs_create(void);
void cs_destroy(connscreen *s);
void cs_set_dpi(connscreen *s, int dpi);
void cs_set_macs(connscreen *s, const cs_mac *m, int n);
void cs_set_form(connscreen *s, const wchar_t *host, int port, const wchar_t *user, bool remember);
void cs_set_state(connscreen *s, int state, const wchar_t *msg);
void cs_set_closable(connscreen *s, bool on);   /* a session is running: Esc goes back to it */
void cs_focus_default(connscreen *s);           /* password if address and user are filled */
int  cs_state(const connscreen *s);

void cs_size(connscreen *s, int *w, int *h);
bool cs_dirty(const connscreen *s);
const u32 *cs_render(connscreen *s, int *w, int *h);

/* Input; return an action. *arg receives the Mac index for CS_FORGET. */
int  cs_mouse(connscreen *s, UINT msg, int x, int y, int *arg);
int  cs_key(connscreen *s, HWND hwnd, UINT vk, bool ctrl, bool shift);
int  cs_char(connscreen *s, wchar_t ch);
int  cs_blink(connscreen *s);                   /* caret blink tick */
int  cs_cursor(connscreen *s, int x, int y);

bool cs_get_form(connscreen *s, wchar_t *host, size_t hostn, int *port, wchar_t *user, size_t usern, bool *remember);
void cs_take_password(connscreen *s, wchar_t *out, size_t n);   /* copies, then wipes the field */

#endif
