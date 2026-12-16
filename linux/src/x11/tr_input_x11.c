/*
 * X11 input injection backend (XTest) implementing include/tr_input.h
 * pointer/keyboard/idle functions.
 *
 * Keys arrive as DOM KeyboardEvent.code (physical position), are mapped to
 * Linux evdev keycodes and sent as X keycodes (evdev + 8), so the host's own
 * keyboard layout applies, matching the Wayland virtual-keyboard behaviour.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_input.h"
#include "input/tr_dom_keycode.h"
#include "tr_x11.h"

#include <X11/Xlib.h>
#include <X11/XKBlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/extensions/XTest.h>

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum {
    EV_LEFTCTRL = 29, EV_LEFTSHIFT = 42, EV_RIGHTSHIFT = 54, EV_LEFTALT = 56,
    EV_RIGHTCTRL = 97, EV_RIGHTALT = 100, EV_LEFTMETA = 125, EV_RIGHTMETA = 126,
};

#define WHEEL_STEP_PX 80.0

struct tr_input {
    pthread_mutex_t lock;
    Display *dpy;
    bool xtest_ok;
    char display_id[64];
    tr_display_t mon;
    bool mon_valid;
    struct timespec mon_ts;
    uint32_t held_buttons;
    uint64_t pressed[4];
    double wheel_acc_x;
    double wheel_acc_y;

    pthread_t idle_thread;
    bool idle_thread_started;
    bool idle_active;
    bool idle_stop;
    pthread_cond_t idle_cv;
};

static bool bit_get(const uint64_t b[4], uint32_t k) {
    return k < 256 && (b[k >> 6] & (1ULL << (k & 63u)));
}
static void bit_set(uint64_t b[4], uint32_t k, bool on) {
    if (k >= 256) return;
    if (on) b[k >> 6] |= 1ULL << (k & 63u);
    else b[k >> 6] &= ~(1ULL << (k & 63u));
}

static double ts_elapsed_s(const struct timespec *a) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)(now.tv_sec - a->tv_sec) + (double)(now.tv_nsec - a->tv_nsec) / 1e9;
}

static void refresh_monitor_locked(struct tr_input *in, bool force) {
    if (!force && in->mon_valid && ts_elapsed_s(&in->mon_ts) < 2.0) return;
    tr_display_t m;
    if (tr_x11_resolve_display(in->display_id[0] ? in->display_id : NULL, &m)) {
        in->mon = m;
        in->mon_valid = true;
    }
    clock_gettime(CLOCK_MONOTONIC, &in->mon_ts);
}

static void send_key_locked(struct tr_input *in, uint32_t evdev, bool down) {
    if (!in->xtest_ok) return;
    XTestFakeKeyEvent(in->dpy, evdev + 8u, down ? True : False, CurrentTime);
}

tr_input_t *tr_input_create_for_display(const char *display_id) {
    struct tr_input *in = (struct tr_input *)calloc(1, sizeof(*in));
    if (!in) return NULL;
    pthread_mutex_init(&in->lock, NULL);
    pthread_cond_init(&in->idle_cv, NULL);
    if (display_id && display_id[0]) {
        snprintf(in->display_id, sizeof(in->display_id), "%s", display_id);
    }
    in->dpy = tr_x11_open_display();
    if (in->dpy) {
        int ev = 0, er = 0, maj = 0, min = 0;
        in->xtest_ok = XTestQueryExtension(in->dpy, &ev, &er, &maj, &min) != 0;
        /* Keep injecting even if a local grab is active (e.g. a menu is open). */
        if (in->xtest_ok) XTestGrabControl(in->dpy, True);
    }
    if (!in->xtest_ok) {
        fprintf(stderr, "[input-x11] XTest unavailable; remote input disabled\n");
    }
    return in;
}

tr_input_t *tr_input_create(void) {
    return tr_input_create_for_display(NULL);
}

void tr_input_set_output(tr_input_t *in, const char *display_id) {
    if (!in) return;
    pthread_mutex_lock(&in->lock);
    snprintf(in->display_id, sizeof(in->display_id), "%s", display_id ? display_id : "");
    refresh_monitor_locked(in, true);
    pthread_mutex_unlock(&in->lock);
}

void tr_input_mouse_move(tr_input_t *in, double nx, double ny) {
    if (!in) return;
    if (!isfinite(nx)) nx = 0.0;
    if (!isfinite(ny)) ny = 0.0;
    nx = nx < 0 ? 0 : (nx > 1 ? 1 : nx);
    ny = ny < 0 ? 0 : (ny > 1 ? 1 : ny);
    pthread_mutex_lock(&in->lock);
    refresh_monitor_locked(in, false);
    if (in->xtest_ok && in->mon_valid) {
        int x = in->mon.x + (int)lround(nx * (double)(in->mon.width - 1));
        int y = in->mon.y + (int)lround(ny * (double)(in->mon.height - 1));
        XTestFakeMotionEvent(in->dpy, -1, x, y, CurrentTime);
        XFlush(in->dpy);
    }
    pthread_mutex_unlock(&in->lock);
}

static unsigned dom_button_to_x(uint32_t idx) {
    switch (idx) {
    case 0: return 1; /* left */
    case 1: return 2; /* middle */
    case 2: return 3; /* right */
    case 3: return 8; /* back */
    case 4: return 9; /* forward */
    default: return 0;
    }
}

void tr_input_mouse_button(tr_input_t *in, uint32_t button_index, bool down) {
    if (!in) return;
    unsigned b = dom_button_to_x(button_index);
    if (!b) return;
    pthread_mutex_lock(&in->lock);
    if (in->xtest_ok) {
        if (down) in->held_buttons |= 1u << button_index;
        else in->held_buttons &= ~(1u << button_index);
        XTestFakeButtonEvent(in->dpy, b, down ? True : False, CurrentTime);
        XFlush(in->dpy);
    }
    pthread_mutex_unlock(&in->lock);
}

static void click_button_n(Display *dpy, unsigned b, int n) {
    for (int i = 0; i < n; i++) {
        XTestFakeButtonEvent(dpy, b, True, CurrentTime);
        XTestFakeButtonEvent(dpy, b, False, CurrentTime);
    }
}

void tr_input_mouse_wheel(tr_input_t *in, double dx, double dy) {
    if (!in) return;
    if (!isfinite(dx)) dx = 0;
    if (!isfinite(dy)) dy = 0;
    if (dx == 0 && dy == 0) return;
    if (fabs(dx) > 10000) dx = dx > 0 ? 10000 : -10000;
    if (fabs(dy) > 10000) dy = dy > 0 ? 10000 : -10000;
    pthread_mutex_lock(&in->lock);
    if (in->xtest_ok) {
        in->wheel_acc_x += dx;
        in->wheel_acc_y += dy;
        int ny = (int)(in->wheel_acc_y / WHEEL_STEP_PX);
        int nx = (int)(in->wheel_acc_x / WHEEL_STEP_PX);
        in->wheel_acc_y -= ny * WHEEL_STEP_PX;
        in->wheel_acc_x -= nx * WHEEL_STEP_PX;
        /* X core buttons: 4 up, 5 down, 6 left, 7 right. Positive dy = scroll down. */
        if (ny > 0) click_button_n(in->dpy, 5, ny);
        if (ny < 0) click_button_n(in->dpy, 4, -ny);
        if (nx > 0) click_button_n(in->dpy, 7, nx);
        if (nx < 0) click_button_n(in->dpy, 6, -nx);
        XFlush(in->dpy);
    }
    pthread_mutex_unlock(&in->lock);
}

static bool any_pressed(const uint64_t b[4], uint32_t k1, uint32_t k2) {
    return bit_get(b, k1) || bit_get(b, k2);
}

static bool is_modifier(uint32_t k) {
    return k == EV_LEFTCTRL || k == EV_RIGHTCTRL || k == EV_LEFTSHIFT || k == EV_RIGHTSHIFT ||
           k == EV_LEFTALT || k == EV_RIGHTALT || k == EV_LEFTMETA || k == EV_RIGHTMETA;
}

void tr_input_key(tr_input_t *in, const char *dom_code, bool down, uint8_t mods) {
    if (!in || !dom_code) return;
    uint32_t kc = tr_dom_code_to_evdev(dom_code);
    if (!kc) return;
    pthread_mutex_lock(&in->lock);
    if (in->xtest_ok) {
        /* The browser reports modifier state with every key. If the viewer
         * holds a modifier we never saw go down (focus switch, OS shortcut),
         * press it for the duration of this key so shortcuts still work. */
        uint32_t temp[4];
        int ntemp = 0;
        if (down && !is_modifier(kc)) {
            if ((mods & TR_MOD_CTRL) && !any_pressed(in->pressed, EV_LEFTCTRL, EV_RIGHTCTRL))
                temp[ntemp++] = EV_LEFTCTRL;
            if ((mods & TR_MOD_SHIFT) && !any_pressed(in->pressed, EV_LEFTSHIFT, EV_RIGHTSHIFT))
                temp[ntemp++] = EV_LEFTSHIFT;
            if ((mods & TR_MOD_ALT) && !any_pressed(in->pressed, EV_LEFTALT, EV_RIGHTALT))
                temp[ntemp++] = EV_LEFTALT;
            if ((mods & TR_MOD_META) && !any_pressed(in->pressed, EV_LEFTMETA, EV_RIGHTMETA))
                temp[ntemp++] = EV_LEFTMETA;
        }
        for (int i = 0; i < ntemp; i++) send_key_locked(in, temp[i], true);
        send_key_locked(in, kc, down);
        bit_set(in->pressed, kc, down);
        for (int i = ntemp - 1; i >= 0; i--) send_key_locked(in, temp[i], false);
        XFlush(in->dpy);
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_input_release_all(tr_input_t *in) {
    if (!in) return;
    pthread_mutex_lock(&in->lock);
    if (in->xtest_ok) {
        for (uint32_t i = 0; i <= 4; i++) {
            if (in->held_buttons & (1u << i)) {
                XTestFakeButtonEvent(in->dpy, dom_button_to_x(i), False, CurrentTime);
            }
        }
        in->held_buttons = 0;
        for (uint32_t k = 0; k < 256; k++) {
            if (bit_get(in->pressed, k)) {
                send_key_locked(in, k, false);
                bit_set(in->pressed, k, false);
            }
        }
        in->wheel_acc_x = in->wheel_acc_y = 0;
        XFlush(in->dpy);
    }
    pthread_mutex_unlock(&in->lock);
}

/* ---------------- UTF-8 text (soft keyboards, IME) ---------------- */

/* Decode one UTF-8 sequence; returns bytes consumed (0 at end), cp=0xFFFD on error. */
static size_t utf8_next(const unsigned char *s, uint32_t *cp) {
    if (!s[0]) return 0;
    if (s[0] < 0x80) { *cp = s[0]; return 1; }
    int n = (s[0] & 0xE0) == 0xC0 ? 2 : (s[0] & 0xF0) == 0xE0 ? 3 : (s[0] & 0xF8) == 0xF0 ? 4 : 0;
    if (!n) { *cp = 0xFFFD; return 1; }
    uint32_t v = s[0] & (0x7F >> n);
    for (int i = 1; i < n; i++) {
        if ((s[i] & 0xC0) != 0x80) { *cp = 0xFFFD; return (size_t)i; }
        v = (v << 6) | (s[i] & 0x3F);
    }
    *cp = v;
    return (size_t)n;
}

uint32_t tr_x11_codepoint_to_keysym(uint32_t cp) {
    switch (cp) {
    case '\n': case '\r': return XK_Return;
    case '\t': return XK_Tab;
    case '\b': return XK_BackSpace;
    case 0x1B: return XK_Escape;
    case 0x7F: return XK_Delete;
    default: break;
    }
    if (cp < 0x20) return NoSymbol;
    if (cp < 0x100) return (KeySym)cp;            /* Latin-1 keysyms == code points */
    return (KeySym)(0x01000000u | cp);           /* X11 Unicode keysym */
}

/* Find a keycode producing ks in the active group. Levels: 0 plain, 1 Shift,
 * 2 AltGr (ISO_Level3_Shift), 3 Shift+AltGr; AltGr levels only if the layout
 * has an AltGr key. Prefers the lowest level. */
static bool find_key(Display *d, KeySym ks, unsigned group, KeyCode *kc_out, int *level_out) {
    int minkc = 0, maxkc = 0;
    XDisplayKeycodes(d, &minkc, &maxkc);
    int max_level = XKeysymToKeycode(d, XK_ISO_Level3_Shift) ? 4 : 2;
    for (int level = 0; level < max_level; level++) {
        for (int kc = minkc; kc <= maxkc; kc++) {
            if (XkbKeycodeToKeysym(d, (KeyCode)kc, group, level) == ks) {
                *kc_out = (KeyCode)kc;
                *level_out = level;
                return true;
            }
        }
    }
    /* Latin-1 / Unicode aliases: the layout may list the named keysym. */
    if ((ks & 0xFF000000u) == 0x01000000u && (ks & 0xFFFFFFu) < 0x100) {
        return find_key(d, ks & 0xFFu, group, kc_out, level_out);
    }
    return false;
}

/* Accented Latin letters as dead key + base letter, so layouts with dead keys
 * (us altgr-intl, br abnt2, us intl...) type them with real keys. */
static bool dead_key_for(uint32_t cp, KeySym *dead, uint32_t *base) {
    static const struct { uint32_t cp; KeySym dead; char base; } k[] = {
        {0xE0, XK_dead_grave, 'a'}, {0xE1, XK_dead_acute, 'a'}, {0xE2, XK_dead_circumflex, 'a'},
        {0xE3, XK_dead_tilde, 'a'}, {0xE4, XK_dead_diaeresis, 'a'}, {0xE7, XK_dead_cedilla, 'c'},
        {0xE8, XK_dead_grave, 'e'}, {0xE9, XK_dead_acute, 'e'}, {0xEA, XK_dead_circumflex, 'e'},
        {0xEB, XK_dead_diaeresis, 'e'}, {0xEC, XK_dead_grave, 'i'}, {0xED, XK_dead_acute, 'i'},
        {0xEE, XK_dead_circumflex, 'i'}, {0xEF, XK_dead_diaeresis, 'i'}, {0xF1, XK_dead_tilde, 'n'},
        {0xF2, XK_dead_grave, 'o'}, {0xF3, XK_dead_acute, 'o'}, {0xF4, XK_dead_circumflex, 'o'},
        {0xF5, XK_dead_tilde, 'o'}, {0xF6, XK_dead_diaeresis, 'o'}, {0xF9, XK_dead_grave, 'u'},
        {0xFA, XK_dead_acute, 'u'}, {0xFB, XK_dead_circumflex, 'u'}, {0xFC, XK_dead_diaeresis, 'u'},
        {0xFD, XK_dead_acute, 'y'}, {0xFF, XK_dead_diaeresis, 'y'},
    };
    bool upper = cp >= 0xC0 && cp <= 0xDE && cp != 0xD7;
    uint32_t lc = upper ? cp + 0x20 : cp;
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        if (k[i].cp == lc) {
            *dead = k[i].dead;
            *base = upper ? (uint32_t)(k[i].base - 0x20) : (uint32_t)k[i].base;
            return true;
        }
    }
    return false;
}

static KeyCode find_scratch_keycode(Display *d) {
    int minkc = 0, maxkc = 0, per = 0;
    XDisplayKeycodes(d, &minkc, &maxkc);
    KeySym *map = XGetKeyboardMapping(d, (KeyCode)minkc, maxkc - minkc + 1, &per);
    KeyCode found = 0;
    for (int kc = maxkc; map && kc >= minkc && !found; kc--) {
        bool empty = true;
        for (int i = 0; i < per; i++) empty = empty && map[(kc - minkc) * per + i] == NoSymbol;
        if (empty) found = (KeyCode)kc;
    }
    if (map) XFree(map);
    return found;
}

static void tap(Display *d, KeyCode kc, int level) {
    KeyCode sh = XKeysymToKeycode(d, XK_Shift_L);
    KeyCode l3 = XKeysymToKeycode(d, XK_ISO_Level3_Shift);
    bool shift = level & 1, altgr = level >= 2;
    if (altgr && l3) XTestFakeKeyEvent(d, l3, True, CurrentTime);
    if (shift && sh) XTestFakeKeyEvent(d, sh, True, CurrentTime);
    XTestFakeKeyEvent(d, kc, True, CurrentTime);
    XTestFakeKeyEvent(d, kc, False, CurrentTime);
    if (shift && sh) XTestFakeKeyEvent(d, sh, False, CurrentTime);
    if (altgr && l3) XTestFakeKeyEvent(d, l3, False, CurrentTime);
}

/* Type keysym ks with real keys if the layout has it (directly or as dead key
 * + base); returns false when only the spare-keycode fallback can do it. */
static bool type_with_layout(Display *d, KeySym ks, uint32_t cp, unsigned group, bool caps,
                             int *dead_used) {
    KeyCode kc = 0;
    int level = 0;
    if (find_key(d, ks, group, &kc, &level)) {
        KeySym lo = 0, up = 0;
        XConvertCase(ks, &lo, &up);
        if (caps && lo != up) level ^= 1; /* Caps Lock flips the case of letters */
        tap(d, kc, level);
        return true;
    }
    KeySym dead = NoSymbol;
    uint32_t base = 0;
    KeyCode dkc = 0, bkc = 0;
    int dlevel = 0, blevel = 0;
    if (dead_key_for(cp, &dead, &base) && find_key(d, dead, group, &dkc, &dlevel) &&
        find_key(d, (KeySym)base, group, &bkc, &blevel)) {
        KeySym lo = 0, up = 0;
        XConvertCase((KeySym)base, &lo, &up);
        if (caps && lo != up) blevel ^= 1;
        tap(d, dkc, dlevel);
        tap(d, bkc, blevel);
        (*dead_used)++;
        return true;
    }
    return false;
}

void tr_input_text(tr_input_t *in, const char *utf8) {
    if (!in || !utf8) return;
    pthread_mutex_lock(&in->lock);
    if (!in->xtest_ok) {
        pthread_mutex_unlock(&in->lock);
        return;
    }
    Display *d = in->dpy;
    XkbStateRec st;
    unsigned group = 0;
    bool caps = false;
    if (XkbGetState(d, XkbUseCoreKbd, &st) == Success) {
        group = st.group;
        caps = (st.locked_mods & LockMask) != 0;
    }
    KeyCode scratch = 0;
    const unsigned char *p = (const unsigned char *)utf8;
    size_t n;
    uint32_t cp;
    int typed = 0, spare_used = 0, dead_used = 0;
    while ((n = utf8_next(p, &cp)) > 0 && typed < 4096) {
        p += n;
        KeySym ks = tr_x11_codepoint_to_keysym(cp);
        if (ks == NoSymbol) continue;
        if (type_with_layout(d, ks, cp, group, caps, &dead_used)) {
            /* typed with real keys */
        } else {
            /* Not on the layout (á, ã, €, emoji...): bind it to a free keycode. */
            if (!scratch) scratch = find_scratch_keycode(d);
            if (!scratch) continue;
            spare_used++;
            KeySym syms[2] = {ks, ks};
            XChangeKeyboardMapping(d, scratch, 2, syms, 1);
            XSync(d, False);
            usleep(30000); /* let clients pick up the MappingNotify */
            tap(d, scratch, 0);
            XSync(d, False);
            usleep(30000);
        }
        typed++;
    }
    if (getenv("TR_INPUT_DEBUG")) {
        fprintf(stderr, "[input] text typed=%d (layout keys=%d, dead-key combos=%d, spare keycode=%d, group=%u caps=%d)\n",
                typed, typed - spare_used, dead_used, spare_used, group, (int)caps);
    }
    if (scratch) {
        KeySym none[2] = {NoSymbol, NoSymbol};
        XChangeKeyboardMapping(d, scratch, 2, none, 1);
    }
    XFlush(d);
    pthread_mutex_unlock(&in->lock);
}

/* Idle inhibit: while a viewer is connected, reset the X screensaver timer
 * every 30 s (same mechanism as `xdg-screensaver reset`) so Cinnamon does not
 * blank or lock the screen under the remote user. */
static void *idle_main(void *arg) {
    struct tr_input *in = (struct tr_input *)arg;
    Display *d = tr_x11_open_display();
    pthread_mutex_lock(&in->lock);
    while (!in->idle_stop) {
        if (in->idle_active && d) {
            XResetScreenSaver(d);
            XFlush(d);
        }
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 30;
        pthread_cond_timedwait(&in->idle_cv, &in->lock, &until);
    }
    pthread_mutex_unlock(&in->lock);
    if (d) XCloseDisplay(d);
    return NULL;
}

void tr_input_set_idle_inhibit(tr_input_t *in, bool active) {
    if (!in) return;
    pthread_mutex_lock(&in->lock);
    bool changed = in->idle_active != active;
    in->idle_active = active;
    if (active && !in->idle_thread_started) {
        in->idle_stop = false;
        if (pthread_create(&in->idle_thread, NULL, idle_main, in) == 0) {
            in->idle_thread_started = true;
        }
    } else if (changed) {
        pthread_cond_signal(&in->idle_cv);
    }
    pthread_mutex_unlock(&in->lock);
    if (active && changed) tr_x11_wake_display();
}

void tr_input_destroy(tr_input_t *in) {
    if (!in) return;
    tr_input_release_all(in);
    pthread_mutex_lock(&in->lock);
    bool join = in->idle_thread_started;
    in->idle_stop = true;
    pthread_cond_signal(&in->idle_cv);
    pthread_mutex_unlock(&in->lock);
    if (join) pthread_join(in->idle_thread, NULL);
    if (in->dpy) XCloseDisplay(in->dpy);
    pthread_cond_destroy(&in->idle_cv);
    pthread_mutex_destroy(&in->lock);
    free(in);
}
