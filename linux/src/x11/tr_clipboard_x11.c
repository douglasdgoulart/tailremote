/*
 * X11 CLIPBOARD backend implementing tr_clipboard_read / tr_clipboard_write.
 *
 * Writing: a background thread owns the CLIPBOARD selection on a hidden
 * window and serves every target we can offer for the stored data
 * (text: UTF8_STRING/STRING/TEXT/text/plain*, files: text/uri-list +
 * x-special/gnome-copied-files so Nemo/Nautilus paste real files), with
 * INCR for large payloads. No xclip/xsel needed.
 *
 * Reading: a short-lived connection asks the current owner for TARGETS,
 * picks the best match and converts it, handling INCR.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_input.h"
#include "tr_x11.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

enum {
    CLIP_MAX_BYTES = 16 * 1024 * 1024,
    CLIP_TIMEOUT_MS = 1500,
    MAX_ENTRIES = 8,
    MAX_INCR = 8,
    INCR_CHUNK = 256 * 1024,
};

typedef struct {
    char     target[64];
    uint8_t *data;
    size_t   len;
} entry_t;

typedef struct {
    bool    used;
    Window  requestor;
    Atom    property;
    Atom    type;
    uint8_t *data; /* owned copy */
    size_t  len;
    size_t  off;
    bool    sent_final;
} incr_t;

static struct {
    pthread_once_t  once;
    pthread_mutex_t mu;
    bool            ok;
    int             wake_fd;
    pthread_t       thread;
    entry_t         entries[MAX_ENTRIES];
    int             n_entries;
    bool            want_own;      /* new data waiting to be announced */
    uint64_t        generation;
    uint64_t        owned_generation;
    bool            own_ok;
    pthread_cond_t  own_cv;
    unsigned long   owner_win;
} g = {.once = PTHREAD_ONCE_INIT, .mu = PTHREAD_MUTEX_INITIALIZER, .own_cv = PTHREAD_COND_INITIALIZER};

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void clear_entries_locked(void) {
    for (int i = 0; i < g.n_entries; i++) free(g.entries[i].data);
    g.n_entries = 0;
}

static bool add_entry_locked(const char *target, const uint8_t *data, size_t len) {
    if (g.n_entries >= MAX_ENTRIES) return false;
    entry_t *e = &g.entries[g.n_entries];
    e->data = (uint8_t *)malloc(len ? len : 1);
    if (!e->data) return false;
    if (len) memcpy(e->data, data, len);
    e->len = len;
    snprintf(e->target, sizeof(e->target), "%s", target);
    g.n_entries++;
    return true;
}

/* ---------------- owner thread ---------------- */

typedef struct {
    Display *dpy;
    Window   win;
    Atom     clipboard, targets, timestamp, multiple, incr, utf8, text, atom_pair;
    Time     own_time;
    incr_t   transfers[MAX_INCR];
    long     max_chunk;
} owner_t;

static Time get_server_time(owner_t *o) {
    Atom prop = XInternAtom(o->dpy, "TR_TIMESTAMP", False);
    unsigned char dummy = 0;
    XChangeProperty(o->dpy, o->win, prop, XA_STRING, 8, PropModeAppend, &dummy, 0);
    XFlush(o->dpy);
    int64_t deadline = now_ms() + 500;
    XEvent ev;
    while (now_ms() < deadline) {
        if (XCheckTypedWindowEvent(o->dpy, o->win, PropertyNotify, &ev) &&
            ev.xproperty.atom == prop) {
            return ev.xproperty.time;
        }
        usleep(1000);
    }
    return CurrentTime;
}

static void send_notify(owner_t *o, const XSelectionRequestEvent *rq, Atom property) {
    XEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.xselection.type = SelectionNotify;
    ev.xselection.display = rq->display;
    ev.xselection.requestor = rq->requestor;
    ev.xselection.selection = rq->selection;
    ev.xselection.target = rq->target;
    ev.xselection.property = property;
    ev.xselection.time = rq->time;
    XSendEvent(o->dpy, rq->requestor, False, 0, &ev);
}

/* Returns the property to report (None on refusal). */
static Atom serve_target(owner_t *o, Window requestor, Atom target, Atom property) {
    if (property == None) property = target; /* obsolete clients */

    if (target == o->targets) {
        Atom list[MAX_ENTRIES + 3];
        int n = 0;
        list[n++] = o->targets;
        list[n++] = o->timestamp;
        pthread_mutex_lock(&g.mu);
        for (int i = 0; i < g.n_entries; i++) {
            list[n++] = XInternAtom(o->dpy, g.entries[i].target, False);
        }
        pthread_mutex_unlock(&g.mu);
        XChangeProperty(o->dpy, requestor, property, XA_ATOM, 32, PropModeReplace,
                        (unsigned char *)list, n);
        return property;
    }
    if (target == o->timestamp) {
        long t = (long)o->own_time;
        XChangeProperty(o->dpy, requestor, property, XA_INTEGER, 32, PropModeReplace,
                        (unsigned char *)&t, 1);
        return property;
    }

    char *tname = XGetAtomName(o->dpy, target);
    if (!tname) return None;
    uint8_t *copy = NULL;
    size_t len = 0;
    bool found = false;
    pthread_mutex_lock(&g.mu);
    for (int i = 0; i < g.n_entries; i++) {
        if (strcmp(g.entries[i].target, tname) == 0) {
            len = g.entries[i].len;
            copy = (uint8_t *)malloc(len ? len : 1);
            if (copy && len) memcpy(copy, g.entries[i].data, len);
            found = copy != NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g.mu);
    XFree(tname);
    if (!found) return None;

    Atom type = (target == o->text) ? o->utf8 : target;
    if ((long)len <= o->max_chunk) {
        XChangeProperty(o->dpy, requestor, property, type, 8, PropModeReplace, copy, (int)len);
        free(copy);
        return property;
    }

    /* INCR transfer */
    incr_t *slot = NULL;
    for (int i = 0; i < MAX_INCR; i++) {
        if (!o->transfers[i].used) { slot = &o->transfers[i]; break; }
    }
    if (!slot) {
        free(copy);
        return None;
    }
    memset(slot, 0, sizeof(*slot));
    slot->used = true;
    slot->requestor = requestor;
    slot->property = property;
    slot->type = type;
    slot->data = copy;
    slot->len = len;
    XSelectInput(o->dpy, requestor, PropertyChangeMask);
    long sz = (long)len;
    XChangeProperty(o->dpy, requestor, property, o->incr, 32, PropModeReplace,
                    (unsigned char *)&sz, 1);
    return property;
}

static void handle_request(owner_t *o, XSelectionRequestEvent *rq) {
    Atom reply = None;
    if (rq->selection == o->clipboard) {
        if (rq->target == o->multiple && rq->property != None) {
            Atom actual = None;
            int fmt = 0;
            unsigned long n = 0, after = 0;
            unsigned char *prop = NULL;
            if (XGetWindowProperty(o->dpy, rq->requestor, rq->property, 0, 1024, False,
                                   AnyPropertyType, &actual, &fmt, &n, &after, &prop) == Success &&
                prop && fmt == 32) {
                Atom *pairs = (Atom *)prop;
                for (unsigned long i = 0; i + 1 < n; i += 2) {
                    if (serve_target(o, rq->requestor, pairs[i], pairs[i + 1]) == None) {
                        pairs[i + 1] = None;
                    }
                }
                XChangeProperty(o->dpy, rq->requestor, rq->property, o->atom_pair, 32,
                                PropModeReplace, prop, (int)n);
                reply = rq->property;
            }
            if (prop) XFree(prop);
        } else {
            reply = serve_target(o, rq->requestor, rq->target, rq->property);
        }
    }
    send_notify(o, rq, reply);
    XFlush(o->dpy);
}

static void handle_incr_progress(owner_t *o, XPropertyEvent *pe) {
    if (pe->state != PropertyDelete) return;
    for (int i = 0; i < MAX_INCR; i++) {
        incr_t *s = &o->transfers[i];
        if (!s->used || s->requestor != pe->window || s->property != pe->atom) continue;
        size_t chunk = s->len - s->off;
        if (chunk > INCR_CHUNK) chunk = INCR_CHUNK;
        XChangeProperty(o->dpy, s->requestor, s->property, s->type, 8, PropModeReplace,
                        s->data + s->off, (int)chunk);
        s->off += chunk;
        if (chunk == 0) {
            free(s->data);
            memset(s, 0, sizeof(*s));
        }
        XFlush(o->dpy);
        return;
    }
}

static void *owner_main(void *arg) {
    owner_t *o = (owner_t *)arg;
    int xfd = ConnectionNumber(o->dpy);
    for (;;) {
        pthread_mutex_lock(&g.mu);
        bool announce = g.want_own;
        uint64_t gen = g.generation;
        g.want_own = false;
        pthread_mutex_unlock(&g.mu);
        if (announce) {
            o->own_time = get_server_time(o);
            XSetSelectionOwner(o->dpy, o->clipboard, o->win, o->own_time);
            bool ok = XGetSelectionOwner(o->dpy, o->clipboard) == o->win;
            pthread_mutex_lock(&g.mu);
            g.owned_generation = gen;
            g.own_ok = ok;
            pthread_cond_broadcast(&g.own_cv);
            pthread_mutex_unlock(&g.mu);
        }

        while (XPending(o->dpy) > 0) {
            XEvent ev;
            XNextEvent(o->dpy, &ev);
            if (ev.type == SelectionRequest) {
                handle_request(o, &ev.xselectionrequest);
            } else if (ev.type == SelectionClear && ev.xselectionclear.selection == o->clipboard) {
                pthread_mutex_lock(&g.mu);
                if (!g.want_own) clear_entries_locked();
                pthread_mutex_unlock(&g.mu);
            } else if (ev.type == PropertyNotify) {
                handle_incr_progress(o, &ev.xproperty);
            }
        }

        struct pollfd p[2] = {{xfd, POLLIN, 0}, {g.wake_fd, POLLIN, 0}};
        if (poll(p, 2, 1000) > 0 && (p[1].revents & POLLIN)) {
            uint64_t v;
            ssize_t ign = read(g.wake_fd, &v, sizeof(v));
            (void)ign;
        }
    }
    return NULL;
}

static void init_owner(void) {
    static owner_t o;
    memset(&o, 0, sizeof(o));
    o.dpy = tr_x11_open_display();
    if (!o.dpy) return;
    o.win = XCreateSimpleWindow(o.dpy, DefaultRootWindow(o.dpy), -10, -10, 1, 1, 0, 0, 0);
    XSelectInput(o.dpy, o.win, PropertyChangeMask);
    g.owner_win = (unsigned long)o.win;
    o.clipboard = XInternAtom(o.dpy, "CLIPBOARD", False);
    o.targets = XInternAtom(o.dpy, "TARGETS", False);
    o.timestamp = XInternAtom(o.dpy, "TIMESTAMP", False);
    o.multiple = XInternAtom(o.dpy, "MULTIPLE", False);
    o.incr = XInternAtom(o.dpy, "INCR", False);
    o.utf8 = XInternAtom(o.dpy, "UTF8_STRING", False);
    o.text = XInternAtom(o.dpy, "TEXT", False);
    o.atom_pair = XInternAtom(o.dpy, "ATOM_PAIR", False);
    long maxreq = XExtendedMaxRequestSize(o.dpy);
    if (maxreq <= 0) maxreq = XMaxRequestSize(o.dpy);
    o.max_chunk = maxreq * 4 - 1024;
    if (o.max_chunk > INCR_CHUNK) o.max_chunk = INCR_CHUNK;
    g.wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (g.wake_fd < 0) return;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    g.ok = pthread_create(&g.thread, &attr, owner_main, &o) == 0;
    pthread_attr_destroy(&attr);
}

/* Convert "file:///a%20b\r\nfile:///c\r\n" into the Nautilus/Nemo format. */
char *tr_x11_uri_list_to_gnome(const uint8_t *data, size_t len, size_t *out_len) {
    char *out = (char *)malloc(len + 16);
    if (!out) return NULL;
    size_t n = (size_t)snprintf(out, 16, "copy");
    size_t i = 0;
    while (i < len) {
        size_t j = i;
        while (j < len && data[j] != '\r' && data[j] != '\n') j++;
        if (j > i && data[i] != '#') {
            out[n++] = '\n';
            memcpy(out + n, data + i, j - i);
            n += j - i;
        }
        while (j < len && (data[j] == '\r' || data[j] == '\n')) j++;
        i = j;
    }
    out[n] = '\0';
    *out_len = n;
    return out;
}

int tr_clipboard_write(const char *mime, const uint8_t *data, size_t len) {
    if (!data && len > 0) return -1;
    if (len > CLIP_MAX_BYTES) return -1;
    pthread_once(&g.once, init_owner);
    if (!g.ok) return -1;
    const char *m = (mime && mime[0]) ? mime : "text/plain;charset=utf-8";

    pthread_mutex_lock(&g.mu);
    clear_entries_locked();
    bool ok = true;
    if (strncmp(m, "text/plain", 10) == 0 || strcmp(m, "UTF8_STRING") == 0) {
        ok = add_entry_locked("UTF8_STRING", data, len) &&
             add_entry_locked("text/plain;charset=utf-8", data, len) &&
             add_entry_locked("text/plain", data, len) &&
             add_entry_locked("STRING", data, len) &&
             add_entry_locked("TEXT", data, len);
    } else if (strcmp(m, "text/uri-list") == 0) {
        size_t glen = 0;
        char *gnome = tr_x11_uri_list_to_gnome(data, len, &glen);
        ok = add_entry_locked("text/uri-list", data, len) &&
             (!gnome || add_entry_locked("x-special/gnome-copied-files", (uint8_t *)gnome, glen)) &&
             add_entry_locked("UTF8_STRING", data, len);
        free(gnome);
    } else if (strcmp(m, "text/html") == 0) {
        ok = add_entry_locked("text/html", data, len);
    } else {
        ok = add_entry_locked(m, data, len);
    }
    if (!ok) {
        clear_entries_locked();
        pthread_mutex_unlock(&g.mu);
        return -1;
    }
    g.want_own = true;
    uint64_t gen = ++g.generation;
    pthread_mutex_unlock(&g.mu);

    uint64_t one = 1;
    ssize_t ign = write(g.wake_fd, &one, sizeof(one));
    (void)ign;

    /* Wait until the owner thread has claimed the selection. */
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 2;
    pthread_mutex_lock(&g.mu);
    while (g.owned_generation < gen) {
        if (pthread_cond_timedwait(&g.own_cv, &g.mu, &until) == ETIMEDOUT) break;
    }
    bool owned = g.owned_generation >= gen && g.own_ok;
    pthread_mutex_unlock(&g.mu);
    return owned ? 0 : -1;
}

/* ---------------- reading ---------------- */

static bool dbg_on(void) {
    static int v = -1;
    if (v < 0) v = getenv("TR_X11_DEBUG") ? 1 : 0;
    return v == 1;
}
#define CLIP_DBG(...) do { if (dbg_on()) fprintf(stderr, "[clip-x11] " __VA_ARGS__); } while (0)

static bool wait_event(Display *d, Window w, int type, XEvent *out, int64_t deadline) {
    int fd = ConnectionNumber(d);
    for (;;) {
        if (XCheckTypedWindowEvent(d, w, type, out)) return true;
        int64_t rem = deadline - now_ms();
        if (rem <= 0) return false;
        struct pollfd p = {fd, POLLIN, 0};
        poll(&p, 1, (int)(rem > 50 ? 50 : rem));
    }
}

static int fetch_target(Display *d, Window w, Atom sel, Atom target, Atom incr_atom,
                        uint8_t **out, size_t *out_len) {
    Atom prop = XInternAtom(d, "TR_CLIP", False);
    XDeleteProperty(d, w, prop);
    XSync(d, False);
    /* Drop PropertyNotify events left over from an earlier fetch on this
     * window, so the INCR state machine below only sees fresh ones. */
    XEvent stale;
    while (XCheckTypedWindowEvent(d, w, PropertyNotify, &stale)) {
    }
    XConvertSelection(d, sel, target, prop, w, CurrentTime);
    XFlush(d);
    int64_t deadline = now_ms() + CLIP_TIMEOUT_MS;
    XEvent ev;
    if (!wait_event(d, w, SelectionNotify, &ev, deadline)) return -1;
    if (ev.xselection.property == None) return -1;

    Atom type = None;
    int fmt = 0;
    unsigned long n = 0, after = 0;
    unsigned char *pd = NULL;
    if (XGetWindowProperty(d, w, prop, 0, 0, False, AnyPropertyType, &type, &fmt, &n, &after,
                           &pd) != Success) {
        return -1;
    }
    if (pd) XFree(pd);
    if (dbg_on()) {
        char *tn = type ? XGetAtomName(d, type) : NULL;
        CLIP_DBG("fetch type=%s fmt=%d after=%lu\n", tn ? tn : "None", fmt, after);
        if (tn) XFree(tn);
    }

    size_t cap = 0, len = 0;
    uint8_t *buf = NULL;

    if (type == incr_atom) {
        /* Events arrive in order: [NewValue(INCR) stale] Delete(ours) NewValue(chunk)...
         * Only a NewValue seen after our own Delete is a real chunk. */
        XDeleteProperty(d, w, prop);
        XFlush(d);
        for (;;) {
            XEvent pe;
            bool got = false;
            bool armed = false;
            int64_t dl = now_ms() + CLIP_TIMEOUT_MS;
            while (wait_event(d, w, PropertyNotify, &pe, dl)) {
                if (pe.xproperty.atom != prop) continue;
                if (pe.xproperty.state == PropertyDelete) {
                    armed = true;
                } else if (armed) {
                    got = true;
                    break;
                }
            }
            if (!got) {
                CLIP_DBG("incr timeout after %zu bytes\n", len);
                free(buf);
                return -1;
            }
            unsigned char *chunk = NULL;
            if (XGetWindowProperty(d, w, prop, 0, CLIP_MAX_BYTES / 4, True, AnyPropertyType, &type,
                                   &fmt, &n, &after, &chunk) != Success) {
                free(buf);
                return -1;
            }
            size_t clen = n * (size_t)(fmt == 32 ? sizeof(long) : (size_t)fmt / 8);
            CLIP_DBG("incr chunk %zu bytes (total %zu)\n", clen, len + clen);
            if (clen == 0) {
                if (chunk) XFree(chunk);
                break;
            }
            if (len + clen > CLIP_MAX_BYTES) {
                if (chunk) XFree(chunk);
                free(buf);
                return -1;
            }
            if (len + clen > cap) {
                cap = (len + clen) * 2;
                uint8_t *nb = (uint8_t *)realloc(buf, cap);
                if (!nb) {
                    XFree(chunk);
                    free(buf);
                    return -1;
                }
                buf = nb;
            }
            memcpy(buf + len, chunk, clen);
            len += clen;
            XFree(chunk);
            XFlush(d);
        }
    } else {
        unsigned char *all = NULL;
        if (XGetWindowProperty(d, w, prop, 0, CLIP_MAX_BYTES / 4, True, AnyPropertyType, &type,
                               &fmt, &n, &after, &all) != Success) {
            return -1;
        }
        size_t unit = fmt == 32 ? sizeof(long) : (size_t)(fmt ? fmt : 8) / 8;
        len = n * unit;
        buf = (uint8_t *)malloc(len + 1);
        if (!buf) {
            if (all) XFree(all);
            return -1;
        }
        if (len) memcpy(buf, all, len);
        if (all) XFree(all);
    }
    *out = buf;
    *out_len = len;
    return 0;
}

static bool owned_by_us_copy(const char *pref, char *mime_out, size_t mime_cap,
                             uint8_t **data_out, size_t *len_out) {
    if (!g.ok) return false;
    bool done = false;
    pthread_mutex_lock(&g.mu);
    const char *order[] = {pref, "UTF8_STRING", "text/html", "image/png", "text/uri-list"};
    for (size_t k = 0; k < sizeof(order) / sizeof(order[0]); k++) {
        const char *want = order[k];
        if (!want || !want[0]) continue;
        for (int i = 0; i < g.n_entries && !done; i++) {
            if (strcmp(g.entries[i].target, want) == 0) {
                *data_out = (uint8_t *)malloc(g.entries[i].len + 1);
                if (*data_out) {
                    memcpy(*data_out, g.entries[i].data, g.entries[i].len);
                    *len_out = g.entries[i].len;
                    const char *m = strcmp(want, "UTF8_STRING") == 0 ? "text/plain;charset=utf-8" : want;
                    if (mime_out && mime_cap) snprintf(mime_out, mime_cap, "%s", m);
                    done = true;
                }
            }
        }
        if (done) break;
    }
    pthread_mutex_unlock(&g.mu);
    return done;
}

int tr_clipboard_read(char *mime_out, size_t mime_cap, uint8_t **data_out, size_t *len_out) {
    if (!data_out || !len_out) return -1;
    *data_out = NULL;
    *len_out = 0;
    char hint[128] = {0};
    if (mime_out && mime_cap && mime_out[0]) snprintf(hint, sizeof(hint), "%s", mime_out);

    Display *d = tr_x11_open_display();
    if (!d) return -1;
    Atom sel = XInternAtom(d, "CLIPBOARD", False);
    Atom targets_atom = XInternAtom(d, "TARGETS", False);
    Atom incr_atom = XInternAtom(d, "INCR", False);
    Window owner = XGetSelectionOwner(d, sel);
    if (owner == None) {
        XCloseDisplay(d);
        return -1;
    }

    pthread_once(&g.once, init_owner);
    int rc = -1;
    /* Our own selection: answer directly instead of round-tripping through X. */
    if (g.ok && (unsigned long)owner == g.owner_win) {
        if (owned_by_us_copy(hint, mime_out, mime_cap, data_out, len_out)) {
            XCloseDisplay(d);
            return 0;
        }
    }

    Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), -10, -10, 1, 1, 0, 0, 0);
    XSelectInput(d, w, PropertyChangeMask);

    char chosen[128] = {0};
    uint8_t *tbuf = NULL;
    size_t tlen = 0;
    if (fetch_target(d, w, sel, targets_atom, incr_atom, &tbuf, &tlen) == 0 && tbuf) {
        Atom *list = (Atom *)tbuf;
        size_t count = tlen / sizeof(long);
        const char *prefs[] = {hint, "UTF8_STRING", "text/plain;charset=utf-8", "text/plain",
                               "STRING", "image/png"};
        for (size_t p = 0; p < sizeof(prefs) / sizeof(prefs[0]); p++) {
            if (!prefs[p][0]) continue;
            for (size_t i = 0; i < count && !chosen[0]; i++) {
                char *nm = XGetAtomName(d, list[i]);
                if (nm && strcmp(nm, prefs[p]) == 0) snprintf(chosen, sizeof(chosen), "%s", nm);
                if (nm) XFree(nm);
            }
            if (chosen[0]) break;
        }
        free(tbuf);
    }
    if (!chosen[0]) snprintf(chosen, sizeof(chosen), "%s", "UTF8_STRING");

    rc = fetch_target(d, w, sel, XInternAtom(d, chosen, False), incr_atom, data_out, len_out);
    if (rc != 0 && strcmp(chosen, "STRING") != 0) {
        snprintf(chosen, sizeof(chosen), "%s", "STRING");
        rc = fetch_target(d, w, sel, XA_STRING, incr_atom, data_out, len_out);
    }
    if (rc == 0 && mime_out && mime_cap) {
        bool is_text = strcmp(chosen, "UTF8_STRING") == 0 || strcmp(chosen, "STRING") == 0 ||
                       strncmp(chosen, "text/plain", 10) == 0;
        snprintf(mime_out, mime_cap, "%s", is_text ? "text/plain;charset=utf-8" : chosen);
    }
    XDestroyWindow(d, w);
    XCloseDisplay(d);
    return rc;
}
