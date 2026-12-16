/*
 * End-to-end tests for the X11 backend against a real X server.
 * Run under a private Xvfb (see run_x11_e2e.sh); refuses to run on a desktop
 * session unless TR_X11_E2E_ALLOW_LIVE=1, because it injects input.
 *
 * Covers: display enumeration, XShm capture + damage-driven refresh + settle
 * frames + cursor compositing, XTest pointer/buttons/wheel/keys/modifier
 * hints/release_all, CLIPBOARD write/read (own + foreign owner, INCR both
 * ways, file targets for Nemo), and the EWMH drop-target probe.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_capture.h"
#include "tr_input.h"
#include "tr_wayland_dnd.h"
#include "x11/tr_x11.h"
#include "tr_omarchy.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>
#include <X11/XKBlib.h>

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int g_fail;
#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); g_fail++; } \
} while (0)

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static Display *D;
static int SW, SH;

static Window make_window(int x, int y, int w, int h, unsigned long bg, bool override) {
    XSetWindowAttributes a;
    memset(&a, 0, sizeof(a));
    a.override_redirect = override ? True : False;
    a.background_pixel = bg;
    a.event_mask = ButtonPressMask | ButtonReleaseMask | KeyPressMask | KeyReleaseMask |
                   PointerMotionMask | ExposureMask;
    Window win = XCreateWindow(D, DefaultRootWindow(D), x, y, (unsigned)w, (unsigned)h, 0,
                               CopyFromParent, InputOutput, CopyFromParent,
                               CWOverrideRedirect | CWBackPixel | CWEventMask, &a);
    XMapRaised(D, win);
    XSync(D, False);
    usleep(50000);
    return win;
}

/* ---------------- displays ---------------- */

static void test_displays(void) {
    tr_display_t ds[8];
    int n = tr_capture_list_displays(ds, 8);
    CHECK(n >= 1);
    if (n < 1) return;
    bool primary = false;
    for (int i = 0; i < n; i++) primary = primary || ds[i].primary;
    CHECK(primary);
    CHECK(ds[0].width == SW && ds[0].height == SH);
    CHECK(ds[0].id[0] != '\0');
    tr_display_t r;
    CHECK(tr_x11_resolve_display(NULL, &r) && r.width == SW);
    CHECK(tr_x11_resolve_display(ds[0].id, &r) && strcmp(r.id, ds[0].id) == 0);
    CHECK(tr_x11_resolve_display("does-not-exist", &r)); /* falls back to primary */
    char name[64];
    CHECK(tr_capture_ensure_headless(1920, 1080, 60, 1.0f, name, sizeof(name)) != 0);
    printf("  displays: %d, first=%s %dx%d\n", n, ds[0].id, ds[0].width, ds[0].height);
}

/* ---------------- capture ---------------- */

typedef struct {
    pthread_mutex_t mu;
    uint8_t *px;
    uint32_t w, h, stride, fmt;
    int frames, settles;
} sink_t;

static void on_frame(const tr_frame_t *f, void *ud) {
    sink_t *s = (sink_t *)ud;
    pthread_mutex_lock(&s->mu);
    size_t sz = (size_t)f->stride * f->height;
    uint8_t *nb = (uint8_t *)realloc(s->px, sz);
    if (nb && !f->is_dmabuf && f->shm_data) {
        s->px = nb;
        memcpy(s->px, f->shm_data, sz);
        s->w = f->width;
        s->h = f->height;
        s->stride = f->stride;
        s->fmt = f->drm_format;
    }
    if (f->is_settle) s->settles++;
    else s->frames++;
    pthread_mutex_unlock(&s->mu);
}

static uint32_t pixel_at(sink_t *s, int x, int y) {
    pthread_mutex_lock(&s->mu);
    uint32_t v = 0xDEADBEEF;
    if (s->px && (uint32_t)x < s->w && (uint32_t)y < s->h) {
        v = ((uint32_t *)(s->px + (size_t)y * s->stride))[x] & 0x00FFFFFFu;
    }
    pthread_mutex_unlock(&s->mu);
    return v;
}

static bool wait_pixel(sink_t *s, int x, int y, uint32_t want, int timeout_ms) {
    int64_t end = now_ms() + timeout_ms;
    while (now_ms() < end) {
        if (pixel_at(s, x, y) == want) return true;
        usleep(10000);
    }
    return false;
}

static void test_capture(void) {
    sink_t s;
    memset(&s, 0, sizeof(s));
    pthread_mutex_init(&s.mu, NULL);
    Window w = make_window(100, 100, 200, 150, 0xFF0000, true);

    tr_capture_t *cap = tr_capture_create(NULL, 30, on_frame, &s);
    CHECK(cap != NULL);
    CHECK(tr_capture_start(cap) == 0);
    CHECK(wait_pixel(&s, 150, 150, 0xFF0000, 2000));
    CHECK(s.w == (uint32_t)SW && s.h == (uint32_t)SH);
    CHECK(s.fmt == ('X' | ('R' << 8) | ('2' << 16) | ('4' << 24)));
    CHECK(pixel_at(&s, 10, 10) != 0xFF0000);

    /* Damage-driven refresh: repaint blue. */
    XSetWindowBackground(D, w, 0x0000FF);
    XClearWindow(D, w);
    XSync(D, False);
    CHECK(wait_pixel(&s, 150, 150, 0x0000FF, 2000));

    /* Moving the window must be picked up too. */
    XMoveWindow(D, w, 400, 300);
    XSync(D, False);
    CHECK(wait_pixel(&s, 450, 350, 0x0000FF, 2000));

    /* After the screen goes static, settle frames follow. */
    usleep(800000);
    pthread_mutex_lock(&s.mu);
    int settles = s.settles, frames = s.frames;
    pthread_mutex_unlock(&s.mu);
    CHECK(settles >= 1);
    printf("  capture: frames=%d settles=%d\n", frames, settles);

    /* Idle screen must not keep producing full frames. */
    usleep(300000);
    pthread_mutex_lock(&s.mu);
    int f1 = s.frames;
    pthread_mutex_unlock(&s.mu);
    usleep(500000);
    pthread_mutex_lock(&s.mu);
    int f2 = s.frames;
    pthread_mutex_unlock(&s.mu);
    CHECK(f2 - f1 <= 1);

    /* Settle on request. */
    pthread_mutex_lock(&s.mu);
    int st0 = s.settles;
    pthread_mutex_unlock(&s.mu);
    tr_capture_request_settle(cap);
    usleep(700000);
    pthread_mutex_lock(&s.mu);
    CHECK(s.settles > st0);
    pthread_mutex_unlock(&s.mu);

    /* Cursor compositing: put the pointer over a black area and enable the cursor. */
    Window bk = make_window(700, 100, 120, 120, 0x000000, true);
    /* Xvfb's default cursor is fully transparent: give the window a solid white one. */
    Pixmap pm = XCreatePixmap(D, bk, 12, 12, 1);
    GC gc = XCreateGC(D, pm, 0, NULL);
    XSetForeground(D, gc, 1);
    XFillRectangle(D, pm, gc, 0, 0, 12, 12);
    XColor white = {.red = 0xFFFF, .green = 0xFFFF, .blue = 0xFFFF};
    XColor black = {0};
    Cursor solid = XCreatePixmapCursor(D, pm, pm, &white, &black, 0, 0);
    XDefineCursor(D, bk, solid);
    XFreeGC(D, gc);
    XFreePixmap(D, pm);
    XWarpPointer(D, None, DefaultRootWindow(D), 0, 0, 0, 0, 760, 160);
    XSync(D, False);
    CHECK(wait_pixel(&s, 790, 190, 0x000000, 2000));
    XFixesCursorImage *ci = XFixesGetCursorImage(D);
    tr_capture_set_show_cursor(cap, true);
    bool drawn = false;
    if (ci) {
        int64_t end = now_ms() + 2000;
        while (!drawn && now_ms() < end) {
            for (int j = 0; j < ci->height && !drawn; j++) {
                for (int i = 0; i < ci->width && !drawn; i++) {
                    /* XFixes stores 32-bit ARGB in (possibly sign-extended) unsigned long. */
                    uint32_t argb = (uint32_t)ci->pixels[j * ci->width + i];
                    if ((argb >> 24) == 0xFF) {
                        uint32_t want = argb & 0xFFFFFFu;
                        if (want != 0 && pixel_at(&s, ci->x - ci->xhot + i, ci->y - ci->yhot + j) == want)
                            drawn = true;
                    }
                }
            }
            usleep(20000);
        }
        XFree(ci);
    }
    CHECK(drawn);
    tr_capture_set_show_cursor(cap, false);

    tr_capture_stop(cap);
    tr_capture_destroy(cap);
    XDestroyWindow(D, w);
    XDestroyWindow(D, bk);
    XFreeCursor(D, solid);
    XSync(D, False);
    free(s.px);
}

/* ---------------- input ---------------- */

static bool next_event(Window w, int type, XEvent *ev, int timeout_ms) {
    int64_t end = now_ms() + timeout_ms;
    while (now_ms() < end) {
        if (XCheckTypedWindowEvent(D, w, type, ev)) return true;
        usleep(5000);
    }
    return false;
}

static void drain(Window w) {
    XEvent ev;
    XSync(D, False);
    while (XCheckWindowEvent(D, w, ~0L, &ev)) {
    }
}

static void test_input(void) {
    Window w = make_window(0, 0, SW, SH, 0x202020, true);
    XSetInputFocus(D, w, RevertToParent, CurrentTime);
    XSync(D, False);
    drain(w);

    tr_input_t *in = tr_input_create();
    CHECK(in != NULL);

    tr_input_mouse_move(in, 0.5, 0.25);
    XSync(D, False);
    usleep(30000);
    Window rr, cr;
    int rx, ry, wx, wy;
    unsigned mask;
    XQueryPointer(D, DefaultRootWindow(D), &rr, &cr, &rx, &ry, &wx, &wy, &mask);
    CHECK(abs(rx - (SW - 1) / 2) <= 1 && abs(ry - (SH - 1) / 4) <= 1);
    tr_input_mouse_move(in, 1.5, -2.0); /* clamped */
    XSync(D, False);
    usleep(30000);
    XQueryPointer(D, DefaultRootWindow(D), &rr, &cr, &rx, &ry, &wx, &wy, &mask);
    CHECK(rx == SW - 1 && ry == 0);
    tr_input_mouse_move(in, 0.5, 0.5);
    drain(w);

    XEvent ev;
    tr_input_mouse_button(in, 0, true);
    CHECK(next_event(w, ButtonPress, &ev, 1000) && ev.xbutton.button == 1);
    tr_input_mouse_button(in, 0, false);
    CHECK(next_event(w, ButtonRelease, &ev, 1000) && ev.xbutton.button == 1);
    tr_input_mouse_button(in, 2, true);
    CHECK(next_event(w, ButtonPress, &ev, 1000) && ev.xbutton.button == 3);
    tr_input_mouse_button(in, 2, false);
    CHECK(next_event(w, ButtonRelease, &ev, 1000));
    tr_input_mouse_button(in, 9, true); /* invalid index: ignored */

    /* Wheel: 160 px down = 2 notches (button 5); small deltas accumulate. */
    drain(w);
    tr_input_mouse_wheel(in, 0, 160);
    int downs = 0;
    while (next_event(w, ButtonPress, &ev, 300)) {
        if (ev.xbutton.button == 5) downs++;
    }
    CHECK(downs == 2);
    tr_input_mouse_wheel(in, 0, -40);
    CHECK(!next_event(w, ButtonPress, &ev, 200));
    tr_input_mouse_wheel(in, 0, -40);
    CHECK(next_event(w, ButtonPress, &ev, 500) && ev.xbutton.button == 4);
    drain(w);

    /* Keys: physical KeyA -> X keycode 38. */
    tr_input_key(in, "KeyA", true, 0);
    CHECK(next_event(w, KeyPress, &ev, 1000) && ev.xkey.keycode == 38);
    tr_input_key(in, "KeyA", false, 0);
    CHECK(next_event(w, KeyRelease, &ev, 1000) && ev.xkey.keycode == 38);
    tr_input_key(in, "Bogus", true, 0);
    CHECK(!next_event(w, KeyPress, &ev, 150));

    /* Modifier hint without a ControlLeft keydown: Ctrl is wrapped around C. */
    drain(w);
    tr_input_key(in, "KeyC", true, TR_MOD_CTRL);
    CHECK(next_event(w, KeyPress, &ev, 1000) && ev.xkey.keycode == 37);
    CHECK(next_event(w, KeyPress, &ev, 1000) && ev.xkey.keycode == 54 &&
          (ev.xkey.state & ControlMask));
    CHECK(next_event(w, KeyRelease, &ev, 1000) && ev.xkey.keycode == 37);
    tr_input_key(in, "KeyC", false, TR_MOD_CTRL);
    drain(w);

    /* Explicit ShiftLeft down + KeyA with hint: no duplicate shift press. */
    tr_input_key(in, "ShiftLeft", true, TR_MOD_SHIFT);
    CHECK(next_event(w, KeyPress, &ev, 1000) && ev.xkey.keycode == 50);
    tr_input_key(in, "KeyA", true, TR_MOD_SHIFT);
    CHECK(next_event(w, KeyPress, &ev, 1000) && ev.xkey.keycode == 38 &&
          (ev.xkey.state & ShiftMask));

    /* release_all lets go of everything still held. */
    tr_input_mouse_button(in, 0, true);
    CHECK(next_event(w, ButtonPress, &ev, 1000));
    drain(w);
    tr_input_release_all(in);
    XSync(D, False);
    usleep(50000);
    XQueryPointer(D, DefaultRootWindow(D), &rr, &cr, &rx, &ry, &wx, &wy, &mask);
    CHECK((mask & (Button1Mask | ShiftMask)) == 0);
    char keys[32];
    XQueryKeymap(D, keys);
    CHECK(!(keys[50 / 8] & (1 << (50 % 8))) && !(keys[38 / 8] & (1 << (38 % 8))));

    /* Output targeting: second "monitor" region via display id of the first one. */
    tr_display_t ds[4];
    if (tr_capture_list_displays(ds, 4) > 0) {
        tr_input_set_output(in, ds[0].id);
        tr_input_mouse_move(in, 0, 0);
        XSync(D, False);
        usleep(30000);
        XQueryPointer(D, DefaultRootWindow(D), &rr, &cr, &rx, &ry, &wx, &wy, &mask);
        CHECK(rx == ds[0].x && ry == ds[0].y);
    }

    tr_input_set_idle_inhibit(in, true);
    tr_input_set_idle_inhibit(in, false);
    tr_input_destroy(in);
    XDestroyWindow(D, w);
    XSync(D, False);
}

/* ---------------- clipboard ---------------- */

static char *run_cmd(const char *cmd, size_t *len) {
    FILE *p = popen(cmd, "r");
    if (!p) return NULL;
    size_t cap = 1 << 16, n = 0;
    char *buf = (char *)malloc(cap);
    size_t r;
    while (buf && (r = fread(buf + n, 1, cap - n, p)) > 0) {
        n += r;
        if (n == cap) {
            cap *= 2;
            buf = (char *)realloc(buf, cap);
        }
    }
    pclose(p);
    if (buf) buf[n] = '\0';
    if (len) *len = n;
    return buf;
}

/* Fetch one target as a third-party client would (no INCR). */
static char *fetch_target(const char *target, size_t *len_out) {
    Window w = XCreateSimpleWindow(D, DefaultRootWindow(D), 0, 0, 1, 1, 0, 0, 0);
    Atom prop = XInternAtom(D, "E2E_PROP", False);
    XConvertSelection(D, XInternAtom(D, "CLIPBOARD", False), XInternAtom(D, target, False), prop,
                      w, CurrentTime);
    XFlush(D);
    XEvent ev;
    char *out = NULL;
    int64_t end = now_ms() + 2000;
    while (now_ms() < end) {
        if (XCheckTypedWindowEvent(D, w, SelectionNotify, &ev)) {
            if (ev.xselection.property != None) {
                Atom type;
                int fmt;
                unsigned long n, after;
                unsigned char *data = NULL;
                XGetWindowProperty(D, w, prop, 0, 1 << 20, True, AnyPropertyType, &type, &fmt, &n,
                                   &after, &data);
                size_t unit = fmt == 32 ? sizeof(long) : 1;
                out = (char *)malloc(n * unit + 1);
                memcpy(out, data, n * unit);
                out[n * unit] = '\0';
                if (len_out) *len_out = n * unit;
                XFree(data);
            }
            break;
        }
        usleep(5000);
    }
    XDestroyWindow(D, w);
    return out;
}

static bool targets_contain(const char *name) {
    size_t len = 0;
    char *raw = fetch_target("TARGETS", &len);
    bool found = false;
    for (size_t i = 0; raw && i < len / sizeof(long); i++) {
        char *nm = XGetAtomName(D, ((Atom *)raw)[i]);
        if (nm && strcmp(nm, name) == 0) found = true;
        if (nm) XFree(nm);
    }
    free(raw);
    return found;
}

static void test_clipboard(void) {
    bool have_xsel = system("command -v xsel >/dev/null 2>&1") == 0;

    const char *txt = "olá TailRemote ✓";
    CHECK(tr_clipboard_write("text/plain;charset=utf-8", (const uint8_t *)txt, strlen(txt)) == 0);
    size_t n = 0;
    char *got = fetch_target("UTF8_STRING", &n);
    CHECK(got && strcmp(got, txt) == 0);
    free(got);
    CHECK(targets_contain("text/plain;charset=utf-8"));
    if (have_xsel) {
        got = run_cmd("xsel -b -o", &n);
        CHECK(got && strcmp(got, txt) == 0);
        free(got);
    }

    char mime[128] = {0};
    uint8_t *data = NULL;
    size_t len = 0;
    CHECK(tr_clipboard_read(mime, sizeof(mime), &data, &len) == 0);
    CHECK(data && len == strlen(txt) && memcmp(data, txt, len) == 0);
    CHECK(strcmp(mime, "text/plain;charset=utf-8") == 0);
    free(data);

    /* Files: Nemo reads x-special/gnome-copied-files. */
    const char *uris = "file:///tmp/a%20b.txt\r\nfile:///tmp/c.png\r\n";
    CHECK(tr_clipboard_write("text/uri-list", (const uint8_t *)uris, strlen(uris)) == 0);
    got = fetch_target("x-special/gnome-copied-files", &n);
    CHECK(got && strcmp(got, "copy\nfile:///tmp/a%20b.txt\nfile:///tmp/c.png") == 0);
    free(got);
    got = fetch_target("text/uri-list", &n);
    CHECK(got && strcmp(got, uris) == 0);
    free(got);

    /* HTML */
    const char *html = "<b>hi</b>";
    CHECK(tr_clipboard_write("text/html", (const uint8_t *)html, strlen(html)) == 0);
    got = fetch_target("text/html", &n);
    CHECK(got && strcmp(got, html) == 0);
    free(got);

    if (!have_xsel) {
        printf("  clipboard: xsel missing, foreign-owner/INCR cases skipped\n");
        return;
    }

    /* Large payload served via INCR to a third-party reader. */
    size_t big = 3 * 1024 * 1024 + 17;
    char *blob = (char *)malloc(big + 1);
    for (size_t i = 0; i < big; i++) blob[i] = (char)('a' + (i % 26));
    blob[big] = '\0';
    CHECK(tr_clipboard_write("text/plain;charset=utf-8", (const uint8_t *)blob, big) == 0);
    got = run_cmd("xsel -b -o", &n);
    CHECK(got && n == big && memcmp(got, blob, big) == 0);
    free(got);

    /* Foreign owner (xsel) -> our reader, small and large (INCR). */
    CHECK(system("printf 'from xsel' | xsel -b -i") == 0);
    usleep(200000);
    memset(mime, 0, sizeof(mime));
    CHECK(tr_clipboard_read(mime, sizeof(mime), &data, &len) == 0);
    CHECK(data && len == 9 && memcmp(data, "from xsel", 9) == 0);
    free(data);

    char path[] = "/tmp/tr-x11-clip-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    if (fd >= 0) {
        CHECK(write(fd, blob, big) == (ssize_t)big);
        close(fd);
        char cmd[256];
        snprintf(cmd, sizeof(cmd), "xsel -b -i < %s", path);
        CHECK(system(cmd) == 0);
        usleep(300000);
        CHECK(tr_clipboard_read(mime, sizeof(mime), &data, &len) == 0);
        CHECK(data && len == big && memcmp(data, blob, big) == 0);
        free(data);
        unlink(path);
    }
    free(blob);

    /* Hub "Copy link": spawns xclip/xsel, the copy must outlive the call. */
    const char *link = "https://host.example.ts.net:7443/?copy-test";
    CHECK(tr_omarchy_copy_text(link));
    usleep(300000);
    got = run_cmd("xsel -b -o", &n);
    CHECK(got && strcmp(got, link) == 0);
    free(got);

    /* Taking ownership back from xsel works. */
    CHECK(tr_clipboard_write("text/plain;charset=utf-8", (const uint8_t *)"back", 4) == 0);
    got = run_cmd("xsel -b -o", &n);
    CHECK(got && strcmp(got, "back") == 0);
    free(got);
    printf("  clipboard: ok (xsel interop + INCR %zu bytes)\n", big);
}

/* ---------------- drop target ---------------- */

static void set_class(Window w, const char *res_name, const char *res_class) {
    XClassHint ch = {(char *)res_name, (char *)res_class};
    XSetClassHint(D, w, &ch);
}

static void test_drop_target(void) {
    char tmpl[] = "/tmp/tr-x11-e2e-home-XXXXXX";
    char *home = mkdtemp(tmpl);
    char desk[PATH_MAX + 16];
    snprintf(desk, sizeof(desk), "%s/Desktop", home);
    mkdir(desk, 0700);
    char *old_home = getenv("HOME") ? strdup(getenv("HOME")) : NULL;
    setenv("HOME", home, 1);

    Window root = DefaultRootWindow(D);
    Window desktop = make_window(0, 0, SW, SH, 0x336699, true);
    Atom wtype = XInternAtom(D, "_NET_WM_WINDOW_TYPE", False);
    Atom wdesk = XInternAtom(D, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
    XChangeProperty(D, desktop, wtype, XA_ATOM, 32, PropModeReplace, (unsigned char *)&wdesk, 1);

    Window nemo = make_window(100, 100, 300, 200, 0xEEEEEE, true);
    set_class(nemo, "nemo", "Nemo");
    XStoreName(D, nemo, "Downloads");
    Window editor = make_window(500, 100, 300, 200, 0xEEEEEE, true);
    set_class(editor, "gedit", "Gedit");
    Atom utf8 = XInternAtom(D, "UTF8_STRING", False);
    const char *title = "notes.txt — Editor";
    XChangeProperty(D, editor, XInternAtom(D, "_NET_WM_NAME", False), utf8, 8, PropModeReplace,
                    (const unsigned char *)title, (int)strlen(title));
    Window hidden = make_window(500, 400, 200, 100, 0xEEEEEE, true);
    set_class(hidden, "nemo", "Nemo");
    Atom st_hidden = XInternAtom(D, "_NET_WM_STATE_HIDDEN", False);
    XChangeProperty(D, hidden, XInternAtom(D, "_NET_WM_STATE", False), XA_ATOM, 32,
                    PropModeReplace, (unsigned char *)&st_hidden, 1);

    Window stack[4] = {desktop, nemo, editor, hidden};
    XChangeProperty(D, root, XInternAtom(D, "_NET_CLIENT_LIST_STACKING", False), XA_WINDOW, 32,
                    PropModeReplace, (unsigned char *)stack, 4);
    long cur = 0;
    XChangeProperty(D, root, XInternAtom(D, "_NET_CURRENT_DESKTOP", False), XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&cur, 1);
    XSync(D, False);

    tr_drop_target_t t;
    double sx = (double)SW, sy = (double)SH;
    CHECK(tr_drop_target_probe(200 / sx, 200 / sy, NULL, &t) == 0);
    CHECK(t.kind == TR_DROP_KIND_APP && strcmp(t.label, "Nemo") == 0);
    CHECK(tr_drop_target_probe(600 / sx, 150 / sy, NULL, &t) == 0);
    CHECK(t.kind == TR_DROP_KIND_APP && strcmp(t.label, title) == 0);
    CHECK(tr_drop_target_probe(600 / sx, 450 / sy, NULL, &t) == 0); /* hidden -> desktop below */
    CHECK(t.kind == TR_DROP_KIND_FOLDER && strcmp(t.label, "Desktop") == 0);
    CHECK(tr_drop_target_probe(0.95, 0.95, NULL, &t) == 0);
    CHECK(t.kind == TR_DROP_KIND_FOLDER);

    XDeleteProperty(D, root, XInternAtom(D, "_NET_CLIENT_LIST_STACKING", False));
    XSync(D, False);
    CHECK(tr_drop_target_probe(0.5, 0.5, NULL, &t) == 0 && t.kind == TR_DROP_KIND_DEFAULT);

    double nx, ny;
    char od[64];
    CHECK(tr_drop_target_resolve_tracked_window("0x1", 1, 1, 10, 10, &nx, &ny, od, sizeof(od)) != 0);
    CHECK(tr_wayland_dnd_drop(0.5, 0.5, NULL, "file:///x\r\n", 11) == TR_WL_DND_UNAVAILABLE);

    XDestroyWindow(D, desktop);
    XDestroyWindow(D, nemo);
    XDestroyWindow(D, editor);
    XDestroyWindow(D, hidden);
    XSync(D, False);
    if (old_home) {
        setenv("HOME", old_home, 1);
        free(old_home);
    }
    rmdir(desk);
    rmdir(home);
}

/* ---------------- text typing (soft keyboard / IME) ---------------- */

static void test_text(void) {
    Window w = make_window(0, 0, SW, SH, 0x101010, true);
    XSetInputFocus(D, w, RevertToParent, CurrentTime);
    XSync(D, False);
    drain(w);
    tr_input_t *in = tr_input_create();

    /* Characters on the layout: exact keysyms, Shift where needed. */
    const char *plain = "Ab1 !\n";
    const KeySym want[] = {XK_A, XK_b, XK_1, XK_space, XK_exclam, XK_Return};
    tr_input_text(in, plain);
    XSync(D, False);
    usleep(50000);
    XEvent ev;
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        KeySym got = NoSymbol;
        while (next_event(w, KeyPress, &ev, 1000)) {
            int level = (ev.xkey.state & ShiftMask) ? 1 : 0;
            got = XkbKeycodeToKeysym(D, (KeyCode)ev.xkey.keycode, 0, level);
            if (!IsModifierKey(got)) break;
        }
        if (got != want[i]) fprintf(stderr, "  text[%zu]: got 0x%lx want 0x%lx\n", i, got, want[i]);
        CHECK(got == want[i]);
    }
    drain(w);

    /* Caps Lock on: lowercase 'a' must be typed with Shift to stay lowercase. */
    XkbLockModifiers(D, XkbUseCoreKbd, LockMask, LockMask);
    XSync(D, False);
    tr_input_text(in, "a");
    bool ok_caps = false;
    while (next_event(w, KeyPress, &ev, 1000)) {
        KeySym k = XkbKeycodeToKeysym(D, (KeyCode)ev.xkey.keycode, 0, 0);
        if (k == XK_a) { ok_caps = (ev.xkey.state & ShiftMask) && (ev.xkey.state & LockMask); break; }
    }
    CHECK(ok_caps);
    XkbLockModifiers(D, XkbUseCoreKbd, LockMask, 0);
    XSync(D, False);
    drain(w);

    /* Off-layout characters go through a temporarily bound spare keycode. */
    int minkc = 0, maxkc = 0, per = 0;
    XDisplayKeycodes(D, &minkc, &maxkc);
    tr_input_text(in, "\xC3\xA7\xC3\xA3\xE2\x82\xAC"); /* ç ã € */
    XSync(D, False);
    usleep(100000);
    int scratch_presses = 0;
    while (next_event(w, KeyPress, &ev, 500)) {
        KeySym *m = XGetKeyboardMapping(D, (KeyCode)ev.xkey.keycode, 1, &per);
        bool now_empty = m && m[0] == NoSymbol;
        if (m) XFree(m);
        if (now_empty) scratch_presses++;
    }
    CHECK(scratch_presses == 3);
    /* Mapping restored: no keycode is left bound to the euro sign. */
    CHECK(XKeysymToKeycode(D, 0x010020AC) == 0);
    CHECK(XKeysymToKeycode(D, XK_ccedilla) == 0);

    tr_input_destroy(in);
    XDestroyWindow(D, w);
    XSync(D, False);
    printf("  text: layout keys + caps + %d spare-keycode chars\n", scratch_presses);
}

/* ---------------- accents with real layouts (us altgr-intl, br) ---------------- */

/* Rebuild the typed text from key presses (incl. dead key + base) in the active group. */
static size_t decode_presses(Window w, uint32_t *out, size_t cap, int *spare_hits) {
    static const struct { KeySym dead; char base; uint32_t cp; } comp[] = {
        {XK_dead_acute, 'a', 0xE1}, {XK_dead_tilde, 'a', 0xE3}, {XK_dead_circumflex, 'e', 0xEA},
        {XK_dead_acute, 'o', 0xF3}, {XK_dead_cedilla, 'c', 0xE7}, {XK_dead_grave, 'a', 0xE0},
        {XK_dead_tilde, 'o', 0xF5}, {XK_dead_circumflex, 'a', 0xE2}, {XK_dead_acute, 'e', 0xE9},
    };
    XkbStateRec st;
    XkbGetState(D, XkbUseCoreKbd, &st);
    size_t n = 0;
    KeySym pending_dead = NoSymbol;
    XEvent ev;
    while (n < cap && next_event(w, KeyPress, &ev, 400)) {
        KeySym base0 = XkbKeycodeToKeysym(D, (KeyCode)ev.xkey.keycode, st.group, 0);
        if (IsModifierKey(base0) || base0 == XK_ISO_Level3_Shift) continue; /* Shift / AltGr */
        int level = ((ev.xkey.state & ShiftMask) ? 1 : 0) + ((ev.xkey.state & Mod5Mask) ? 2 : 0);
        KeySym ks = XkbKeycodeToKeysym(D, (KeyCode)ev.xkey.keycode, st.group, level);
        if (ks == NoSymbol) { (*spare_hits)++; continue; }
        if (IsModifierKey(ks) || ks == XK_ISO_Level3_Shift) continue;
        if (ks >= XK_dead_grave && ks <= XK_dead_greek) { pending_dead = ks; continue; }
        uint32_t cp = ks < 0x100 ? (uint32_t)ks : ((ks & 0xFF000000u) == 0x01000000u ? (uint32_t)(ks & 0xFFFFFF) : 0);
        if (pending_dead != NoSymbol) {
            uint32_t c2 = 0;
            for (size_t i = 0; i < sizeof(comp) / sizeof(comp[0]); i++)
                if (comp[i].dead == pending_dead && (uint32_t)comp[i].base == cp) c2 = comp[i].cp;
            cp = c2 ? c2 : cp;
            pending_dead = NoSymbol;
        }
        out[n++] = cp;
    }
    return n;
}

static void test_accents_layout(const char *layout, const char *variant) {
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "setxkbmap -display \"%s\" -layout %s %s%s 2>/dev/null",
             getenv("DISPLAY"), layout, variant[0] ? "-variant " : "", variant);
    if (system(cmd) != 0) {
        printf("  accents %s(%s): setxkbmap unavailable, skipped\n", layout, variant);
        return;
    }
    usleep(200000);
    Window w = make_window(0, 0, SW, SH, 0x101010, true);
    XSetInputFocus(D, w, RevertToParent, CurrentTime);
    XSync(D, False);
    drain(w);
    tr_input_t *in = tr_input_create();
    /* "olá ação ê" */
    const char *txt = "ol\xC3\xA1 a\xC3\xA7\xC3\xA3o \xC3\xAA";
    const uint32_t want[] = {'o', 'l', 0xE1, ' ', 'a', 0xE7, 0xE3, 'o', ' ', 0xEA};
    tr_input_text(in, txt);
    XSync(D, False);
    usleep(100000);
    uint32_t got[32];
    int spare = 0;
    size_t n = decode_presses(w, got, 32, &spare);
    bool same = n == sizeof(want) / sizeof(want[0]);
    for (size_t i = 0; same && i < n; i++) same = got[i] == want[i];
    if (!same) {
        fprintf(stderr, "  accents %s(%s): got", layout, variant);
        for (size_t i = 0; i < n; i++) fprintf(stderr, " %04x", got[i]);
        fprintf(stderr, "\n");
    }
    CHECK(same);
    CHECK(spare == 0); /* no temporary remapping needed on these layouts */
    tr_input_destroy(in);
    XDestroyWindow(D, w);
    XSync(D, False);
    printf("  accents %s(%s): %zu chars with real keys, spare=%d\n", layout, variant, n, spare);
}

static void test_accents(void) {
    test_accents_layout("us", "altgr-intl");
    test_accents_layout("br", "");
    /* Restore the default layout for the following tests. */
    if (system("setxkbmap -layout us 2>/dev/null") != 0) fprintf(stderr, "  could not restore us layout\n");
}

/* ---------------- multi-monitor ---------------- */

static void test_multi_monitor(void) {
    Window root = DefaultRootWindow(D);
    int half = SW / 2;
    XRRMonitorInfo *a = XRRAllocateMonitor(D, 0), *b = XRRAllocateMonitor(D, 0);
    a->name = XInternAtom(D, "LEFT-1", False);
    a->x = 0; a->y = 0; a->width = half; a->height = SH; a->mwidth = 300; a->mheight = 200;
    a->primary = True; a->noutput = 0;
    b->name = XInternAtom(D, "RIGHT-1", False);
    b->x = half; b->y = 0; b->width = SW - half; b->height = SH; b->mwidth = 300; b->mheight = 200;
    b->primary = False; b->noutput = 0;
    XRRSetMonitor(D, root, a);
    XRRSetMonitor(D, root, b);
    XSync(D, False);

    tr_display_t ds[8];
    int n = tr_capture_list_displays(ds, 8);
    int li = -1, ri = -1;
    for (int i = 0; i < n; i++) {
        if (strcmp(ds[i].id, "LEFT-1") == 0) li = i;
        if (strcmp(ds[i].id, "RIGHT-1") == 0) ri = i;
    }
    CHECK(li >= 0 && ri >= 0);
    if (li < 0 || ri < 0) goto out;
    CHECK(ds[li].primary && !ds[ri].primary);
    CHECK(ds[ri].x == half && ds[ri].width == SW - half);

    /* Capture of RIGHT-1 only: a green window on the right shows at its local origin. */
    sink_t s;
    memset(&s, 0, sizeof(s));
    pthread_mutex_init(&s.mu, NULL);
    Window g = make_window(half + 10, 10, 80, 60, 0x00FF00, true);
    tr_capture_t *cap = tr_capture_create("RIGHT-1", 30, on_frame, &s);
    CHECK(cap && tr_capture_start(cap) == 0);
    CHECK(wait_pixel(&s, 40, 30, 0x00FF00, 2000));
    CHECK(s.w == (uint32_t)(SW - half) && s.h == (uint32_t)SH);
    tr_capture_destroy(cap);
    XDestroyWindow(D, g);
    free(s.px);

    /* Input targeted at RIGHT-1: (0,0) lands at its origin, (1,1) at its far corner. */
    tr_input_t *in = tr_input_create_for_display("RIGHT-1");
    Window rr, cr;
    int rx, ry, wx, wy;
    unsigned mask;
    tr_input_mouse_move(in, 0.0, 0.0);
    XSync(D, False);
    usleep(30000);
    XQueryPointer(D, root, &rr, &cr, &rx, &ry, &wx, &wy, &mask);
    CHECK(rx == half && ry == 0);
    tr_input_mouse_move(in, 1.0, 1.0);
    XSync(D, False);
    usleep(30000);
    XQueryPointer(D, root, &rr, &cr, &rx, &ry, &wx, &wy, &mask);
    CHECK(rx == SW - 1 && ry == SH - 1);
    tr_input_set_output(in, "LEFT-1");
    tr_input_mouse_move(in, 1.0, 0.0);
    XSync(D, False);
    usleep(30000);
    XQueryPointer(D, root, &rr, &cr, &rx, &ry, &wx, &wy, &mask);
    CHECK(rx == half - 1 && ry == 0);
    tr_input_destroy(in);
    printf("  monitors: LEFT-1 + RIGHT-1 (%d px each)\n", half);
out:
    XRRDeleteMonitor(D, root, a->name);
    XRRDeleteMonitor(D, root, b->name);
    XSync(D, False);
    XRRFreeMonitors(a);
    XRRFreeMonitors(b);
}

int main(void) {
    const char *dpy = getenv("DISPLAY");
    if (!dpy || !dpy[0]) {
        fprintf(stderr, "test_x11_e2e: DISPLAY not set (run via run_x11_e2e.sh)\n");
        return 77;
    }
    if (!getenv("TR_X11_E2E_XVFB") && !getenv("TR_X11_E2E_ALLOW_LIVE")) {
        fprintf(stderr, "test_x11_e2e: refusing to inject input into a live session; "
                        "use run_x11_e2e.sh\n");
        return 77;
    }
    D = tr_x11_open_display();
    if (!D) {
        fprintf(stderr, "test_x11_e2e: cannot open %s\n", dpy);
        return 1;
    }
    SW = DisplayWidth(D, DefaultScreen(D));
    SH = DisplayHeight(D, DefaultScreen(D));

    struct { const char *name; void (*fn)(void); } tests[] = {
        {"displays", test_displays}, {"capture", test_capture}, {"input", test_input},
        {"clipboard", test_clipboard}, {"drop_target", test_drop_target},
        {"multi_monitor", test_multi_monitor}, {"text", test_text},
        {"accents", test_accents},
    };
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        int before = g_fail;
        printf("[%s]\n", tests[i].name);
        fflush(stdout);
        tests[i].fn();
        printf("  -> %s\n", g_fail == before ? "PASS" : "FAIL");
    }
    XCloseDisplay(D);
    if (g_fail) {
        fprintf(stderr, "test_x11_e2e: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("test_x11_e2e: OK\n");
    return 0;
}
