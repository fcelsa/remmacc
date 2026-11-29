/*
 * Drawn popup menu (the bar's "⋯" and display picker), same look as the bars. Instead of
 * submenus, choices are rows of chips. UI thread only; coordinates relative to the menu.
 */
#ifndef REMMACC_MENU_H
#define REMMACC_MENU_H
#include "common.h"

#define MENU_OUTSIDE   (-1)
#define MENU_NOTHING   0

typedef struct menu menu;

menu *menu_create(void);
void menu_destroy(menu *m);
void menu_set_dpi(menu *m, int dpi);
void menu_clear(menu *m);
void menu_action(menu *m, int id, const wchar_t *text, const wchar_t *hint, bool enabled);
void menu_toggle(menu *m, int id, const wchar_t *text, const wchar_t *hint, bool on, bool enabled);
/* A row of chips under a caption. sel = index of the selected chip, -1 for plain buttons. */
void menu_chips(menu *m, const wchar_t *caption, const int *ids, const wchar_t *const *labels, int n, int sel,
                bool enabled);
void menu_sep(menu *m);
void menu_set_max_height(menu *m, int h);         /* pixels; taller menus flow into more columns */

void menu_size(menu *m, int *w, int *h);
int  menu_hit(menu *m, int x, int y);            /* command id, MENU_NOTHING or MENU_OUTSIDE */
bool menu_closes_on(menu *m, int id);            /* actions and button chips close the menu */
bool menu_enabled(menu *m, int id);
void menu_set_hover(menu *m, int id, bool pressed);
bool menu_dirty(const menu *m);
const u32 *menu_render(menu *m, int *w, int *h);

#endif
