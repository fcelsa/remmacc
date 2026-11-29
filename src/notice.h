/*
 * Notice card shown over the (dimmed) remote picture, e.g. while the session reconnects:
 * icon, title, message, a detail line and one button. Drawn with the canvas; UI thread only.
 */
#ifndef REMMACC_NOTICE_H
#define REMMACC_NOTICE_H
#include "common.h"

#define NOTICE_OUTSIDE  (-1)
#define NOTICE_CARD     0
#define NOTICE_BUTTON   1

typedef struct notice notice;

notice *notice_create(void);
void notice_destroy(notice *n);
void notice_set_dpi(notice *n, int dpi);
void notice_set(notice *n, const wchar_t *title, const wchar_t *text, const wchar_t *detail, const wchar_t *button);
void notice_size(notice *n, int *w, int *h);
int  notice_hit(notice *n, int x, int y);
void notice_set_hover(notice *n, bool hover, bool pressed);
bool notice_dirty(const notice *n);
const u32 *notice_render(notice *n, int *w, int *h);

#endif
