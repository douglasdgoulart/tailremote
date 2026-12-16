/* Test helper: keeps the X screen changing (a window cycling colours every
 * 40 ms) so the host's damage-driven capture produces a steady frame stream.
 * Usage: x11_animator [seconds]   (default: run until killed) */
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 0;
    Display *d = XOpenDisplay(NULL);
    if (!d) {
        fprintf(stderr, "x11_animator: cannot open display\n");
        return 1;
    }
    int sw = DisplayWidth(d, DefaultScreen(d)), sh = DisplayHeight(d, DefaultScreen(d));
    XSetWindowAttributes a = {.override_redirect = True, .background_pixel = 0};
    Window w = XCreateWindow(d, DefaultRootWindow(d), sw / 4, sh / 4, (unsigned)sw / 2,
                             (unsigned)sh / 2, 0, CopyFromParent, InputOutput, CopyFromParent,
                             CWOverrideRedirect | CWBackPixel, &a);
    XMapRaised(d, w);
    time_t end = time(NULL) + seconds;
    for (unsigned long i = 0; seconds == 0 || time(NULL) < end; i++) {
        XSetWindowBackground(d, w, ((i * 37) & 0xFF) << 16 | ((i * 91) & 0xFF) << 8 | (i * 13 & 0xFF));
        XClearWindow(d, w);
        XFlush(d);
        usleep(40000);
    }
    XCloseDisplay(d);
    return 0;
}
