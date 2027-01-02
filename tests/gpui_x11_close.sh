#!/bin/sh
# Run under xvfb-run or an isolated X11 session.
set -eu
cd "$(dirname "$0")/.."
work=$(mktemp -d "$PWD/bin/gpui-x11-close.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
mkdir "$work/src"
cat > "$work/instar.toml" <<'MANIFEST'
[package]
name = "gpui_x11_close"
version = "0.1.0"

[dependencies]
gpui = { path = "../../libraries/packages/gpui" }
ui = { path = "../../libraries/packages/ui" }
MANIFEST
cat > "$work/src/main.ins" <<'INSTAR'
import gpui
import std::option

struct Panel {}

impl gpui::Render for Panel
  fn render(self, cx: gpui::Context) -> gpui::AnyElement
    gpui::div().child("Close test").into_any_element()

fn main() -> Unit
  let app = gpui::app(Panel {})
  let second = app.open_window(gpui::window_options("Instar close second", 200, 120), |_, _| Panel {})
  match app.run(gpui::window_options("Instar close first", 200, 120))
    Ok(_) => ()
    Err(reason) => panic(reason)
  assert(not second.into_any().snapshot().map_or(false, |_| true) and app.window_handles().len() == 0)
INSTAR
cat > "$work/send.c" <<'C'
#include <X11/Xlib.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>

static Window find_window(Display *display, Window parent, const char *title) {
    Window root, owner, *children = NULL;
    unsigned count = 0;
    char *name = NULL;
    bool matches = XFetchName(display, parent, &name) && name && strcmp(name, title) == 0;
    if (name) XFree(name);
    if (matches) return parent;
    if (!XQueryTree(display, parent, &root, &owner, &children, &count)) return None;
    Window found = None;
    for (unsigned i = 0; i < count && found == None; i++) found = find_window(display, children[i], title);
    if (children) XFree(children);
    return found;
}

static bool close_window(Display *display, Window window) {
    XSelectInput(display, window, StructureNotifyMask);
    XEvent request = {0};
    request.xclient.type = ClientMessage;
    request.xclient.window = window;
    request.xclient.message_type = XInternAtom(display, "WM_PROTOCOLS", False);
    request.xclient.format = 32;
    request.xclient.data.l[0] = (long)XInternAtom(display, "WM_DELETE_WINDOW", False);
    if (!XSendEvent(display, window, False, NoEventMask, &request)) return false;
    XFlush(display);
    for (;;) {
        XEvent event;
        XWindowEvent(display, window, StructureNotifyMask, &event);
        if (event.type == DestroyNotify) return true;
    }
}

int main(void) {
    Display *display = XOpenDisplay(NULL);
    if (!display) return 1;
    Window first = None, second = None;
    while (first == None || second == None) {
        first = find_window(display, DefaultRootWindow(display), "Instar close first");
        second = find_window(display, DefaultRootWindow(display), "Instar close second");
        if (first == None || second == None) usleep(1000);
    }
    bool closed = close_window(display, first) && close_window(display, second);
    XCloseDisplay(display);
    return closed ? 0 : 1;
}
C

${CC:-cc} "$work/send.c" -o "$work/send" $(pkg-config --cflags --libs x11)
./instar pkg sync "$work"
./instar build "$work" -o "$work/close"
timeout 10s "$work/send" &
sender=$!
app_status=0
timeout 10s "$work/close" || app_status=$?
wait "$sender"
test "$app_status" -eq 0
echo "PASS WM_DELETE_WINDOW closed both windows and returned Ok"
