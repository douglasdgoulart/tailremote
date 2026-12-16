#pragma once
/* X11 drop-target helpers, exposed for unit tests. */

#include "tr_input.h"

#include <limits.h>
#include <stdbool.h>

typedef struct _XDisplay Display;

typedef struct {
    unsigned long window;
    int x, y, w, h;
    int pid;
    bool is_desktop;
    char instance[128]; /* WM_CLASS res_name */
    char cls[128];      /* WM_CLASS res_class */
    char title[512];
} tr_x11_client_t;

const char *tr_x11_file_manager_label(const char *cls);
bool tr_x11_is_terminal(const char *cls);

/* Pure classification of the window under the drop point. home_real may be NULL. */
void tr_x11_classify_drop(const tr_x11_client_t *hit, const char *home_real,
                          tr_drop_target_t *out);

/* Topmost visible EWMH client containing root point (px, py). */
bool tr_x11_window_at(Display *d, int px, int py, tr_x11_client_t *out);
