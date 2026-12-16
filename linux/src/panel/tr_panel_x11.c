/*
 * X11 Hub window for TailRemote (Linux Mint / Cinnamon / any Xorg session).
 *
 * Same UI as the Wayland panel: the cairo renderer, layout, state, actions,
 * peer discovery and fuzz driver are shared; only the window, the event
 * translation and presentation (XPutImage of the ARGB buffer) live here.
 * X keycodes are evdev + 8, so the TR_KEY_* evdev constants are reused.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_panel_internal.h"
#include "x11/tr_x11.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xresource.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>

#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#define TR_KEY_ESC       1
#define TR_KEY_1         2
#define TR_KEY_9         10
#define TR_KEY_0         11
#define TR_KEY_BACKSPACE 14
#define TR_KEY_Q         16
#define TR_KEY_R         19
#define TR_KEY_ENTER     28
#define TR_KEY_C         46
#define TR_KEY_F5        63
#define TR_KEY_KP7       71
#define TR_KEY_KP9       73
#define TR_KEY_KP4       75
#define TR_KEY_KP6       77
#define TR_KEY_KP1       79
#define TR_KEY_KP3       81
#define TR_KEY_KP0       82
#define TR_KEY_KPENTER   96

typedef struct {
    Display *dpy;
    Window win;
    Atom wm_delete;
    Atom net_wm_moveresize;
    Cursor cur_default;
    Cursor cur_hand;
    bool cursor_is_hand;
    XImage *img;
    uint8_t *pixels;
    int img_w, img_h;
    GC gc;
} x11_win_t;

static volatile sig_atomic_t g_panel_stop = 0;
static void on_panel_signal(int sig) {
    (void)sig;
    g_panel_stop = 1;
}

/* ---------------- shared event handlers (also driven by the fuzzer) ---------------- */

static bool hit_is_interactive(tr_hit_t h) {
    return h.kind != TR_HIT_NONE && h.kind != TR_HIT_HEADER_DRAG;
}

static bool hit_equal(tr_hit_t a, tr_hit_t b) {
    return a.kind == b.kind && a.peer_index == b.peer_index;
}

static void set_cursor(tr_wl_panel_t *p, x11_win_t *xw, bool hand) {
    (void)p;
    if (!xw || !xw->dpy || xw->cursor_is_hand == hand) return;
    xw->cursor_is_hand = hand;
    XDefineCursor(xw->dpy, xw->win, hand ? xw->cur_hand : xw->cur_default);
}

static void ev_motion(tr_wl_panel_t *p, x11_win_t *xw, double x, double y) {
    p->ptr_inside = true;
    p->ptr_x = x;
    p->ptr_y = y;
    tr_hit_t nh = tr_panel_hit_test(&p->layout, &p->state, p->scroll_y, x, y);
    if (!hit_equal(nh, p->hovered)) {
        p->hovered = nh;
        set_cursor(p, xw, hit_is_interactive(nh));
        p->dirty = true;
    }
}

static void ev_leave(tr_wl_panel_t *p) {
    p->ptr_inside = false;
    p->hovered = (tr_hit_t){TR_HIT_NONE, -1};
    p->pressed = (tr_hit_t){TR_HIT_NONE, -1};
    p->dirty = true;
}

/* EWMH: let the window manager move the undecorated window (header drag). */
static void start_wm_move(x11_win_t *xw, int root_x, int root_y) {
    if (!xw || !xw->dpy || xw->net_wm_moveresize == None) return;
    XUngrabPointer(xw->dpy, CurrentTime);
    XEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.xclient.type = ClientMessage;
    ev.xclient.window = xw->win;
    ev.xclient.message_type = xw->net_wm_moveresize;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = root_x;
    ev.xclient.data.l[1] = root_y;
    ev.xclient.data.l[2] = 8; /* _NET_WM_MOVERESIZE_MOVE */
    ev.xclient.data.l[3] = Button1;
    ev.xclient.data.l[4] = 1;
    XSendEvent(xw->dpy, DefaultRootWindow(xw->dpy), False,
               SubstructureRedirectMask | SubstructureNotifyMask, &ev);
    XFlush(xw->dpy);
}

static void ev_button(tr_wl_panel_t *p, x11_win_t *xw, bool pressed, int root_x, int root_y) {
    tr_hit_t h = tr_panel_hit_test(&p->layout, &p->state, p->scroll_y, p->ptr_x, p->ptr_y);
    if (pressed) {
        if (h.kind == TR_HIT_HEADER_DRAG) {
            start_wm_move(xw, root_x, root_y);
            return;
        }
        p->pressed = h;
    } else {
        tr_hit_t was = p->pressed;
        p->pressed = (tr_hit_t){TR_HIT_NONE, -1};
        if (hit_equal(h, was) && h.kind != TR_HIT_NONE) tr_panel_handle_click(p, h);
    }
    p->dirty = true;
}

static void ev_scroll(tr_wl_panel_t *p, double delta) {
    double max_sc = tr_panel_max_peers_scroll(&p->layout, p->state.peer_count);
    double ns = p->scroll_y + delta;
    if (ns < 0.0) ns = 0.0;
    if (ns > max_sc) ns = max_sc;
    if (fabs(ns - p->scroll_y) > 0.25) {
        p->scroll_y = ns;
        p->hovered = tr_panel_hit_test(&p->layout, &p->state, p->scroll_y, p->ptr_x, p->ptr_y);
        p->dirty = true;
    }
}

static void ev_resize(tr_wl_panel_t *p, int w, int h) {
    if (w <= 0 || h <= 0) return;
    int nw = w < TR_PANEL_MIN_W ? TR_PANEL_MIN_W : (w > TR_PANEL_MAX_W ? TR_PANEL_MAX_W : w);
    int nh = h < TR_PANEL_MIN_H ? TR_PANEL_MIN_H : h;
    if (nw != p->width || nh != p->height) {
        p->width = nw;
        p->height = nh;
        tr_panel_relayout(p);
    }
}

static int keycode_to_digit(uint32_t key) {
    if (key >= TR_KEY_1 && key <= TR_KEY_9) return (int)(key - TR_KEY_1 + 1);
    if (key == TR_KEY_0 || key == TR_KEY_KP0) return 0;
    if (key >= TR_KEY_KP1 && key <= TR_KEY_KP3) return (int)(key - TR_KEY_KP1 + 1);
    if (key >= TR_KEY_KP4 && key <= TR_KEY_KP6) return (int)(key - TR_KEY_KP4 + 4);
    if (key >= TR_KEY_KP7 && key <= TR_KEY_KP9) return (int)(key - TR_KEY_KP7 + 7);
    return -1;
}

static void ev_key(tr_wl_panel_t *p, uint32_t key, bool ctrl_or_super) {
    if (p->state.port_editing) {
        if (key == TR_KEY_ESC) {
            p->state.port_editing = false;
            p->state.port_err = false;
            p->dirty = true;
            return;
        }
        if (key == TR_KEY_ENTER || key == TR_KEY_KPENTER) {
            tr_panel_action_commit_port_edit(p);
            return;
        }
        if (key == TR_KEY_BACKSPACE) {
            size_t len = strlen(p->state.port_buf);
            if (len > 0) {
                p->state.port_buf[len - 1] = '\0';
                p->state.port_err = false;
                p->dirty = true;
            }
            return;
        }
        int digit = keycode_to_digit(key);
        if (digit >= 0) {
            size_t len = strlen(p->state.port_buf);
            if (len < 5) {
                p->state.port_buf[len] = (char)('0' + digit);
                p->state.port_buf[len + 1] = '\0';
                p->state.port_err = false;
                p->dirty = true;
            }
            return;
        }
    }
    if (key == TR_KEY_ESC || (key == TR_KEY_Q && ctrl_or_super)) {
        p->running = false;
    } else if (key == TR_KEY_C && ctrl_or_super) {
        if (p->state.share_tab == TR_TAB_DIRECT) tr_panel_action_copy_direct_url(p);
        else tr_panel_action_copy_url(p);
    } else if (key == TR_KEY_F5 || (key == TR_KEY_R && ctrl_or_super)) {
        tr_panel_refresh_live_state(&p->state, p->cfg.host_port, p->cfg.fuzz_steps > 0);
        tr_panel_start_peer_probe_async(p);
        tr_panel_relayout(p);
        p->last_refresh_ms = tr_panel_monotonic_ms();
        tr_panel_show_toast(p, "Devices refreshed", 1400);
    }
}

/* ---------------- fuzzer (same action mix as the Wayland panel) ---------------- */

static uint64_t fuzz_next(uint64_t *s) {
    uint64_t x = *s ? *s : 0x9e3779b97f4a7c15ULL;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    return (*s = x) * 0x2545F4914F6CDD1DULL;
}

static void fuzz_click(tr_wl_panel_t *p, tr_rect_t r) {
    if (r.w <= 0.0 || r.h <= 0.0) return;
    ev_motion(p, NULL, r.x + r.w * 0.5, r.y + r.h * 0.5);
    ev_button(p, NULL, true, 0, 0);
    ev_button(p, NULL, false, 0, 0);
}

static void x11_fuzz_step(tr_wl_panel_t *p, uint64_t *rng) {
    uint64_t r = fuzz_next(rng);
    switch (r % 10U) {
    case 0:
        ev_motion(p, NULL, (double)(fuzz_next(rng) % (uint64_t)(p->width > 0 ? p->width : 1)),
                  (double)(fuzz_next(rng) % (uint64_t)(p->height > 0 ? p->height : 1)));
        break;
    case 1:
        /* Press on close, drag away, release elsewhere: must not close. */
        ev_motion(p, NULL, p->layout.close_btn.x + p->layout.close_btn.w * 0.5,
                  p->layout.close_btn.y + p->layout.close_btn.h * 0.5);
        ev_button(p, NULL, true, 0, 0);
        ev_motion(p, NULL, 0, 0);
        ev_button(p, NULL, false, 0, 0);
        break;
    case 2: fuzz_click(p, (r & 16U) ? p->layout.tab_direct : p->layout.tab_tailscale); break;
    case 3:
        if (p->state.share_tab != TR_TAB_DIRECT) fuzz_click(p, p->layout.tab_direct);
        fuzz_click(p, p->layout.direct_toggle);
        break;
    case 4:
        if (p->state.share_tab != TR_TAB_DIRECT) fuzz_click(p, p->layout.tab_direct);
        if (!p->state.direct_enabled) fuzz_click(p, p->layout.direct_toggle);
        if (p->state.direct_enabled) {
            tr_rect_t t[5] = {p->layout.direct_copy, p->layout.direct_qr, p->layout.direct_rotate,
                              p->layout.direct_addr, p->layout.direct_port_pill};
            uint64_t pick = fuzz_next(rng) % 5U;
            fuzz_click(p, t[pick]);
            if (pick == 4U && p->state.port_editing) {
                ev_key(p, TR_KEY_BACKSPACE, false);
                ev_key(p, TR_KEY_1 + (uint32_t)(fuzz_next(rng) % 8U), false);
                ev_key(p, (r & 32U) ? TR_KEY_ENTER : TR_KEY_ESC, false);
            }
        }
        break;
    case 5:
        if (p->state.share_tab != TR_TAB_TAILSCALE) fuzz_click(p, p->layout.tab_tailscale);
        fuzz_click(p, (r & 16U) ? p->layout.copy_btn : p->layout.qr_badge);
        break;
    case 6:
        ev_scroll(p, ((r & 16U) ? 1.0 : -1.0) * (double)(12 + (fuzz_next(rng) % 48U)) * 2.2);
        break;
    case 7:
        if (p->state.peer_count > 0) {
            tr_rect_t row = tr_panel_peer_row_rect(&p->layout, (size_t)(fuzz_next(rng) % p->state.peer_count),
                                                   p->scroll_y);
            if (row.y >= p->layout.peers_card.y &&
                row.y + row.h <= p->layout.peers_card.y + p->layout.peers_card.h) {
                tr_rect_t btn = tr_panel_peer_action_btn_rect(&row);
                fuzz_click(p, (r & 16U) ? tr_panel_peer_name_hit_rect(&row, &btn) : btn);
            }
        }
        break;
    case 8: fuzz_click(p, (r & 16U) ? p->layout.footer_version : p->layout.launch_login_hit); break;
    default: {
        uint64_t sub = fuzz_next(rng) % 3U;
        if (sub == 0) {
            ev_resize(p, TR_PANEL_MIN_W + (int)(fuzz_next(rng) % (uint64_t)(TR_PANEL_MAX_W - TR_PANEL_MIN_W + 1)),
                      TR_PANEL_MIN_H + (int)(fuzz_next(rng) % (uint64_t)(TR_PANEL_MAX_H - TR_PANEL_MIN_H + 1)));
        } else if (sub == 1) {
            ev_key(p, TR_KEY_C, true);
        } else {
            ev_key(p, TR_KEY_F5, false);
        }
        break;
    }
    }
}

/* ---------------- presentation ---------------- */

/* Integer UI scale from Xft.dpi (Cinnamon "HiDPI" sets 192). */
static int detect_scale(Display *dpy) {
    const char *env = getenv("TAILREMOTE_PANEL_SCALE");
    if (env && atoi(env) >= 1 && atoi(env) <= 4) return atoi(env);
    int scale = 1;
    char *rms = XResourceManagerString(dpy);
    if (rms) {
        XrmInitialize();
        XrmDatabase db = XrmGetStringDatabase(rms);
        if (db) {
            char *type = NULL;
            XrmValue val;
            if (XrmGetResource(db, "Xft.dpi", "Xft.Dpi", &type, &val) && val.addr) {
                double dpi = atof(val.addr);
                if (dpi >= 144.0) scale = (int)lround(dpi / 96.0);
            }
            XrmDestroyDatabase(db);
        }
    }
    if (scale < 1) scale = 1;
    if (scale > 4) scale = 4;
    return scale;
}

static bool ensure_image(x11_win_t *xw, int w, int h) {
    if (xw->img && xw->img_w == w && xw->img_h == h) return true;
    if (xw->img) {
        XDestroyImage(xw->img); /* frees pixels */
        xw->img = NULL;
        xw->pixels = NULL;
    }
    int scr = DefaultScreen(xw->dpy);
    xw->pixels = (uint8_t *)calloc((size_t)w * (size_t)h, 4);
    if (!xw->pixels) return false;
    xw->img = XCreateImage(xw->dpy, DefaultVisual(xw->dpy, scr), (unsigned)DefaultDepth(xw->dpy, scr),
                           ZPixmap, 0, (char *)xw->pixels, (unsigned)w, (unsigned)h, 32, w * 4);
    if (!xw->img) {
        free(xw->pixels);
        xw->pixels = NULL;
        return false;
    }
    xw->img_w = w;
    xw->img_h = h;
    return true;
}

static void draw_and_present(tr_wl_panel_t *p, x11_win_t *xw) {
    int pw = p->width * p->scale, ph = p->height * p->scale;
    uint8_t *buf = NULL;
    if (xw) {
        if (!ensure_image(xw, pw, ph)) return;
        buf = xw->pixels;
    } else {
        static uint8_t *offscreen;
        static size_t offscreen_cap;
        size_t need = (size_t)pw * (size_t)ph * 4;
        if (offscreen_cap < need) {
            uint8_t *nb = (uint8_t *)realloc(offscreen, need);
            if (!nb) return;
            offscreen = nb;
            offscreen_cap = need;
        }
        buf = offscreen;
    }
    cairo_surface_t *surf =
        p->gfx.image_surface_create_for_data(buf, TR_CAIRO_FORMAT_ARGB32, pw, ph, pw * 4);
    if (!surf) return;
    cairo_t *cr = p->gfx.create(surf);
    if (cr) {
        tr_panel_render(&p->gfx, cr, p->scale, &p->layout, &p->pal, &p->state, p->scroll_y,
                        p->hovered, p->pressed, tr_panel_monotonic_ms());
        p->gfx.surface_flush(surf);
        p->gfx.destroy(cr);
    }
    p->gfx.surface_destroy(surf);
    if (xw) {
        XPutImage(xw->dpy, xw->win, xw->gc, xw->img, 0, 0, 0, 0, (unsigned)pw, (unsigned)ph);
        XFlush(xw->dpy);
    }
    p->dirty = false;
}

static void set_wm_properties(x11_win_t *xw, tr_wl_panel_t *p) {
    Display *d = xw->dpy;
    XStoreName(d, xw->win, "TailRemote");
    Atom utf8 = XInternAtom(d, "UTF8_STRING", False);
    XChangeProperty(d, xw->win, XInternAtom(d, "_NET_WM_NAME", False), utf8, 8, PropModeReplace,
                    (const unsigned char *)"TailRemote", 10);
    XClassHint ch = {(char *)"tailremote", (char *)"TailRemote"};
    XSetClassHint(d, xw->win, &ch);
    long pid = (long)getpid();
    XChangeProperty(d, xw->win, XInternAtom(d, "_NET_WM_PID", False), XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&pid, 1);
    XSizeHints *sh = XAllocSizeHints();
    if (sh) {
        sh->flags = PMinSize | PMaxSize;
        sh->min_width = TR_PANEL_MIN_W * p->scale;
        sh->min_height = TR_PANEL_MIN_H * p->scale;
        sh->max_width = TR_PANEL_MAX_W * p->scale;
        sh->max_height = TR_PANEL_MAX_H * p->scale;
        XSetWMNormalHints(d, xw->win, sh);
        XFree(sh);
    }
    /* The Hub draws its own header and close button: ask for no decorations. */
    struct { unsigned long flags, functions, decorations; long input_mode; unsigned long status; } mwm =
        {2UL, 0, 0, 0, 0};
    Atom motif = XInternAtom(d, "_MOTIF_WM_HINTS", False);
    XChangeProperty(d, xw->win, motif, motif, 32, PropModeReplace, (unsigned char *)&mwm, 5);
    xw->wm_delete = XInternAtom(d, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(d, xw->win, &xw->wm_delete, 1);
    xw->net_wm_moveresize = XInternAtom(d, "_NET_WM_MOVERESIZE", False);
}

static void handle_xevent(tr_wl_panel_t *p, x11_win_t *xw, XEvent *ev) {
    switch (ev->type) {
    case Expose:
        if (ev->xexpose.count == 0) p->dirty = true;
        break;
    case ConfigureNotify:
        ev_resize(p, ev->xconfigure.width / p->scale, ev->xconfigure.height / p->scale);
        p->dirty = true;
        break;
    case MapNotify:
        p->configured = true;
        p->dirty = true;
        break;
    case MotionNotify:
        ev_motion(p, xw, ev->xmotion.x / (double)p->scale, ev->xmotion.y / (double)p->scale);
        break;
    case LeaveNotify:
        ev_leave(p);
        set_cursor(p, xw, false);
        break;
    case ButtonPress:
    case ButtonRelease: {
        unsigned b = ev->xbutton.button;
        ev_motion(p, xw, ev->xbutton.x / (double)p->scale, ev->xbutton.y / (double)p->scale);
        if (b == Button1) {
            ev_button(p, xw, ev->type == ButtonPress, ev->xbutton.x_root, ev->xbutton.y_root);
        } else if (ev->type == ButtonPress && (b == Button4 || b == Button5)) {
            ev_scroll(p, (b == Button5 ? 1.0 : -1.0) * 10.0 * 2.2);
        }
        break;
    }
    case KeyPress: {
        bool cs = (ev->xkey.state & (ControlMask | Mod4Mask)) != 0;
        ev_key(p, ev->xkey.keycode >= 8 ? ev->xkey.keycode - 8 : 0, cs);
        break;
    }
    case ClientMessage:
        if ((Atom)ev->xclient.data.l[0] == xw->wm_delete) p->running = false;
        break;
    default:
        break;
    }
}

int tr_panel_run(const tr_panel_config_t *cfg) {
    tr_wl_panel_t p;
    memset(&p, 0, sizeof(p));
    if (cfg) p.cfg = *cfg;
    p.width = TR_PANEL_DEFAULT_W;
    p.height = TR_PANEL_DEFAULT_H;
    p.scale = 1;
    p.running = true;
    p.inotify_fd = -1;
    p.wake_evfd = -1;
    p.wd_current = -1;
    p.wd_theme = -1;

    if (!tr_panel_gfx_load(&p.gfx)) {
        fprintf(stderr, "TailRemote Hub UI requires libcairo.so.2 (install libcairo2 + libpango).\n");
        return 1;
    }

    x11_win_t xwin;
    memset(&xwin, 0, sizeof(xwin));
    x11_win_t *xw = &xwin;
    xw->dpy = tr_x11_open_display();
    if (!xw->dpy) {
        fprintf(stderr, "Could not open the X display (is DISPLAY set?).\n");
        tr_panel_gfx_unload(&p.gfx);
        return 1;
    }
    p.scale = detect_scale(xw->dpy);

    if (p.cfg.theme_path && p.cfg.theme_path[0]) {
        (void)tr_omarchy_read_theme_file(p.cfg.theme_path, NULL, &p.theme);
    } else {
        (void)tr_omarchy_read_theme(&p.theme);
    }
    tr_panel_build_palette(&p.theme, &p.pal);
    p.state.has_ai_cli = tr_omarchy_detect_ai_cli(p.state.ai_cli_name, sizeof(p.state.ai_cli_name));
    if (p.cfg.fuzz_steps == 0 && tr_settings_load_share_tab_is_direct()) {
        p.state.share_tab = TR_TAB_DIRECT;
    }
    p.wake_evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (pthread_mutex_init(&p.wake_mu, NULL) == 0) p.wake_mu_init = true;
    if (pthread_mutex_init(&p.update_mu, NULL) == 0) p.update_mu_init = true;
    const char *no_probe_env = getenv("TAILREMOTE_PANEL_NO_PEER_PROBE");
    bool enable_peer_probe = (p.cfg.fuzz_steps == 0) && (!no_probe_env || no_probe_env[0] == '\0');
    if (enable_peer_probe) {
        (void)tr_panel_curl_load(&p.curl);
        if (pthread_mutex_init(&p.probe_mu, NULL) == 0) p.probe_mu_init = true;
        atomic_init(&p.probe_stop, false);
        p.state.peers_scanning = true;
        p.next_probe_ms = tr_panel_monotonic_ms();
    }
    tr_panel_refresh_live_state(&p.state, p.cfg.host_port, p.cfg.fuzz_steps > 0);
    tr_panel_compute_layout(p.width, p.height, &p.state, &p.layout);
    p.last_refresh_ms = tr_panel_monotonic_ms();

    int scr = DefaultScreen(xw->dpy);
    XSetWindowAttributes wa;
    memset(&wa, 0, sizeof(wa));
    wa.background_pixel = BlackPixel(xw->dpy, scr);
    wa.event_mask = ExposureMask | StructureNotifyMask | PointerMotionMask | ButtonPressMask |
                    ButtonReleaseMask | KeyPressMask | LeaveWindowMask;
    int sw = DisplayWidth(xw->dpy, scr), sh = DisplayHeight(xw->dpy, scr);
    int ww = p.width * p.scale, wh = p.height * p.scale;
    xw->win = XCreateWindow(xw->dpy, RootWindow(xw->dpy, scr), (sw - ww) / 2, (sh - wh) / 2,
                            (unsigned)ww, (unsigned)wh, 0, CopyFromParent, InputOutput,
                            CopyFromParent, CWBackPixel | CWEventMask, &wa);
    xw->gc = XCreateGC(xw->dpy, xw->win, 0, NULL);
    xw->cur_default = XCreateFontCursor(xw->dpy, XC_left_ptr);
    xw->cur_hand = XCreateFontCursor(xw->dpy, XC_hand2);
    set_wm_properties(xw, &p);
    XMapRaised(xw->dpy, xw->win);
    XFlush(xw->dpy);

    g_panel_stop = 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_panel_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    int xfd = ConnectionNumber(xw->dpy);
    uint64_t fuzz_rng = p.cfg.fuzz_seed ? p.cfg.fuzz_seed : 0x5441494C52454D31ULL;
    int fuzz_done = 0, fuzz_frames = 0;
    const char *trace_env = getenv("TAILREMOTE_PANEL_TRACE_MAPPED");
    bool trace_mapped = trace_env && trace_env[0];

    while (p.running && !g_panel_stop) {
        while (XPending(xw->dpy) > 0) {
            XEvent ev;
            XNextEvent(xw->dpy, &ev);
            handle_xevent(&p, xw, &ev);
        }
        if (!p.running) break;

        if (p.cfg.fuzz_steps > 0 && p.configured && !p.dirty) {
            if (fuzz_done >= p.cfg.fuzz_steps) {
                printf("[panel-fuzz] PASS seed=%llu steps=%d frames=%d\n",
                       (unsigned long long)p.cfg.fuzz_seed, fuzz_done, fuzz_frames);
                fflush(stdout);
                break;
            }
            x11_fuzz_step(&p, &fuzz_rng);
            fuzz_done++;
        }

        int64_t now = tr_panel_monotonic_ms();
        bool any_active_timer = false, any_clip_pending = false;
        tr_panel_tick(&p, now, &any_active_timer, &any_clip_pending);

        if (now - p.last_refresh_ms >= 4000) {
            tr_panel_refresh_live_state(&p.state, p.cfg.host_port, p.cfg.fuzz_steps > 0);
            tr_panel_compute_layout(p.width, p.height, &p.state, &p.layout);
            p.last_refresh_ms = now;
            p.dirty = true;
        }

        if (p.dirty && p.configured) {
            draw_and_present(&p, xw);
            fuzz_frames++;
            if (trace_mapped) {
                XSync(xw->dpy, False);
                printf("[panel] mapped\n");
                fflush(stdout);
                trace_mapped = false;
            }
        }
        if (!p.running) break;

        int timeout_ms = (p.cfg.fuzz_steps > 0 && p.configured) ? 5
                       : any_clip_pending ? 20
                       : (any_active_timer || p.probe_thread_active || p.wake_thread_active ||
                          p.update_thread_active) ? 80 : 500;
        struct pollfd pfds[2] = {{xfd, POLLIN, 0}, {p.wake_evfd, POLLIN, 0}};
        nfds_t nfds = p.wake_evfd >= 0 ? 2 : 1;
        if (XPending(xw->dpy) == 0) {
            int pr = poll(pfds, nfds, timeout_ms);
            if (pr < 0 && errno != EINTR) break;
            if (nfds == 2 && (pfds[1].revents & POLLIN)) {
                uint64_t v;
                ssize_t rr = read(p.wake_evfd, &v, sizeof(v));
                (void)rr;
            }
            if (pfds[0].revents & (POLLERR | POLLHUP)) break;
        }
    }

    tr_panel_cleanup_pending_clips(&p);
    tr_panel_cleanup_update(&p);
    tr_panel_cleanup_wake(&p);
    if (p.probe_thread_active) {
        atomic_store(&p.probe_stop, true);
        pthread_join(p.probe_thread, NULL);
        p.probe_thread_active = false;
    }
    if (p.probe_mu_init) pthread_mutex_destroy(&p.probe_mu);
    tr_panel_curl_unload(&p.curl);
    if (xw->img) XDestroyImage(xw->img);
    if (xw->gc) XFreeGC(xw->dpy, xw->gc);
    if (xw->cur_hand) XFreeCursor(xw->dpy, xw->cur_hand);
    if (xw->cur_default) XFreeCursor(xw->dpy, xw->cur_default);
    if (xw->win) XDestroyWindow(xw->dpy, xw->win);
    XCloseDisplay(xw->dpy);
    tr_panel_gfx_unload(&p.gfx);
    return 0;
}
