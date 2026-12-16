/*
 * X11 screen capture backend for TailRemote (Linux Mint / Cinnamon / any X11 session).
 *
 * Implements include/tr_capture.h with:
 *   - XRandR 1.5 monitors for display enumeration
 *   - MIT-SHM (XShmGetImage) for zero-copy-from-server frame grabs (XRGB8888)
 *   - XDamage to skip grabs when nothing on the target monitor changed
 *   - XFixes cursor image compositing when the viewer asks for an in-stream cursor
 *
 * Frame delivery mirrors the Wayland backend: a capture thread fills one of
 * TR_X11_SLOTS buffers and hands it to an encode worker through a one-slot
 * mailbox, plus a short "settle" sequence of repeat frames after motion stops
 * so the encoder can refine a static image.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_capture.h"
#include "tr_x11.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/dpms.h>

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <time.h>
#include <unistd.h>

#define TR_X11_SLOTS 3
#define TR_SETTLE_STEPS 6
#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')

static const int k_settle_intervals_ms[TR_SETTLE_STEPS] = {35, 50, 70, 95, 120, 150};

typedef struct {
    uint8_t *data;
    size_t   cap;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
} slot_t;

struct tr_capture {
    char        display_id[64];
    int         target_fps;
    tr_frame_cb on_frame;
    void       *userdata;

    pthread_t   thread;
    bool        started;
    atomic_bool stop_req;
    atomic_bool settle_req;
    atomic_bool show_cursor;
    atomic_bool force_grab;
    int         wake_fd;

    slot_t slots[TR_X11_SLOTS];

    pthread_t       worker;
    bool            worker_started;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    bool            mb_stop;
    bool            mb_has_frame;
    bool            mb_has_new;
    bool            mb_is_settle;
    int             mb_idx;
    int             worker_idx;
    int64_t         mb_pts_us;
};

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)ts.tv_nsec / 1000LL;
}

/* ------------------------------------------------------------------ */
/* Display enumeration                                                 */
/* ------------------------------------------------------------------ */

static int list_monitors(Display *dpy, tr_display_t *out, int max_out) {
    if (!dpy || !out || max_out <= 0) return -1;
    Window root = DefaultRootWindow(dpy);
    int n = 0;
    int ev_base = 0, err_base = 0;
    int count = 0;

    if (XRRQueryExtension(dpy, &ev_base, &err_base)) {
        XRRMonitorInfo *mons = XRRGetMonitors(dpy, root, True, &n);
        XRRScreenResources *res = XRRGetScreenResourcesCurrent(dpy, root);
        for (int i = 0; mons && i < n && count < max_out; i++) {
            tr_display_t *d = &out[count];
            memset(d, 0, sizeof(*d));
            char *nm = XGetAtomName(dpy, mons[i].name);
            snprintf(d->id, sizeof(d->id), "%s", nm ? nm : "X11");
            snprintf(d->name, sizeof(d->name), "%s", nm ? nm : "X11");
            if (nm) XFree(nm);
            d->x = mons[i].x;
            d->y = mons[i].y;
            d->width = mons[i].width;
            d->height = mons[i].height;
            d->primary = mons[i].primary != 0;
            d->scale = 1.0f;
            d->headless = false;
            d->refresh_hz = 60;
            /* Refresh rate from the first CRTC-backed output of this monitor. */
            if (res && mons[i].noutput > 0) {
                XRROutputInfo *oi = XRRGetOutputInfo(dpy, res, mons[i].outputs[0]);
                if (oi && oi->crtc) {
                    XRRCrtcInfo *ci = XRRGetCrtcInfo(dpy, res, oi->crtc);
                    if (ci) {
                        for (int m = 0; m < res->nmode; m++) {
                            if (res->modes[m].id == ci->mode &&
                                res->modes[m].hTotal && res->modes[m].vTotal) {
                                double hz = (double)res->modes[m].dotClock /
                                            ((double)res->modes[m].hTotal *
                                             (double)res->modes[m].vTotal);
                                if (hz > 1.0) d->refresh_hz = (int32_t)(hz + 0.5);
                            }
                        }
                        XRRFreeCrtcInfo(ci);
                    }
                }
                if (oi) XRRFreeOutputInfo(oi);
            }
            count++;
        }
        if (res) XRRFreeScreenResources(res);
        if (mons) XRRFreeMonitors(mons);
    }

    if (count == 0) {
        tr_display_t *d = &out[0];
        memset(d, 0, sizeof(*d));
        snprintf(d->id, sizeof(d->id), "%s", "screen0");
        snprintf(d->name, sizeof(d->name), "%s", "X11 Screen");
        d->width = DisplayWidth(dpy, DefaultScreen(dpy));
        d->height = DisplayHeight(dpy, DefaultScreen(dpy));
        d->primary = true;
        d->scale = 1.0f;
        d->refresh_hz = 60;
        count = 1;
    }

    /* Ensure exactly one primary so callers that pick "primary" have a target. */
    bool any_primary = false;
    for (int i = 0; i < count; i++) any_primary = any_primary || out[i].primary;
    if (!any_primary) out[0].primary = true;
    return count;
}

int tr_capture_list_displays(tr_display_t *out, int max_out) {
    Display *dpy = tr_x11_open_display();
    if (!dpy) return -1;
    int n = list_monitors(dpy, out, max_out);
    XCloseDisplay(dpy);
    return n;
}

bool tr_x11_resolve_display(const char *display_id, tr_display_t *out) {
    tr_display_t ds[16];
    int n = tr_capture_list_displays(ds, 16);
    if (n <= 0) return false;
    int pick = -1;
    if (display_id && display_id[0]) {
        for (int i = 0; i < n; i++) {
            if (strcmp(ds[i].id, display_id) == 0) { pick = i; break; }
        }
    }
    if (pick < 0) {
        for (int i = 0; i < n; i++) {
            if (ds[i].primary) { pick = i; break; }
        }
    }
    if (pick < 0) pick = 0;
    *out = ds[pick];
    return true;
}

int tr_capture_ensure_headless(int width, int height, int fps, float scale,
                               char *out_name, size_t out_cap) {
    /* X11 sessions have no compositor-managed headless outputs. A dummy
     * monitor can be added with xrandr --setmonitor, but that does not create
     * pixels to capture, so report unsupported. */
    (void)width; (void)height; (void)fps; (void)scale;
    if (out_name && out_cap) out_name[0] = '\0';
    return -1;
}

int tr_capture_remove_headless(const char *name) {
    (void)name;
    return -1;
}

void tr_x11_wake_display(void) {
    Display *dpy = tr_x11_open_display();
    if (!dpy) return;
    int ev = 0, er = 0;
    if (DPMSQueryExtension(dpy, &ev, &er) && DPMSCapable(dpy)) {
        CARD16 level = 0;
        BOOL enabled = False;
        if (DPMSInfo(dpy, &level, &enabled) && enabled && level != DPMSModeOn) {
            DPMSForceLevel(dpy, DPMSModeOn);
        }
    }
    XResetScreenSaver(dpy);
    XFlush(dpy);
    XCloseDisplay(dpy);
}

/* ------------------------------------------------------------------ */
/* Encode worker                                                       */
/* ------------------------------------------------------------------ */

static void emit_slot(tr_capture_t *cap, int idx, bool is_settle, int64_t pts) {
    if (idx < 0 || idx >= TR_X11_SLOTS) return;
    slot_t *s = &cap->slots[idx];
    if (!s->data || !s->width || !s->height) return;
    tr_frame_t f;
    memset(&f, 0, sizeof(f));
    f.width = s->width;
    f.height = s->height;
    f.stride = s->stride;
    f.drm_format = TR_DRM_FORMAT_XRGB8888;
    f.dmabuf_fd = -1;
    f.shm_data = s->data;
    f.shm_size = (size_t)s->stride * s->height;
    f.pts_us = pts;
    f.is_dmabuf = false;
    f.is_settle = is_settle;
    cap->on_frame(&f, cap->userdata);
}

static void *worker_main(void *arg) {
    tr_capture_t *cap = (tr_capture_t *)arg;
    pthread_mutex_lock(&cap->mu);
    for (;;) {
        while (!cap->mb_stop && !cap->mb_has_new) pthread_cond_wait(&cap->cv, &cap->mu);
        if (cap->mb_stop) break;
        int idx = cap->mb_idx;
        bool settle = cap->mb_is_settle;
        int64_t pts = cap->mb_pts_us;
        cap->mb_has_new = false;
        cap->worker_idx = idx;
        pthread_mutex_unlock(&cap->mu);

        emit_slot(cap, idx, settle, pts);

        pthread_mutex_lock(&cap->mu);
        cap->worker_idx = -1;
        pthread_cond_broadcast(&cap->cv);
    }
    cap->worker_idx = -1;
    pthread_mutex_unlock(&cap->mu);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Capture thread                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    Display         *dpy;
    Window           root;
    XShmSegmentInfo  shm;
    XImage          *img;
    bool             shm_ok;
    int              damage_ev;
    Damage           damage;
    XserverRegion    region;
    tr_display_t     mon;
} x11cap_t;

static int g_x_error_seen;
static int ignore_x_error(Display *d, XErrorEvent *e) {
    (void)d; (void)e;
    g_x_error_seen = 1;
    return 0;
}

static void x11cap_free_image(x11cap_t *x) {
    if (x->img) {
        if (x->shm_ok) {
            XShmDetach(x->dpy, &x->shm);
            XSync(x->dpy, False);
        }
        XDestroyImage(x->img); /* frees data only for non-SHM images */
        x->img = NULL;
    }
    if (x->shm_ok) {
        shmdt(x->shm.shmaddr);
        shmctl(x->shm.shmid, IPC_RMID, NULL);
        x->shm_ok = false;
    }
}

static bool x11cap_alloc_image(x11cap_t *x) {
    x11cap_free_image(x);
    int scr = DefaultScreen(x->dpy);
    Visual *vis = DefaultVisual(x->dpy, scr);
    int depth = DefaultDepth(x->dpy, scr);
    unsigned w = (unsigned)x->mon.width, h = (unsigned)x->mon.height;

    if (XShmQueryExtension(x->dpy)) {
        memset(&x->shm, 0, sizeof(x->shm));
        x->img = XShmCreateImage(x->dpy, vis, (unsigned)depth, ZPixmap, NULL, &x->shm, w, h);
        if (x->img) {
            x->shm.shmid = shmget(IPC_PRIVATE, (size_t)x->img->bytes_per_line * h,
                                  IPC_CREAT | 0600);
            if (x->shm.shmid >= 0) {
                x->shm.shmaddr = x->img->data = shmat(x->shm.shmid, NULL, 0);
                x->shm.readOnly = False;
                g_x_error_seen = 0;
                XErrorHandler old = XSetErrorHandler(ignore_x_error);
                Status ok = XShmAttach(x->dpy, &x->shm);
                XSync(x->dpy, False);
                XSetErrorHandler(old);
                if (ok && !g_x_error_seen && x->shm.shmaddr != (char *)-1) {
                    x->shm_ok = true;
                    return true;
                }
                if (x->shm.shmaddr != (char *)-1) shmdt(x->shm.shmaddr);
                shmctl(x->shm.shmid, IPC_RMID, NULL);
            }
            x->img->data = NULL;
            XDestroyImage(x->img);
            x->img = NULL;
        }
    }
    /* Fallback: plain XGetImage each frame (no persistent image). */
    return true;
}

static bool x11cap_grab(x11cap_t *x, slot_t *dst, bool draw_cursor) {
    int w = x->mon.width, h = x->mon.height;
    XImage *img = NULL;
    bool owned = false;
    if (x->shm_ok && x->img) {
        if (!XShmGetImage(x->dpy, x->root, x->img, x->mon.x, x->mon.y, AllPlanes)) return false;
        img = x->img;
    } else {
        img = XGetImage(x->dpy, x->root, x->mon.x, x->mon.y, (unsigned)w, (unsigned)h,
                        AllPlanes, ZPixmap);
        if (!img) return false;
        owned = true;
    }
    if (img->bits_per_pixel != 32) {
        if (owned) XDestroyImage(img);
        return false;
    }

    uint32_t stride = (uint32_t)w * 4u;
    size_t need = (size_t)stride * (size_t)h;
    if (dst->cap < need) {
        uint8_t *nb = (uint8_t *)realloc(dst->data, need);
        if (!nb) {
            if (owned) XDestroyImage(img);
            return false;
        }
        dst->data = nb;
        dst->cap = need;
    }
    for (int y = 0; y < h; y++) {
        memcpy(dst->data + (size_t)y * stride,
               (const uint8_t *)img->data + (size_t)y * (size_t)img->bytes_per_line, stride);
    }
    if (owned) XDestroyImage(img);
    dst->width = (uint32_t)w;
    dst->height = (uint32_t)h;
    dst->stride = stride;

    if (draw_cursor) {
        XFixesCursorImage *ci = XFixesGetCursorImage(x->dpy);
        if (ci) {
            int cx = ci->x - ci->xhot - x->mon.x;
            int cy = ci->y - ci->yhot - x->mon.y;
            for (int j = 0; j < ci->height; j++) {
                int py = cy + j;
                if (py < 0 || py >= h) continue;
                uint32_t *row = (uint32_t *)(dst->data + (size_t)py * stride);
                for (int i = 0; i < ci->width; i++) {
                    int px = cx + i;
                    if (px < 0 || px >= w) continue;
                    /* XFixes pixels are premultiplied ARGB stored in unsigned long. */
                    uint32_t s = (uint32_t)ci->pixels[j * ci->width + i];
                    uint32_t a = s >> 24;
                    if (a == 0) continue;
                    uint32_t d = row[px];
                    uint32_t inv = 255u - a;
                    uint32_t r = ((s >> 16) & 0xff) + (((d >> 16) & 0xff) * inv + 127) / 255;
                    uint32_t g = ((s >> 8) & 0xff) + (((d >> 8) & 0xff) * inv + 127) / 255;
                    uint32_t b = (s & 0xff) + ((d & 0xff) * inv + 127) / 255;
                    if (r > 255) r = 255;
                    if (g > 255) g = 255;
                    if (b > 255) b = 255;
                    row[px] = (r << 16) | (g << 8) | b;
                }
            }
            XFree(ci);
        }
    }
    return true;
}

static bool x11cap_open(tr_capture_t *cap, x11cap_t *x) {
    memset(x, 0, sizeof(*x));
    if (!tr_x11_resolve_display(cap->display_id, &x->mon)) return false;
    if (x->mon.width <= 0 || x->mon.height <= 0) return false;
    x->dpy = tr_x11_open_display();
    if (!x->dpy) return false;
    x->root = DefaultRootWindow(x->dpy);
    int err_base = 0;
    if (XDamageQueryExtension(x->dpy, &x->damage_ev, &err_base)) {
        x->damage = XDamageCreate(x->dpy, x->root, XDamageReportNonEmpty);
        x->region = XFixesCreateRegion(x->dpy, NULL, 0);
    }
    x11cap_alloc_image(x);
    XSync(x->dpy, False);
    return true;
}

static void x11cap_close(x11cap_t *x) {
    if (!x->dpy) return;
    x11cap_free_image(x);
    if (x->region) XFixesDestroyRegion(x->dpy, x->region);
    if (x->damage) XDamageDestroy(x->dpy, x->damage);
    XCloseDisplay(x->dpy);
    x->dpy = NULL;
}

/* Drain damage events; return true if any damaged rect intersects the monitor. */
static bool x11cap_take_damage(x11cap_t *x) {
    if (!x->damage) return true;
    bool hit = false;
    bool any = false;
    while (XPending(x->dpy) > 0) {
        XEvent ev;
        XNextEvent(x->dpy, &ev);
        if (ev.type == x->damage_ev + XDamageNotify) any = true;
    }
    if (!any) return false;
    XDamageSubtract(x->dpy, x->damage, None, x->region);
    int nrects = 0;
    XRectangle *rects = XFixesFetchRegion(x->dpy, x->region, &nrects);
    for (int i = 0; rects && i < nrects; i++) {
        int rx = rects[i].x, ry = rects[i].y, rw = rects[i].width, rh = rects[i].height;
        if (rx < x->mon.x + x->mon.width && rx + rw > x->mon.x &&
            ry < x->mon.y + x->mon.height && ry + rh > x->mon.y) {
            hit = true;
            break;
        }
    }
    if (rects) XFree(rects);
    return hit;
}

static void *capture_main(void *arg) {
    tr_capture_t *cap = (tr_capture_t *)arg;
    x11cap_t x;
    if (!x11cap_open(cap, &x)) {
        fprintf(stderr, "[capture-x11] cannot open X display or monitor '%s'\n", cap->display_id);
        return NULL;
    }
    fprintf(stderr, "[capture-x11] %s %dx%d+%d+%d shm=%s damage=%s\n", x.mon.id,
            x.mon.width, x.mon.height, x.mon.x, x.mon.y,
            x.shm_ok ? "yes" : "no", x.damage ? "yes" : "no");

    pthread_mutex_lock(&cap->mu);
    cap->mb_stop = false;
    cap->mb_has_frame = false;
    cap->mb_has_new = false;
    cap->mb_idx = -1;
    cap->worker_idx = -1;
    pthread_mutex_unlock(&cap->mu);
    if (pthread_create(&cap->worker, NULL, worker_main, cap) != 0) {
        x11cap_close(&x);
        return NULL;
    }
    cap->worker_started = true;

    int fps = cap->target_fps > 0 ? cap->target_fps : 60;
    int64_t interval = 1000000LL / fps;
    int64_t next_grab = mono_us();
    int64_t last_emit = 0;
    int settle_remaining = 0;
    bool has_frame = false;
    bool dirty = true;
    int last_cx = -1, last_cy = -1;
    int64_t last_geom_check = mono_us();
    int xfd = ConnectionNumber(x.dpy);

    while (!atomic_load(&cap->stop_req)) {
        int64_t now = mono_us();
        /* Idle: sleep until X events / wake fd (cap 100 ms). Dirty: until the
         * next paced grab. Settle frames have their own deadlines. */
        int64_t wake = dirty ? next_grab : now + 100000LL;
        if (settle_remaining > 0 && has_frame) {
            int i = TR_SETTLE_STEPS - settle_remaining;
            if (i < 0) i = 0;
            int64_t due = last_emit + (int64_t)k_settle_intervals_ms[i] * 1000LL;
            if (due < wake) wake = due;
        }
        int timeout_ms = 0;
        if (wake > now) timeout_ms = (int)((wake - now + 999) / 1000);
        if (timeout_ms > 100) timeout_ms = 100;

        struct pollfd p[2] = {{xfd, POLLIN, 0}, {cap->wake_fd, POLLIN, 0}};
        if (XPending(x.dpy) == 0) {
            int prc = poll(p, 2, timeout_ms);
            if (prc < 0 && errno != EINTR) break;
            if (p[1].revents & POLLIN) {
                uint64_t v;
                ssize_t ign = read(cap->wake_fd, &v, sizeof(v));
                (void)ign;
            }
        }
        if (atomic_load(&cap->stop_req)) break;

        if (x11cap_take_damage(&x)) dirty = true;
        if (atomic_exchange(&cap->force_grab, false)) dirty = true;

        bool want_cursor = atomic_load(&cap->show_cursor);
        if (want_cursor) {
            Window rr, cr;
            int rx = 0, ry = 0, wx = 0, wy = 0;
            unsigned mask = 0;
            if (XQueryPointer(x.dpy, x.root, &rr, &cr, &rx, &ry, &wx, &wy, &mask) &&
                (rx != last_cx || ry != last_cy)) {
                last_cx = rx;
                last_cy = ry;
                dirty = true;
            }
        }

        if (atomic_exchange(&cap->settle_req, false)) {
            settle_remaining = TR_SETTLE_STEPS;
            last_emit = mono_us() - (int64_t)k_settle_intervals_ms[0] * 1000LL;
        }

        now = mono_us();

        /* Monitor geometry can change (resolution change, hotplug). */
        if (now - last_geom_check > 2000000LL) {
            last_geom_check = now;
            tr_display_t m;
            if (tr_x11_resolve_display(cap->display_id, &m) &&
                (m.width != x.mon.width || m.height != x.mon.height ||
                 m.x != x.mon.x || m.y != x.mon.y)) {
                x.mon = m;
                x11cap_alloc_image(&x);
                dirty = true;
            }
        }

        if (dirty && now >= next_grab) {
            pthread_mutex_lock(&cap->mu);
            int idx = 0;
            for (int i = 0; i < TR_X11_SLOTS; i++) {
                if (i != cap->mb_idx && i != cap->worker_idx) { idx = i; break; }
            }
            pthread_mutex_unlock(&cap->mu);

            if (x11cap_grab(&x, &cap->slots[idx], want_cursor)) {
                int64_t t = mono_us();
                pthread_mutex_lock(&cap->mu);
                cap->mb_idx = idx;
                cap->mb_pts_us = t;
                cap->mb_has_frame = true;
                cap->mb_has_new = true;
                cap->mb_is_settle = false;
                pthread_cond_signal(&cap->cv);
                pthread_mutex_unlock(&cap->mu);
                has_frame = true;
                last_emit = t;
                settle_remaining = TR_SETTLE_STEPS;
                dirty = false;
            }
            next_grab = now + interval;
        }

        now = mono_us();
        if (settle_remaining > 0 && has_frame && !dirty) {
            int i = TR_SETTLE_STEPS - settle_remaining;
            if (i < 0) i = 0;
            if (now >= last_emit + (int64_t)k_settle_intervals_ms[i] * 1000LL) {
                pthread_mutex_lock(&cap->mu);
                if (cap->mb_has_frame && !cap->mb_has_new && cap->worker_idx < 0) {
                    cap->mb_is_settle = true;
                    cap->mb_pts_us = now;
                    cap->mb_has_new = true;
                    pthread_cond_signal(&cap->cv);
                }
                pthread_mutex_unlock(&cap->mu);
                settle_remaining--;
                last_emit = now;
            }
        }
        if (!dirty && next_grab < now) next_grab = now;
    }

    pthread_mutex_lock(&cap->mu);
    cap->mb_stop = true;
    pthread_cond_broadcast(&cap->cv);
    pthread_mutex_unlock(&cap->mu);
    pthread_join(cap->worker, NULL);
    cap->worker_started = false;
    x11cap_close(&x);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

static void wake(tr_capture_t *cap) {
    if (cap && cap->wake_fd >= 0) {
        uint64_t one = 1;
        ssize_t ign = write(cap->wake_fd, &one, sizeof(one));
        (void)ign;
    }
}

tr_capture_t *tr_capture_create(const char *display_id, int target_fps,
                                tr_frame_cb on_frame, void *userdata) {
    if (!on_frame) return NULL;
    tr_capture_t *cap = (tr_capture_t *)calloc(1, sizeof(*cap));
    if (!cap) return NULL;
    cap->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (cap->wake_fd < 0) {
        free(cap);
        return NULL;
    }
    pthread_mutex_init(&cap->mu, NULL);
    pthread_cond_init(&cap->cv, NULL);
    if (display_id && display_id[0]) {
        snprintf(cap->display_id, sizeof(cap->display_id), "%s", display_id);
    }
    cap->target_fps = target_fps > 0 ? target_fps : 60;
    cap->on_frame = on_frame;
    cap->userdata = userdata;
    cap->mb_idx = -1;
    cap->worker_idx = -1;
    atomic_init(&cap->stop_req, false);
    atomic_init(&cap->settle_req, false);
    atomic_init(&cap->show_cursor, false);
    atomic_init(&cap->force_grab, false);
    return cap;
}

int tr_capture_start(tr_capture_t *cap) {
    if (!cap || cap->started) return -1;
    tr_x11_wake_display();
    atomic_store(&cap->stop_req, false);
    atomic_store(&cap->force_grab, true);
    if (pthread_create(&cap->thread, NULL, capture_main, cap) != 0) return -1;
    cap->started = true;
    return 0;
}

void tr_capture_stop(tr_capture_t *cap) {
    if (!cap || !cap->started) return;
    atomic_store(&cap->stop_req, true);
    wake(cap);
    pthread_join(cap->thread, NULL);
    cap->started = false;
}

void tr_capture_set_show_cursor(tr_capture_t *cap, bool show) {
    if (!cap) return;
    if (atomic_exchange(&cap->show_cursor, show) != show) {
        atomic_store(&cap->force_grab, true);
        wake(cap);
    }
}

void tr_capture_disable_dmabuf(tr_capture_t *cap) {
    (void)cap; /* X11 backend never produces DMA-BUF frames. */
}

void tr_capture_request_settle(tr_capture_t *cap) {
    if (!cap) return;
    atomic_store(&cap->settle_req, true);
    wake(cap);
}

void tr_capture_destroy(tr_capture_t *cap) {
    if (!cap) return;
    tr_capture_stop(cap);
    for (int i = 0; i < TR_X11_SLOTS; i++) free(cap->slots[i].data);
    if (cap->wake_fd >= 0) close(cap->wake_fd);
    pthread_cond_destroy(&cap->cv);
    pthread_mutex_destroy(&cap->mu);
    free(cap);
}
