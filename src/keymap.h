/* Windows keyboard -> X11 keysyms for Screen Sharing, or macOS key codes for the remmacc server. */
#ifndef REMMACC_KEYMAP_H
#define REMMACC_KEYMAP_H
#include "common.h"

typedef void (*kb_send_fn)(void *ctx, u32 keysym, bool down);

typedef struct kb_state {
    u32 sent[512];          /* keysym sent for each physical key (scancode | ext << 8) */
    bool swap_ctrl_cmd;     /* Windows Ctrl acts as Command, Win acts as Control */
    bool altgr;             /* AltGr currently held (layout with AltGr) */
    bool ctrl, alt, win;    /* modifiers as sent to the Mac */
    u8 sent_mac[512];       /* remmacc server: macOS key code + 1 sent for each physical key (0 = none) */
} kb_state;

/*
 * Feed a WM_(SYS)KEYDOWN/UP (or a key captured by the low-level hook).
 * Returns true if the key was consumed.
 */
bool kb_key(kb_state *k, HWND hwnd, UINT vk, LPARAM lp, bool down, kb_send_fn send, void *ctx);
void kb_release_all(kb_state *k, kb_send_fn send, void *ctx);

/*
 * remmacc server (step 1c): physical keys as macOS virtual key codes. The Mac's own layout makes
 * the characters, so both sides should use the same layout (Italian on both, 2026-11-27). AltGr
 * is Option, as on a Mac keyboard; swap_ctrl_cmd applies as above.
 */
typedef void (*kb_mac_fn)(void *ctx, u16 code, bool down);
bool kb_key_mac(kb_state *k, HWND hwnd, UINT vk, LPARAM lp, bool down, kb_mac_fn send, void *ctx);
void kb_release_all_mac(kb_state *k, kb_mac_fn send, void *ctx);
/* The few keysyms the menu shortcuts use, as macOS key codes (0xffff: none). */
u16 kb_keysym_to_mac(u32 keysym);

/* Keysyms used for shortcuts sent from menus. */
#define XK_Tab        0xff09
#define XK_Escape     0xff1b
#define XK_space      0x0020
#define XK_Up         0xff52
#define XK_Shift_L    0xffe1
#define XK_Control_L  0xffe3
#define XK_Meta_L     0xffe7   /* Option (macOS reads Alt and Super as Command) */
#define XK_Super_L    0xffeb   /* Command */

#endif
