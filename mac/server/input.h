/* remmaccd input and cursor, step 1c (see input.m). */
#ifndef REMMACCD_INPUT_H
#define REMMACCD_INPUT_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "rmcp.h"

/* Accessibility (posting events) granted? prompt: ask macOS to show its request, once per run. */
bool input_allowed(bool prompt);
void input_pointer(const rmcp_pointer *p);
void input_wheel(int dx, int dy);
void input_key(uint16_t code, bool down);
/* Keys and buttons still held go up: at the end of a session nothing may stay pressed. */
void input_release_all(void);

/*
 * The system cursor as an RMCP_CURSOR message in out, if it changed since the last call (or
 * force). scale: display pixels per point. Returns the message length, 0 if nothing to send.
 */
size_t cursor_poll(uint8_t *out, size_t cap, double scale, bool force);

#endif
