/*
 * X11 drop-target probe (EWMH) and DnD fallback.
 *
 * Decides where files dropped from the viewer should land:
 *   - desktop window          -> folder ~/Desktop (when it exists)
 *   - terminal window         -> folder = shell's cwd under $HOME
 *   - file manager / any app  -> "app": clipboard (uri-list + gnome-copied-files) + Ctrl+V
 *   - nothing under pointer   -> Downloads
 * There is no in-process XDND source, so tr_wayland_dnd_drop reports
 * UNAVAILABLE and the host uses its clipboard + paste fallback.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_input.h"
#include "tr_wayland_dnd.h"
#include "tr_x11.h"
#include "x11/tr_drop_target_x11.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool eq_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

const char *tr_x11_file_manager_label(const char *cls) {
    static const struct { const char *cls, *label; } k[] = {
        {"nemo", "Nemo"},       {"org.gnome.nautilus", "Files"}, {"nautilus", "Files"},
        {"thunar", "Thunar"},   {"caja", "Caja"},                {"pcmanfm", "PCManFM"},
        {"pcmanfm-qt", "PCManFM"}, {"dolphin", "Dolphin"},       {"org.kde.dolphin", "Dolphin"},
    };
    for (size_t i = 0; cls && i < sizeof(k) / sizeof(k[0]); i++) {
        if (eq_ci(cls, k[i].cls)) return k[i].label;
    }
    return NULL;
}

bool tr_x11_is_terminal(const char *cls) {
    static const char *const k[] = {
        "gnome-terminal", "gnome-terminal-server", "org.gnome.terminal", "xfce4-terminal",
        "mate-terminal", "tilix", "terminator", "konsole", "xterm", "uxterm", "kitty",
        "alacritty", "wezterm", "org.wezfurlong.wezterm", "foot", "ghostty",
        "com.mitchellh.ghostty", "guake", "tilda", "sakura", "lxterminal", "terminology",
    };
    for (size_t i = 0; cls && i < sizeof(k) / sizeof(k[0]); i++) {
        if (eq_ci(cls, k[i])) return true;
    }
    return false;
}

static bool dir_under_home(const char *raw, const char *home_real, char *out, size_t cap) {
    char real[PATH_MAX];
    struct stat st;
    if (!raw || !raw[0] || !realpath(raw, real)) return false;
    if (stat(real, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    size_t h = strlen(home_real);
    if (strncmp(real, home_real, h) != 0 || (real[h] != '\0' && real[h] != '/')) return false;
    if (strlen(real) >= cap) return false;
    snprintf(out, cap, "%s", real);
    return true;
}

static bool proc_cwd(int pid, const char *home_real, char *out, size_t cap) {
    char link[64], target[PATH_MAX];
    if (pid <= 0) return false;
    snprintf(link, sizeof(link), "/proc/%d/cwd", pid);
    ssize_t n = readlink(link, target, sizeof(target) - 1);
    if (n <= 0) return false;
    target[n] = '\0';
    return dir_under_home(target, home_real, out, cap);
}

/* Deepest-first search of the terminal's child processes for a cwd under $HOME. */
static bool child_cwd(int pid, int depth, const char *home_real, char *out, size_t cap) {
    if (pid <= 0 || depth > 2) return false;
    char tdir[64];
    snprintf(tdir, sizeof(tdir), "/proc/%d/task", pid);
    DIR *d = opendir(tdir);
    if (!d) return false;
    bool found = false;
    struct dirent *e;
    while (!found && (e = readdir(d)) != NULL) {
        if (!isdigit((unsigned char)e->d_name[0])) continue;
        char cpath[128];
        snprintf(cpath, sizeof(cpath), "/proc/%d/task/%.32s/children", pid, e->d_name);
        FILE *f = fopen(cpath, "r");
        if (!f) continue;
        int c = 0;
        while (!found && fscanf(f, "%d", &c) == 1) {
            if (c <= 0 || c == pid) continue;
            found = (depth < 2 && child_cwd(c, depth + 1, home_real, out, cap)) ||
                    proc_cwd(c, home_real, out, cap);
        }
        fclose(f);
    }
    closedir(d);
    return found;
}

static void folder_label(const char *path, const char *home_real, char *out, size_t cap) {
    if (home_real && strcmp(path, home_real) == 0) {
        snprintf(out, cap, "Home");
        return;
    }
    const char *s = strrchr(path, '/');
    snprintf(out, cap, "%s", (s && s[1]) ? s + 1 : path);
}

void tr_x11_classify_drop(const tr_x11_client_t *hit, const char *home_real,
                          tr_drop_target_t *out) {
    memset(out, 0, sizeof(*out));
    out->kind = TR_DROP_KIND_DEFAULT;
    if (!hit) return;

    if (hit->is_desktop) {
        char desk[PATH_MAX], path[sizeof(out->path)];
        if (home_real) {
            snprintf(desk, sizeof(desk), "%s/Desktop", home_real);
            if (dir_under_home(desk, home_real, path, sizeof(path))) {
                out->kind = TR_DROP_KIND_FOLDER;
                snprintf(out->path, sizeof(out->path), "%s", path);
                snprintf(out->label, sizeof(out->label), "Desktop");
            }
        }
        return;
    }

    const char *app = hit->cls[0] ? hit->cls : hit->title;
    snprintf(out->app_name, sizeof(out->app_name), "%s", app);

    const char *fm = tr_x11_file_manager_label(hit->cls);
    if (!fm) fm = tr_x11_file_manager_label(hit->instance);
    if (fm) {
        out->kind = TR_DROP_KIND_APP;
        snprintf(out->label, sizeof(out->label), "%s", fm);
        return;
    }

    if ((tr_x11_is_terminal(hit->cls) || tr_x11_is_terminal(hit->instance)) && hit->pid > 0 &&
        home_real) {
        char dir[sizeof(out->path)];
        if (child_cwd(hit->pid, 0, home_real, dir, sizeof(dir)) ||
            proc_cwd(hit->pid, home_real, dir, sizeof(dir))) {
            out->kind = TR_DROP_KIND_FOLDER;
            snprintf(out->path, sizeof(out->path), "%s", dir);
            folder_label(dir, home_real, out->label, sizeof(out->label));
            return;
        }
    }

    out->kind = TR_DROP_KIND_APP;
    snprintf(out->label, sizeof(out->label), "%s", hit->title[0] ? hit->title : app);
}

/* ---------------- EWMH window lookup ---------------- */

static unsigned char *get_prop(Display *d, Window w, const char *name, Atom type,
                               unsigned long *n_out) {
    Atom a = XInternAtom(d, name, True);
    if (a == None) return NULL;
    Atom actual;
    int fmt;
    unsigned long n = 0, after = 0;
    unsigned char *data = NULL;
    if (XGetWindowProperty(d, w, a, 0, 1 << 16, False, type, &actual, &fmt, &n, &after,
                           &data) != Success || !data) {
        return NULL;
    }
    if (n_out) *n_out = n;
    return data;
}

static long get_card(Display *d, Window w, const char *name, long dflt) {
    unsigned long n = 0;
    unsigned char *p = get_prop(d, w, name, XA_CARDINAL, &n);
    long v = (p && n > 0) ? ((long *)p)[0] : dflt;
    if (p) XFree(p);
    return v;
}

static bool has_atom(Display *d, Window w, const char *prop, const char *value) {
    unsigned long n = 0;
    unsigned char *p = get_prop(d, w, prop, XA_ATOM, &n);
    bool found = false;
    Atom want = XInternAtom(d, value, True);
    for (unsigned long i = 0; p && want != None && i < n; i++) {
        if (((Atom *)p)[i] == want) found = true;
    }
    if (p) XFree(p);
    return found;
}

static void fill_client(Display *d, Window w, tr_x11_client_t *c) {
    memset(c, 0, sizeof(*c));
    c->window = (unsigned long)w;
    XClassHint ch;
    if (XGetClassHint(d, w, &ch)) {
        snprintf(c->instance, sizeof(c->instance), "%s", ch.res_name ? ch.res_name : "");
        snprintf(c->cls, sizeof(c->cls), "%s", ch.res_class ? ch.res_class : "");
        if (ch.res_name) XFree(ch.res_name);
        if (ch.res_class) XFree(ch.res_class);
    }
    unsigned long n = 0;
    unsigned char *t = get_prop(d, w, "_NET_WM_NAME", XInternAtom(d, "UTF8_STRING", False), &n);
    if (t) {
        snprintf(c->title, sizeof(c->title), "%.*s", (int)n, (char *)t);
        XFree(t);
    } else {
        char *nm = NULL;
        if (XFetchName(d, w, &nm) && nm) {
            snprintf(c->title, sizeof(c->title), "%s", nm);
            XFree(nm);
        }
    }
    c->pid = (int)get_card(d, w, "_NET_WM_PID", 0);
    c->is_desktop = has_atom(d, w, "_NET_WM_WINDOW_TYPE", "_NET_WM_WINDOW_TYPE_DESKTOP");
}

bool tr_x11_window_at(Display *d, int px, int py, tr_x11_client_t *out) {
    Window root = DefaultRootWindow(d);
    unsigned long n = 0;
    unsigned char *list = get_prop(d, root, "_NET_CLIENT_LIST_STACKING", XA_WINDOW, &n);
    if (!list) return false;
    long cur_desk = get_card(d, root, "_NET_CURRENT_DESKTOP", 0);
    bool found = false;
    for (long i = (long)n - 1; i >= 0 && !found; i--) {
        Window w = ((Window *)list)[i];
        XWindowAttributes wa;
        if (!XGetWindowAttributes(d, w, &wa) || wa.map_state != IsViewable) continue;
        long desk = get_card(d, w, "_NET_WM_DESKTOP", cur_desk);
        if (desk != cur_desk && desk != 0xFFFFFFFFL && desk != -1) continue;
        if (has_atom(d, w, "_NET_WM_STATE", "_NET_WM_STATE_HIDDEN")) continue;
        int rx = 0, ry = 0;
        Window child;
        XTranslateCoordinates(d, w, root, 0, 0, &rx, &ry, &child);
        if (px >= rx && px < rx + wa.width && py >= ry && py < ry + wa.height) {
            fill_client(d, w, out);
            out->x = rx;
            out->y = ry;
            out->w = wa.width;
            out->h = wa.height;
            found = true;
        }
    }
    XFree(list);
    return found;
}

int tr_drop_target_probe(double nx, double ny, const char *display_id, tr_drop_target_t *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->kind = TR_DROP_KIND_DEFAULT;
    if (!isfinite(nx)) nx = 0;
    if (!isfinite(ny)) ny = 0;
    nx = nx < 0 ? 0 : (nx > 1 ? 1 : nx);
    ny = ny < 0 ? 0 : (ny > 1 ? 1 : ny);

    tr_display_t mon;
    if (!tr_x11_resolve_display(display_id, &mon)) return -1;
    Display *d = tr_x11_open_display();
    if (!d) return -1;
    int px = mon.x + (int)floor(nx * (double)mon.width);
    int py = mon.y + (int)floor(ny * (double)mon.height);
    tr_x11_client_t hit;
    bool matched = tr_x11_window_at(d, px, py, &hit);
    XCloseDisplay(d);
    if (!matched) return 0;

    const char *home = getenv("HOME");
    char home_real[PATH_MAX];
    const char *hr = (home && realpath(home, home_real)) ? home_real : NULL;
    tr_x11_classify_drop(&hit, hr, out);
    return 0;
}

int tr_drop_target_resolve_tracked_window(const char *window_id, int rel_x, int rel_y,
                                          int orig_w, int orig_h, double *out_nx, double *out_ny,
                                          char *out_display, size_t out_display_cap) {
    /* The X11 probe never asks the viewer to track a window. */
    (void)window_id; (void)rel_x; (void)rel_y; (void)orig_w; (void)orig_h;
    (void)out_nx; (void)out_ny; (void)out_display; (void)out_display_cap;
    return -1;
}

tr_wl_dnd_result_t tr_wayland_dnd_drop(double norm_x, double norm_y, const char *display_id,
                                       const char *uri_list, size_t uri_len) {
    (void)norm_x; (void)norm_y; (void)display_id; (void)uri_list; (void)uri_len;
    return TR_WL_DND_UNAVAILABLE;
}
