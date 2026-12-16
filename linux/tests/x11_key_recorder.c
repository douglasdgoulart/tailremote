/* Test helper: a focused full-screen X window that rebuilds the text typed
 * into it (dead key + base, Shift/AltGr levels, BackSpace) and writes it as
 * UTF-8 to <out> when idle, plus the epoch-ms of the first key to <out>.t.
 * Usage: x11_key_recorder <out> [idle_ms] */
#include <X11/XKBlib.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

static int64_t now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static uint32_t compose(KeySym dead, uint32_t base) {
    static const struct { KeySym d; char b; uint32_t cp; } t[] = {
        {XK_dead_acute, 'a', 0xE1}, {XK_dead_acute, 'e', 0xE9}, {XK_dead_acute, 'i', 0xED},
        {XK_dead_acute, 'o', 0xF3}, {XK_dead_acute, 'u', 0xFA}, {XK_dead_tilde, 'a', 0xE3},
        {XK_dead_tilde, 'o', 0xF5}, {XK_dead_tilde, 'n', 0xF1}, {XK_dead_circumflex, 'a', 0xE2},
        {XK_dead_circumflex, 'e', 0xEA}, {XK_dead_circumflex, 'o', 0xF4}, {XK_dead_grave, 'a', 0xE0},
        {XK_dead_cedilla, 'c', 0xE7},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        if (t[i].d == dead && (uint32_t)t[i].b == base) return t[i].cp;
    return base;
}

static void put_utf8(FILE *f, uint32_t c) {
    if (c < 0x80) fputc((int)c, f);
    else if (c < 0x800) { fputc(0xC0 | (int)(c >> 6), f); fputc(0x80 | (int)(c & 0x3F), f); }
    else if (c < 0x10000) { fputc(0xE0 | (int)(c >> 12), f); fputc(0x80 | (int)((c >> 6) & 0x3F), f); fputc(0x80 | (int)(c & 0x3F), f); }
    else { fputc(0xF0 | (int)(c >> 18), f); fputc(0x80 | (int)((c >> 12) & 0x3F), f); fputc(0x80 | (int)((c >> 6) & 0x3F), f); fputc(0x80 | (int)(c & 0x3F), f); }
}

int main(int argc, char **argv) {
    if (argc < 2) return 64;
    int idle_ms = argc > 2 ? atoi(argv[2]) : 3000;
    Display *d = XOpenDisplay(NULL);
    if (!d) return 1;
    int scr = DefaultScreen(d);
    XSetWindowAttributes a = {.override_redirect = True, .background_pixel = 0x202020, .event_mask = KeyPressMask};
    Window w = XCreateWindow(d, RootWindow(d, scr), 0, 0, (unsigned)DisplayWidth(d, scr), (unsigned)DisplayHeight(d, scr),
                             0, CopyFromParent, InputOutput, CopyFromParent, CWOverrideRedirect | CWBackPixel | CWEventMask, &a);
    XMapRaised(d, w);
    XSync(d, False);
    XSetInputFocus(d, w, RevertToParent, CurrentTime);
    XSync(d, False);
    printf("recorder ready\n");
    fflush(stdout);

    uint32_t text[4096];
    size_t n = 0;
    KeySym dead = NoSymbol;
    int64_t first = 0, last = 0;
    for (;;) {
        while (XPending(d)) {
            XEvent ev;
            XNextEvent(d, &ev);
            if (ev.type != KeyPress) continue;
            XkbStateRec st;
            XkbGetState(d, XkbUseCoreKbd, &st);
            KeySym k0 = XkbKeycodeToKeysym(d, (KeyCode)ev.xkey.keycode, st.group, 0);
            if (IsModifierKey(k0) || k0 == XK_ISO_Level3_Shift) continue;
            int level = ((ev.xkey.state & ShiftMask) ? 1 : 0) + ((ev.xkey.state & Mod5Mask) ? 2 : 0);
            KeySym ks = XkbKeycodeToKeysym(d, (KeyCode)ev.xkey.keycode, st.group, level);
            if (ks == NoSymbol) ks = k0;
            if (!first) first = now_ms();
            last = now_ms();
            if (ks == XK_BackSpace) { if (n) n--; continue; }
            if (ks >= XK_dead_grave && ks <= XK_dead_greek) { dead = ks; continue; }
            uint32_t cp = ks == XK_Return ? '\n' : ks < 0x100 ? (uint32_t)ks
                        : (ks & 0xFF000000u) == 0x01000000u ? (uint32_t)(ks & 0xFFFFFF) : 0;
            if (!cp) continue;
            if (dead != NoSymbol) { cp = compose(dead, cp); dead = NoSymbol; }
            if (n < 4096) text[n++] = cp;
        }
        if (first && now_ms() - last > idle_ms) break;
        struct pollfd p = {ConnectionNumber(d), POLLIN, 0};
        poll(&p, 1, 50);
    }
    FILE *f = fopen(argv[1], "wb");
    for (size_t i = 0; f && i < n; i++) put_utf8(f, text[i]);
    if (f) fclose(f);
    char tp[512];
    snprintf(tp, sizeof(tp), "%s.t", argv[1]);
    f = fopen(tp, "w");
    if (f) { fprintf(f, "%lld\n", (long long)first); fclose(f); }
    XCloseDisplay(d);
    return 0;
}
