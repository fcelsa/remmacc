#include "keymap.h"

#define KEXT (1u << 24)

static u32 cp_to_keysym(u32 cp)
{
    if ((cp >= 0x20 && cp <= 0x7e) || (cp >= 0xa0 && cp <= 0xff)) return cp;
    if (cp < 0x20 || (cp >= 0x7f && cp < 0xa0)) return 0;
    return 0x01000000u | cp;
}

/* Non-character keys. Returns 0 for keys that produce text. */
static u32 special_keysym(const kb_state *k, UINT vk, bool ext, UINT scan)
{
    switch (vk) {
    case VK_BACK: return 0xff08;
    case VK_TAB: return 0xff09;
    case VK_RETURN: return ext ? 0xff8d : 0xff0d;
    case VK_ESCAPE: return 0xff1b;
    case VK_PAUSE: return 0xff13;
    case VK_SCROLL: return 0xff14;
    case VK_SNAPSHOT: return 0xff61;
    case VK_DELETE: return ext ? 0xffff : 0xff9f;
    case VK_INSERT: return ext ? 0xff63 : 0xff9e;
    case VK_HOME: return ext ? 0xff50 : 0xff95;
    case VK_END: return ext ? 0xff57 : 0xff9c;
    case VK_PRIOR: return ext ? 0xff55 : 0xff9a;
    case VK_NEXT: return ext ? 0xff56 : 0xff9b;
    case VK_LEFT: return ext ? 0xff51 : 0xff96;
    case VK_UP: return ext ? 0xff52 : 0xff97;
    case VK_RIGHT: return ext ? 0xff53 : 0xff98;
    case VK_DOWN: return ext ? 0xff54 : 0xff99;
    case VK_CLEAR: return 0xff0b;
    case VK_APPS: return 0xff67;
    case VK_CAPITAL: return 0xffe5;
    case VK_NUMLOCK: return 0xff7f;
    case VK_MULTIPLY: return 0xffaa;
    case VK_ADD: return 0xffab;
    case VK_SUBTRACT: return 0xffad;
    case VK_DECIMAL: return 0xffae;
    case VK_DIVIDE: return 0xffaf;
    case VK_SHIFT: return scan == 0x36 ? 0xffe2 : 0xffe1;
    case VK_LSHIFT: return 0xffe1;
    case VK_RSHIFT: return 0xffe2;
    case VK_CONTROL:
        if (k->swap_ctrl_cmd) return ext ? 0xffec : 0xffeb;
        return ext ? 0xffe4 : 0xffe3;
    case VK_MENU: return ext ? 0xffe8 : 0xffe7;   /* Meta = Option on macOS (Alt/Super = Command) */
    case VK_LWIN: return k->swap_ctrl_cmd ? 0xffe3 : 0xffeb;
    case VK_RWIN: return k->swap_ctrl_cmd ? 0xffe4 : 0xffec;
    default: break;
    }
    if (vk >= VK_F1 && vk <= VK_F24) return 0xffbe + (vk - VK_F1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return 0xffb0 + (vk - VK_NUMPAD0);
    return 0;
}

static u32 char_keysym(const kb_state *k, UINT vk, UINT scan)
{
    BYTE ks[256];
    wchar_t buf[8];
    int n;

    if (!GetKeyboardState(ks)) return 0;
    if (!k->altgr && (k->ctrl || k->alt || k->win)) {
        /* Shortcut: send the base character, the Mac applies the modifiers. */
        ks[VK_CONTROL] = ks[VK_LCONTROL] = ks[VK_RCONTROL] = 0;
        ks[VK_MENU] = ks[VK_LMENU] = ks[VK_RMENU] = 0;
        ks[VK_SHIFT] = ks[VK_LSHIFT] = ks[VK_RSHIFT] = 0;
        ks[VK_CAPITAL] = 0;
    }
    /* flag 0x4: do not change the keyboard state (keeps dead keys intact). */
    n = ToUnicodeEx(vk, scan, ks, buf, (int)ARRAY_LEN(buf), 0x4, GetKeyboardLayout(0));
    if (n == 1 || n < 0) {
        u32 ksym = cp_to_keysym(buf[0]);
        if (ksym) return ksym;
    } else if (n >= 2 && IS_HIGH_SURROGATE(buf[0]) && IS_LOW_SURROGATE(buf[1])) {
        return cp_to_keysym(0x10000u + (((u32)buf[0] - 0xD800u) << 10) + ((u32)buf[1] - 0xDC00u));
    }
    if (vk >= 'A' && vk <= 'Z') return vk + 32;
    if (vk >= '0' && vk <= '9') return vk;
    return 0;
}

static void track_mods(kb_state *k, UINT vk, bool down)
{
    switch (vk) {
    case VK_CONTROL: k->ctrl = down; break;
    case VK_MENU: k->alt = down; break;
    case VK_LWIN: case VK_RWIN: k->win = down; break;
    default: break;
    }
}

bool kb_key(kb_state *k, HWND hwnd, UINT vk, LPARAM lp, bool down, kb_send_fn send, void *ctx)
{
    UINT scan = (UINT)((lp >> 16) & 0xff);
    bool ext = (lp & KEXT) != 0;
    unsigned idx = (scan | (ext ? 0x100u : 0)) & 511u;
    u32 ksym;

    if (!down) {
        if (vk == VK_MENU && ext && k->altgr) { k->altgr = false; return true; }
        ksym = k->sent[idx];
        if (!ksym) return true;   /* never sent (e.g. AltGr's fake Ctrl) */
        k->sent[idx] = 0;
        track_mods(k, vk, false);
        send(ctx, ksym, false);
        return true;
    }

    /* AltGr = fake LCtrl followed by RAlt with the same timestamp. */
    if (vk == VK_CONTROL && !ext) {
        MSG m;
        if (PeekMessageW(&m, hwnd, WM_KEYDOWN, WM_SYSKEYDOWN, PM_NOREMOVE) &&
            m.wParam == VK_MENU && (m.lParam & KEXT) && m.time == (DWORD)GetMessageTime())
            return true;          /* swallow the fake Ctrl */
    }
    if (vk == VK_MENU && ext && !k->ctrl) {
        /* RAlt: if the layout has AltGr the previous Ctrl was swallowed */
        if (GetKeyState(VK_CONTROL) & 0x8000) { k->altgr = true; return true; }
    }

    ksym = special_keysym(k, vk, ext, scan);
    if (!ksym) ksym = char_keysym(k, vk, scan);
    if (!ksym) return false;

    if (k->sent[idx] && k->sent[idx] != ksym) send(ctx, k->sent[idx], false);
    /* Auto-repeat of modifiers is pointless; other keys repeat like a local keyboard. */
    if (k->sent[idx] == ksym && (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU ||
                                 vk == VK_LWIN || vk == VK_RWIN || vk == VK_CAPITAL))
        return true;
    k->sent[idx] = ksym;
    track_mods(k, vk, true);
    send(ctx, ksym, true);
    return true;
}

/* ---------- remmacc server: physical keys -> macOS virtual key codes ---------- */

#define NOKEY 0xff

/* Set-1 scan codes without the E0 prefix. 0x29 and 0x56 follow an ISO Mac keyboard: the key left
   of 1 is kVK_ISO_Section (0x0A), the one right of left Shift is kVK_ANSI_Grave (0x32). */
static const u8 k_scan_mac[0x60] = {
    /* 00 */ NOKEY, 0x35, 0x12, 0x13, 0x14, 0x15, 0x17, 0x16, 0x1A, 0x1C, 0x19, 0x1D, 0x1B, 0x18, 0x33, 0x30,
    /* 10 */ 0x0C, 0x0D, 0x0E, 0x0F, 0x11, 0x10, 0x20, 0x22, 0x1F, 0x23, 0x21, 0x1E, 0x24, 0x3B, 0x00, 0x01,
    /* 20 */ 0x02, 0x03, 0x05, 0x04, 0x26, 0x28, 0x25, 0x29, 0x27, 0x0A, 0x38, 0x2A, 0x06, 0x07, 0x08, 0x09,
    /* 30 */ 0x0B, 0x2D, 0x2E, 0x2B, 0x2F, 0x2C, 0x3C, 0x43, 0x3A, 0x31, 0x39, 0x7A, 0x78, 0x63, 0x76, 0x60,
    /* 40 */ 0x61, 0x62, 0x64, 0x65, 0x6D, 0x47, NOKEY, 0x59, 0x5B, 0x5C, 0x4E, 0x56, 0x57, 0x58, 0x45, 0x53,
    /* 50 */ 0x54, 0x55, 0x52, 0x41, NOKEY, NOKEY, 0x32, 0x67, 0x6F, NOKEY, NOKEY, NOKEY, NOKEY, NOKEY, NOKEY, NOKEY,
};

static u8 mac_code(const kb_state *k, UINT scan, bool ext)
{
    if (ext) {
        switch (scan) {
        case 0x1C: return 0x4C;                              /* keypad Enter */
        case 0x1D: return k->swap_ctrl_cmd ? 0x36 : 0x3E;    /* right Ctrl: right Command / right Control */
        case 0x35: return 0x4B;                              /* keypad / */
        case 0x38: return 0x3D;                              /* right Alt (AltGr): right Option */
        case 0x47: return 0x73;                              /* Home */
        case 0x48: return 0x7E;                              /* Up */
        case 0x49: return 0x74;                              /* Page Up */
        case 0x4B: return 0x7B;                              /* Left */
        case 0x4D: return 0x7C;                              /* Right */
        case 0x4F: return 0x77;                              /* End */
        case 0x50: return 0x7D;                              /* Down */
        case 0x51: return 0x79;                              /* Page Down */
        case 0x52: return 0x72;                              /* Insert: Help */
        case 0x53: return 0x75;                              /* Delete: forward delete */
        case 0x5B: return k->swap_ctrl_cmd ? 0x3B : 0x37;    /* left Windows: Command / Control */
        case 0x5C: return k->swap_ctrl_cmd ? 0x3E : 0x36;
        case 0x5D: return 0x6E;                              /* menu key: contextual menu */
        default: return NOKEY;
        }
    }
    if (scan == 0x1D) return k->swap_ctrl_cmd ? 0x37 : 0x3B;  /* left Ctrl */
    return scan < sizeof k_scan_mac ? k_scan_mac[scan] : NOKEY;
}

static bool mac_is_modifier(u8 c) { return c >= 0x36 && c <= 0x3F; }   /* Command .. fn, Caps Lock included */

bool kb_key_mac(kb_state *k, HWND hwnd, UINT vk, LPARAM lp, bool down, kb_mac_fn send, void *ctx)
{
    UINT scan = (UINT)((lp >> 16) & 0xff);
    bool ext = (lp & KEXT) != 0;
    unsigned idx = (scan | (ext ? 0x100u : 0)) & 511u;
    u8 code;

    if (!down) {
        if (!k->sent_mac[idx]) return true;
        code = (u8)(k->sent_mac[idx] - 1);
        k->sent_mac[idx] = 0;
        send(ctx, code, false);
        return true;
    }
    /* AltGr = fake LCtrl followed by RAlt with the same timestamp: the Ctrl is dropped, RAlt is Option. */
    if (vk == VK_CONTROL && !ext) {
        MSG m;
        if (PeekMessageW(&m, hwnd, WM_KEYDOWN, WM_SYSKEYDOWN, PM_NOREMOVE) &&
            m.wParam == VK_MENU && (m.lParam & KEXT) && m.time == (DWORD)GetMessageTime())
            return true;
    }
    code = mac_code(k, scan, ext);
    if (code == NOKEY) return false;
    /* Modifiers do not auto-repeat on a Mac; other keys repeat like a local keyboard. */
    if (k->sent_mac[idx] && mac_is_modifier(code)) return true;
    k->sent_mac[idx] = (u8)(code + 1);
    send(ctx, code, true);
    return true;
}

void kb_release_all_mac(kb_state *k, kb_mac_fn send, void *ctx)
{
    for (unsigned i = 0; i < ARRAY_LEN(k->sent_mac); i++)
        if (k->sent_mac[i]) { send(ctx, (u16)(k->sent_mac[i] - 1), false); k->sent_mac[i] = 0; }
}

u16 kb_keysym_to_mac(u32 keysym)
{
    switch (keysym) {
    case XK_Tab: return 0x30;
    case XK_Escape: return 0x35;
    case XK_space: return 0x31;
    case XK_Up: return 0x7E;
    case XK_Shift_L: return 0x38;
    case XK_Control_L: return 0x3B;
    case XK_Meta_L: return 0x3A;      /* Option */
    case XK_Super_L: return 0x37;     /* Command */
    case 'q': return 0x0C;
    default: return 0xffff;
    }
}

void kb_release_all(kb_state *k, kb_send_fn send, void *ctx)
{
    for (unsigned i = 0; i < ARRAY_LEN(k->sent); i++)
        if (k->sent[i]) { send(ctx, k->sent[i], false); k->sent[i] = 0; }
    k->ctrl = k->alt = k->win = k->altgr = false;
}
