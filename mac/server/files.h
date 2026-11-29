/* remmaccd file transfer (step 3): one connection of its own, see files.c and shared/rmcp.h. */
#ifndef REMMACCD_FILES_H
#define REMMACCD_FILES_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef bool (*files_send_fn)(void *ctx, const uint8_t *m, size_t n);
typedef bool (*files_recv_fn)(void *ctx, uint8_t *buf, size_t cap, size_t *n);
typedef void (*files_log_fn)(const char *fmt, ...);

/* Serves requests until the connection closes or a message is invalid. */
void files_session(void *ctx, files_send_fn send, files_recv_fn recv, files_log_fn log, const char *peer);

#ifndef FILES_SANDBOX
/* trash.m: path (resolved, absolute) to the Trash of its volume. False with errno set (ENOTSUP:
   the volume has no Trash). */
bool files_trash_item(const char *path, bool dir);
#endif

#ifdef FILES_SANDBOX
/* Windows test build only: the protocol's "/" is this real directory ('/' separators). */
void files_set_sandbox(const char *dir);
#endif

#endif
