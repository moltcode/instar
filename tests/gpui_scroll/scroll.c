#define _POSIX_C_SOURCE 200809L
#include "instar_ffi.h"
#include <X11/Xlib.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static Window find_window(Display *display, Window root) {
    char *title = NULL;
    if (XFetchName(display, root, &title) && title) {
        bool found = !strcmp(title, "GPUI scroll benchmark");
        XFree(title);
        if (found) return root;
    }
    Window parent, *children = NULL, screen_root, found = None;
    unsigned count;
    if (XQueryTree(display, root, &screen_root, &parent, &children, &count)) {
        for (unsigned i = 0; i < count && !found; i++) found = find_window(display, children[i]);
    }
    if (children) XFree(children);
    return found;
}

static void tick(struct timespec *next, long interval) {
    next->tv_nsec += interval;
    if (next->tv_nsec >= 1000000000) {
        next->tv_sec++;
        next->tv_nsec -= 1000000000;
    }
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, next, NULL);
}

static void *send_scroll(void *unused) {
    (void)unused;
    Display *display = XOpenDisplay(NULL);
    if (!display) return NULL;
    Window root = DefaultRootWindow(display);
    Window window = find_window(display, root);
    if (!window) {
        XCloseDisplay(display);
        return NULL;
    }
    const char *frequency = getenv("INSTAR_SCROLL_HZ");
    long interval = 1000000000L / (frequency && !strcmp(frequency, "120") ? 120 : 60);
    bool resize = getenv("INSTAR_SCROLL_RESIZE") != NULL;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    // Deliver wheel packets directly and finish partly scrolled.
    for (unsigned i = 0; i < 480; i++) {
        if (resize && (i == 10 || i == 20)) XResizeWindow(display, window, i == 10 ? 760 : 720, 560);
        XEvent event = {.xbutton = {.type = ButtonPress, .display = display, .window = window,
            .root = root, .x = 240, .y = 260, .same_screen = True, .button = i < 300 ? Button5 : Button4}};
        XSendEvent(display, window, False, ButtonPressMask, &event);
        XFlush(display);
        tick(&next, interval);
    }
    Atom protocols = XInternAtom(display, "WM_PROTOCOLS", False);
    Atom close = XInternAtom(display, "WM_DELETE_WINDOW", False);
    XEvent event = {.xclient = {.type = ClientMessage, .display = display, .window = window,
        .message_type = protocols, .format = 32, .data.l = {(long)close, CurrentTime}}};
    XSendEvent(display, window, False, NoEventMask, &event);
    XCloseDisplay(display);
    return NULL;
}

V gpui_scroll_bench_start_scroll(int argc, V *args) {
    (void)argc;
    (void)args;
    static bool started;
    if (!started) {
        pthread_t thread;
        if (!pthread_create(&thread, NULL, send_scroll, NULL)) {
            started = true;
            pthread_detach(thread);
        }
    }
    return VUNIT;
}
