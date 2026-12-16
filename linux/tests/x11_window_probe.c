/* Test helper: wait for a top-level window with the given WM_CLASS, check it
 * shows a rendered UI (not a blank fill), optionally save it as PPM, then ask
 * it to close with WM_DELETE_WINDOW.
 * Usage: x11_window_probe <res_class> [timeout_s] [out.ppm]
 * Exit: 0 ok, 2 window not found, 3 blank window. */
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static Window find_by_class(Display *d, Window w, const char *cls) {
    XClassHint ch;
    if (XGetClassHint(d, w, &ch)) {
        int match = ch.res_class && strcmp(ch.res_class, cls) == 0;
        if (ch.res_name) XFree(ch.res_name);
        if (ch.res_class) XFree(ch.res_class);
        if (match) {
            XWindowAttributes wa;
            if (XGetWindowAttributes(d, w, &wa) && wa.map_state == IsViewable) return w;
        }
    }
    Window root, parent, *kids = NULL;
    unsigned n = 0;
    Window found = None;
    if (XQueryTree(d, w, &root, &parent, &kids, &n)) {
        for (unsigned i = 0; i < n && found == None; i++) found = find_by_class(d, kids[i], cls);
        if (kids) XFree(kids);
    }
    return found;
}

int main(int argc, char **argv) {
    if (argc < 2) return 64;
    int timeout = argc > 2 ? atoi(argv[2]) : 10;
    Display *d = XOpenDisplay(NULL);
    if (!d) return 1;
    Window w = None;
    for (time_t end = time(NULL) + timeout; w == None && time(NULL) <= end; usleep(100000)) {
        w = find_by_class(d, DefaultRootWindow(d), argv[1]);
    }
    if (w == None) {
        fprintf(stderr, "probe: no window with class %s\n", argv[1]);
        return 2;
    }
    usleep(700000); /* let the first frame land */
    XWindowAttributes wa;
    XGetWindowAttributes(d, w, &wa);
    XImage *img = XGetImage(d, w, 0, 0, (unsigned)wa.width, (unsigned)wa.height, AllPlanes, ZPixmap);
    if (!img) return 3;
    /* Count distinct colours on a coarse grid: a rendered UI has many. */
    unsigned long seen[256];
    int nseen = 0;
    for (int y = 0; y < wa.height; y += 7) {
        for (int x = 0; x < wa.width; x += 7) {
            unsigned long px = XGetPixel(img, x, y) & 0xFFFFFF;
            int dup = 0;
            for (int i = 0; i < nseen; i++) dup |= seen[i] == px;
            if (!dup && nseen < 256) seen[nseen++] = px;
        }
    }
    if (argc > 3) {
        FILE *f = fopen(argv[3], "wb");
        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", wa.width, wa.height);
            for (int y = 0; y < wa.height; y++)
                for (int x = 0; x < wa.width; x++) {
                    unsigned long px = XGetPixel(img, x, y);
                    unsigned char rgb[3] = {(unsigned char)(px >> 16), (unsigned char)(px >> 8), (unsigned char)px};
                    fwrite(rgb, 1, 3, f);
                }
            fclose(f);
        }
    }
    XDestroyImage(img);
    printf("probe: window %dx%d, %d distinct colours\n", wa.width, wa.height, nseen);
    Atom proto = XInternAtom(d, "WM_PROTOCOLS", False), del = XInternAtom(d, "WM_DELETE_WINDOW", False);
    XEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.xclient.type = ClientMessage;
    ev.xclient.window = w;
    ev.xclient.message_type = proto;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = (long)del;
    ev.xclient.data.l[1] = CurrentTime;
    XSendEvent(d, w, False, NoEventMask, &ev);
    XFlush(d);
    XCloseDisplay(d);
    return nseen >= 8 ? 0 : 3;
}
