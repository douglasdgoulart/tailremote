#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_x11.h"

#include <X11/Xlib.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void prepare_once(void) {
    XInitThreads();

    const char *dpy = getenv("DISPLAY");
    if (!dpy || !dpy[0]) {
        setenv("DISPLAY", ":0", 0);
    }

    const char *xa = getenv("XAUTHORITY");
    if (!xa || !xa[0] || access(xa, R_OK) != 0) {
        char path[512];
        const char *home = getenv("HOME");
        const char *rt = getenv("XDG_RUNTIME_DIR");
        const char *candidates[3] = {NULL, NULL, NULL};
        char c0[512] = {0}, c1[512] = {0};
        if (home) {
            snprintf(c0, sizeof(c0), "%s/.Xauthority", home);
            candidates[0] = c0;
        }
        if (rt) {
            snprintf(c1, sizeof(c1), "%s/gdm/Xauthority", rt);
            candidates[1] = c1;
        }
        for (int i = 0; i < 3; i++) {
            if (candidates[i] && access(candidates[i], R_OK) == 0) {
                snprintf(path, sizeof(path), "%s", candidates[i]);
                setenv("XAUTHORITY", path, 1);
                break;
            }
        }
    }
}

void tr_x11_prepare_env(void) {
    pthread_once(&g_once, prepare_once);
}

Display *tr_x11_open_display(void) {
    tr_x11_prepare_env();
    return XOpenDisplay(NULL);
}

#include <X11/extensions/XShm.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xrandr.h>

void tr_x11_print_env_diagnostics(void) {
    const char *sess = getenv("XDG_SESSION_TYPE");
    const char *desk = getenv("XDG_CURRENT_DESKTOP");
    Display *d = tr_x11_open_display();
    printf("Env:        x11/%s, session=%s, DISPLAY=%s, server=%s\n",
           (desk && desk[0]) ? desk : "unset", (sess && sess[0]) ? sess : "unset",
           getenv("DISPLAY") ? getenv("DISPLAY") : "unset", d ? "ok" : "unreachable");
    if (!d) {
        printf("X11:        cannot open the X display (check DISPLAY/XAUTHORITY)\n");
        return;
    }
    int a = 0, b = 0, c = 0, e = 0;
    bool shm = XShmQueryExtension(d);
    bool xtest = XTestQueryExtension(d, &a, &b, &c, &e);
    bool damage = XDamageQueryExtension(d, &a, &b);
    bool randr = XRRQueryExtension(d, &a, &b);
    printf("X11:        screen=%dx%d, xshm=%s, xtest=%s, xdamage=%s, xrandr=%s\n",
           DisplayWidth(d, DefaultScreen(d)), DisplayHeight(d, DefaultScreen(d)),
           shm ? "yes" : "no", xtest ? "yes" : "no", damage ? "yes" : "no", randr ? "yes" : "no");
    XCloseDisplay(d);
}
