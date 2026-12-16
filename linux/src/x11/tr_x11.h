#pragma once
/* Shared helpers for the X11 (Linux Mint / Cinnamon) backend. */

#include "tr_capture.h"

#include <stdbool.h>
#include <stddef.h>

typedef struct _XDisplay Display;

/* Make sure DISPLAY / XAUTHORITY are usable even when started from a
 * systemd user service that did not inherit the graphical environment. */
void tr_x11_prepare_env(void);

/* XOpenDisplay with the environment fix-ups above. NULL if no X server. */
Display *tr_x11_open_display(void);

/* Resolve a display id (XRandR monitor name) or the primary monitor. */
bool tr_x11_resolve_display(const char *display_id, tr_display_t *out);

/* Turn the screen on (DPMS) and reset the screensaver idle timer. */
void tr_x11_wake_display(void);

#include <stdint.h>
/* "file:///a\r\nfile:///b\r\n" -> "copy\nfile:///a\nfile:///b" (Nemo/Nautilus paste format).
 * Caller frees. */
char *tr_x11_uri_list_to_gnome(const uint8_t *data, size_t len, size_t *out_len);

/* `tailremote status` lines describing the X11 session (Env:, X11:). */
void tr_x11_print_env_diagnostics(void);

/* Keysym that types this Unicode code point (Latin-1 or 0x01000000|cp; NoSymbol for controls). */
uint32_t tr_x11_codepoint_to_keysym(uint32_t cp);
