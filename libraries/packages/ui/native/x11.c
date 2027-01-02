#include "linux_render.h"
#include "color.h"

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/XKBlib.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <cairo-xlib.h>
#include <stdlib.h>
#include <locale.h>
#include <string.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <unistd.h>

typedef struct UiX11Window {
    struct UiX11Window *next;
    int64_t id;
    Display *display;
    Window window;
    Window retired_window;
    Window owner;
    Window requested_owner;
    Atom wm_protocols, wm_delete, clipboard, targets, utf8, property, paste;
    XIM input_method;
    XIC input_context;
    bool held_keys[256];
    cairo_surface_t *output, *image;
    UiVulkan *vulkan;
    UiLinuxBackend backend;
    UiEventTarget events;
    int width, height;
    bool closed, mapped;
    Cursor cursor;
    int cursor_style;
    char *text;
    size_t text_size;
    Time last_press;
    unsigned last_button;
    int last_x, last_y, clicks;
} UiX11Window;

static UiX11Window *windows;
static UiX11Window *selected;
#define shell (*selected)

bool ui_select_window(int64_t id) {
    selected = windows;
    while (selected && selected->id != id) selected = selected->next;
    return selected != NULL;
}

static int modifiers(unsigned state) {
    return (!!(state & ShiftMask)) | (!!(state & ControlMask) << 1) |
           (!!(state & Mod1Mask) << 2) | (!!(state & Mod4Mask) << 3);
}

static void post(int event, int x, int y, int flags) {
    if (!ui_post(shell.events, event, x, y, flags, "", 0)) shell.closed = true;
}

static void repaint(void) {
    if (!shell.image || !shell.output || !shell.window || !shell.mapped || shell.closed) return;
    cairo_t *ctx = cairo_create(shell.output);
    cairo_set_operator(ctx, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(ctx, shell.image, 0, 0);
    cairo_paint(ctx);
    cairo_destroy(ctx);
    cairo_surface_flush(shell.output);
    XFlush(shell.display);
}

static void resize(int w, int h) {
    if (w == shell.width && h == shell.height) return;
    // Match the drawable immediately, then let the actor produce a new frame.
    if (shell.output) cairo_xlib_surface_set_size(shell.output, w, h);
    shell.width = w;
    shell.height = h;
    post(UI_RESIZE, w, h, 0);
}

static void pointer_button(XButtonEvent *event, bool down) {
    unsigned button = event->button;
    if (button == Button4 || button == Button5) {
        if (down) {
            post(UI_MODIFIERS, 0, 0, modifiers(event->state));
            post(UI_WHEEL, event->x, event->y, button == Button4 ? -36 : 36);
        }
        return;
    }
    if (button == 6 || button == 7) {
        if (down) {
            post(UI_MODIFIERS, 0, 0, modifiers(event->state));
            post(UI_WHEEL_X, event->x, event->y, button == 6 ? -36 : 36);
        }
        return;
    }
    int id = button == Button1 ? 0 : button == Button3 ? 1 : button == Button2 ? 2 : (int)(button & 15);
    if (down) {
        long dx = event->x - shell.last_x, dy = event->y - shell.last_y;
        bool repeat = button == shell.last_button && event->time - shell.last_press < 400 &&
                      dx * dx + dy * dy < 36;
        shell.clicks = repeat && shell.clicks < 255 ? shell.clicks + 1 : 1;
        shell.last_button = button;
        shell.last_press = event->time;
        shell.last_x = event->x;
        shell.last_y = event->y;
    }
    int flags = id | (modifiers(event->state) << 4) | (shell.clicks << 12);
    post(down ? UI_PRESS : UI_RELEASE, event->x, event->y, flags);
}

static const char *named_key(KeySym key) {
    switch (key) {
    case XK_BackSpace: return "backspace";
    case XK_Return: case XK_KP_Enter: return "return";
    case XK_Escape: return "escape";
    case XK_Tab: case XK_ISO_Left_Tab: return "tab";
    case XK_Delete: return "delete";
    case XK_Left: return "left";
    case XK_Right: return "right";
    case XK_Up: return "up";
    case XK_Down: return "down";
    case XK_Home: return "home";
    case XK_End: return "end";
    case XK_Page_Up: return "pageup";
    case XK_Page_Down: return "pagedown";
    default: return NULL;
    }
}

static void paste(void) {
    if (XGetSelectionOwner(shell.display, shell.clipboard) == shell.window) {
        if (shell.text) ui_post(shell.events, UI_INSERT, 0, 0, 0, shell.text, shell.text_size);
    } else {
        XConvertSelection(shell.display, shell.clipboard, shell.utf8, shell.paste,
                          shell.window, CurrentTime);
        XFlush(shell.display);
    }
}

static void post_modifier_state(void) {
    XkbStateRec state;
    if (XkbGetState(shell.display, XkbUseCoreKbd, &state) == Success)
        post(UI_MODIFIERS, 0, 0, modifiers(state.mods));
}

static void key_down(XKeyEvent *event) {
    char text[64];
    KeySym symbol = NoSymbol;
    unsigned state = event->state;
    // Control/Alt/Super shortcuts carry the symbolic key instead of an ASCII control byte.
    if (state & (ControlMask | Mod1Mask | Mod4Mask)) event->state &= ~(ControlMask | Mod1Mask | Mod4Mask);
    int length;
    if (shell.input_context && !(state & (ControlMask | Mod1Mask | Mod4Mask))) {
        Status status;
        length = Xutf8LookupString(shell.input_context, event, text, sizeof(text), &symbol, &status);
        if (status == XBufferOverflow) return;
    } else {
        length = XLookupString(event, text, sizeof(text), &symbol, NULL);
        // XLookupString uses the X11 Latin-1 encoding.
        for (int i = 0; i < length; i++)
            if ((unsigned char)text[i] >= 128) { length = 0; break; }
    }
    unsigned code = event->keycode & 255;
    int flags = modifiers(state) | (shell.held_keys[code] ? 16 : 0);
    shell.held_keys[code] = true;
    if (IsModifierKey(symbol)) post_modifier_state();
    if ((state & ControlMask) && length == 1) {
        switch (text[0]) {
        case 'v': paste(); break;
        case 'c': ui_post(shell.events, UI_KEY, 0, 0, flags, "copy", 4); break;
        case 'x': ui_post(shell.events, UI_KEY, 0, 0, flags, "cut", 3); break;
        default: break;
        }
    }
    const char *key = named_key(symbol);
    if (key) {
        ui_post(shell.events, UI_KEY, 0, 0, flags, key, strlen(key));
    } else if (length > 0 && (unsigned char)text[0] >= 32) {
        ui_post(shell.events, state & (ControlMask | Mod1Mask | Mod4Mask) ? UI_KEY : UI_INSERT,
                0, 0, flags, text, (size_t)length);
    }
}

static void clipboard_clear(void) {
    free(shell.text);
    shell.text = NULL;
    shell.text_size = 0;
}

static void clipboard_save(const char *value, size_t length) {
    clipboard_clear();
    if (length > 4 * 1024 * 1024) return;
    shell.text = malloc(length ? length : 1);
    if (shell.text) {
        if (length) memcpy(shell.text, value, length);
        shell.text_size = length;
    }
}

static void selection_request(const XSelectionRequestEvent *request) {
    XSelectionEvent reply = {.type = SelectionNotify, .display = shell.display,
        .requestor = request->requestor, .selection = request->selection, .target = request->target,
        .time = request->time, .property = None};
    Atom property = request->property == None ? request->target : request->property;
    if (request->target == shell.targets) {
        const Atom supported[] = {shell.targets, shell.utf8};
        XChangeProperty(shell.display, request->requestor, property, XA_ATOM, 32,
                        PropModeReplace, (const unsigned char *)supported, 2);
        reply.property = property;
    } else if (request->target == shell.utf8 && shell.text) {
        XChangeProperty(shell.display, request->requestor, property, shell.utf8, 8,
                        PropModeReplace, (const unsigned char *)shell.text, (int)shell.text_size);
        reply.property = property;
    }
    XEvent event = {.xselection = reply};
    XSendEvent(shell.display, request->requestor, False, 0, &event);
    XFlush(shell.display);
}

static void selection_notify(const XSelectionEvent *event) {
    bool paste_requested = event->property == shell.paste;
    if (!paste_requested && (event->property != shell.property || shell.requested_owner != shell.owner)) return;
    Atom type;
    int format;
    unsigned long count, left;
    unsigned char *data = NULL;
    int result = XGetWindowProperty(shell.display, shell.window, event->property, 0, 1024 * 1024,
                                    True, shell.utf8, &type, &format, &count, &left, &data);
    if (result == Success && type == shell.utf8 && format == 8 && left == 0 && data) {
        if (paste_requested) ui_post(shell.events, UI_INSERT, 0, 0, 0, (const char *)data, count);
        else clipboard_save((const char *)data, count);
    }
    if (data) XFree(data);
}

static pthread_once_t init_xlib = PTHREAD_ONCE_INIT;
static pthread_once_t init_wake = PTHREAD_ONCE_INIT;
static int wake_fd = -1;

static XErrorHandler previous_x_error;

static void mark_closed(UiX11Window *window) {
    if (window->closed) return;
    window->closed = true;
    window->mapped = false;
    ui_wake_frame();
}

static int window_x_error(Display *display, XErrorEvent *event) {
    if (event->resourceid != None &&
        (event->error_code == BadDrawable || event->error_code == BadWindow)) {
        for (UiX11Window *window = windows; window; window = window->next) {
            if (window->display == display &&
                (window->window == event->resourceid || window->retired_window == event->resourceid)) {
                // The server may destroy the drawable between pumping and painting.
                mark_closed(window);
                window->retired_window = event->resourceid;
                window->window = None;
                return 0;
            }
        }
    }
    return previous_x_error ? previous_x_error(display, event) : 0;
}

static void initialize_xlib(void) {
    XInitThreads();
    previous_x_error = XSetErrorHandler(window_x_error);
}
static void initialize_wake(void) { wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC); }

void ui_wake_frame(void) {
    pthread_once(&init_wake, initialize_wake);
    if (wake_fd >= 0) (void)eventfd_write(wake_fd, 1);
}

void ui_wait_frame(bool active, void (*yield_runtime)(void)) {
    yield_runtime();
    pthread_once(&init_wake, initialize_wake);
    struct pollfd input[65] = {{.fd = wake_fd, .events = POLLIN}};
    nfds_t count = 1;
    for (UiX11Window *w = windows; w && count < sizeof(input) / sizeof(input[0]); w = w->next) {
        if (w->closed) return;
        if (XEventsQueued(w->display, QueuedAlready)) return;
        input[count++] = (struct pollfd){.fd = ConnectionNumber(w->display), .events = POLLIN};
    }
    if (poll(input, count, active ? 8 : 12) > 0 && (input[0].revents & POLLIN)) {
        eventfd_t wake;
        (void)eventfd_read(wake_fd, &wake);
    }
}

static bool open_software(void) {
    int screen = DefaultScreen(shell.display);
    shell.output = cairo_xlib_surface_create(shell.display, shell.window, DefaultVisual(shell.display, screen),
                                            shell.width, shell.height);
    if (cairo_surface_status(shell.output) == CAIRO_STATUS_SUCCESS) return true;
    cairo_surface_destroy(shell.output);
    shell.output = NULL;
    return false;
}

bool ui_open(const char *title, int width, int height, UiEventTarget target, int64_t id, bool unified_titlebar) {
    (void)unified_titlebar;
    if (ui_select_window(id)) return false;
    selected = calloc(1, sizeof(*selected));
    if (!selected) return false;
    shell.id = id;
    shell.next = windows;
    windows = selected;
    pthread_once(&init_xlib, initialize_xlib);
    shell.display = XOpenDisplay(NULL);
    if (!shell.display) {
        ui_close();
        return false;
    }
    int screen = DefaultScreen(shell.display);
    shell.window = XCreateSimpleWindow(shell.display, RootWindow(shell.display, screen),
                                       0, 0, (unsigned)width, (unsigned)height, 0, 0, WhitePixel(shell.display, screen));
    shell.events = target;
    shell.width = width;
    shell.height = height;
    shell.wm_protocols = XInternAtom(shell.display, "WM_PROTOCOLS", False);
    shell.wm_delete = XInternAtom(shell.display, "WM_DELETE_WINDOW", False);
    shell.clipboard = XInternAtom(shell.display, "CLIPBOARD", False);
    shell.targets = XInternAtom(shell.display, "TARGETS", False);
    shell.utf8 = XInternAtom(shell.display, "UTF8_STRING", False);
    shell.property = XInternAtom(shell.display, "INSTAR_CLIPBOARD", False);
    shell.paste = XInternAtom(shell.display, "INSTAR_PASTE", False);
    setlocale(LC_CTYPE, "");
    XSetLocaleModifiers("");
    shell.input_method = XOpenIM(shell.display, NULL, NULL, NULL);
    if (shell.input_method) {
        shell.input_context = XCreateIC(shell.input_method, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                                       XNClientWindow, shell.window, XNFocusWindow, shell.window, NULL);
    }
    XkbSetDetectableAutoRepeat(shell.display, True, NULL);
    XSetWMProtocols(shell.display, shell.window, &shell.wm_delete, 1);
    XStoreName(shell.display, shell.window, title);
    XSelectInput(shell.display, shell.window, ExposureMask | StructureNotifyMask | KeyPressMask | KeyReleaseMask | FocusChangeMask |
                 ButtonPressMask | ButtonReleaseMask | PointerMotionMask | LeaveWindowMask);
    XMapWindow(shell.display, shell.window);
    shell.backend = ui_linux_backend();
    if (shell.backend != UI_BACKEND_SOFTWARE) {
        XSync(shell.display, False);
        shell.vulkan = ui_vulkan_open(shell.display, shell.window);
        if (shell.vulkan) return true;
        if (shell.backend == UI_BACKEND_VULKAN) {
            ui_linux_profile("Vulkan X11 initialization failed");
            ui_close();
            return false;
        }
        ui_linux_profile("Vulkan X11 unavailable, using Cairo");
    } else {
        ui_linux_profile("Cairo X11");
    }
    if (open_software()) {
        XFlush(shell.display);
        return true;
    }
    ui_close();
    return false;
}

void ui_activate(bool force) {
    if (!selected || !shell.display || shell.closed) return;
    if (force) XRaiseWindow(shell.display, shell.window);
    XEvent request = {0};
    request.xclient.type = ClientMessage;
    request.xclient.window = shell.window;
    request.xclient.message_type = XInternAtom(shell.display, "_NET_ACTIVE_WINDOW", False);
    request.xclient.format = 32;
    request.xclient.data.l[0] = 1;
    XSendEvent(shell.display, DefaultRootWindow(shell.display), False,
               SubstructureRedirectMask | SubstructureNotifyMask, &request);
    XFlush(shell.display);
}

void ui_configure(bool resizable, int min_width, int min_height) {
    if (!selected || !shell.display || shell.closed) return;
    XSizeHints hints = {.flags = PMinSize, .min_width = min_width, .min_height = min_height};
    if (!resizable) {
        hints.flags |= PMaxSize;
        hints.min_width = hints.max_width = shell.width;
        hints.min_height = hints.max_height = shell.height;
    }
    XSetWMNormalHints(shell.display, shell.window, &hints);
}

bool ui_pump(void) {
    if (!selected || !shell.display) return false;
    for (int count = 0; count < 128 && !shell.closed && XPending(shell.display); count++) {
        XEvent event;
        XNextEvent(shell.display, &event);
        if (XFilterEvent(&event, shell.window)) continue;
        switch (event.type) {
        case ClientMessage:
            if (event.xclient.window == shell.window && event.xclient.message_type == shell.wm_protocols &&
                event.xclient.format == 32 && (Atom)event.xclient.data.l[0] == shell.wm_delete) {
                mark_closed(selected);
            }
            break;
        case DestroyNotify:
            if (event.xdestroywindow.window == shell.window) {
                shell.retired_window = shell.window;
                shell.window = None;
                mark_closed(selected);
            }
            break;
        case MapNotify:
            shell.mapped = true;
            if (shell.vulkan) post(UI_RESIZE, shell.width, shell.height, 0);
            else repaint();
            break;
        case UnmapNotify: shell.mapped = false; break;
        case Expose:
            if (!event.xexpose.count) {
                if (shell.vulkan) post(UI_RESIZE, shell.width, shell.height, 0);
                else repaint();
            }
            break;
        case ConfigureNotify: resize(event.xconfigure.width, event.xconfigure.height); break;
        case MotionNotify: post(UI_POINTER, event.xmotion.x, event.xmotion.y, modifiers(event.xmotion.state)); break;
        case LeaveNotify: post(UI_LEAVE, 0, 0, modifiers(event.xcrossing.state)); break;
        case ButtonPress: pointer_button(&event.xbutton, true); break;
        case ButtonRelease: pointer_button(&event.xbutton, false); break;
        case FocusIn:
            if (shell.input_context) XSetICFocus(shell.input_context);
            post_modifier_state();
            break;
        case FocusOut:
            post(UI_MODIFIERS, 0, 0, 0);
            if (shell.input_context) XUnsetICFocus(shell.input_context);
            memset(shell.held_keys, 0, sizeof(shell.held_keys));
            break;
        case KeyPress: key_down(&event.xkey); break;
        case KeyRelease:
            shell.held_keys[event.xkey.keycode & 255] = false;
            if (IsModifierKey(XLookupKeysym(&event.xkey, 0))) post_modifier_state();
            break;
        case SelectionRequest: selection_request(&event.xselectionrequest); break;
        case SelectionNotify: selection_notify(&event.xselection); break;
        case SelectionClear: clipboard_clear(); break;
        default: break;
        }
    }
    return !shell.closed;
}

void ui_close(void) {
    if (!selected) return;
    ui_vulkan_close(shell.vulkan);
    if (shell.output) cairo_surface_destroy(shell.output);
    if (shell.image) cairo_surface_destroy(shell.image);
    if (shell.display) {
        if (shell.input_context) XDestroyIC(shell.input_context);
        if (shell.input_method) XCloseIM(shell.input_method);
        if (shell.cursor) XFreeCursor(shell.display, shell.cursor);
        if (shell.window) XDestroyWindow(shell.display, shell.window);
        XCloseDisplay(shell.display);
    }
    clipboard_clear();
    UiX11Window **link = &windows;
    while (*link != selected) link = &(*link)->next;
    *link = selected->next;
    free(selected);
    selected = NULL;
}

bool ui_present(const UiDraw *draws, size_t count) {
    if (!selected || !shell.display || shell.width < 1 || shell.height < 1 ||
        shell.width > 8192 || shell.height > 8192) return false;
    if (!shell.window || shell.closed) return true;
    if (shell.vulkan) {
        if (!shell.mapped) return true;
        UiVulkanPresent status = ui_vulkan_present(shell.vulkan, shell.width, shell.height, draws, count);
        if (status == UI_VULKAN_PRESENTED) return true;
        if (status == UI_VULKAN_RETRY) {
            post(UI_RESIZE, shell.width, shell.height, 0);
            return true;
        }
        ui_vulkan_close(shell.vulkan);
        shell.vulkan = NULL;
        if (shell.backend == UI_BACKEND_VULKAN) {
            ui_linux_profile("Vulkan presentation failed");
            return false;
        }
        ui_linux_profile("Vulkan presentation failed, using Cairo");
    }
    if (!shell.output && (shell.backend == UI_BACKEND_VULKAN || !open_software())) return false;
    cairo_surface_t *img = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, shell.width, shell.height);
    if (cairo_surface_status(img) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(img);
        return false;
    }
    unsigned char *pixels = cairo_image_surface_get_data(img);
    bool ok = ui_rasterize(pixels, shell.width, shell.height, 1, draws, count);
    if (!ok) {
        cairo_surface_destroy(img);
        return false;
    }
    size_t length = (size_t)shell.width * shell.height;
    for (size_t i = 0; i < length; i++) {
        unsigned char *p = pixels + i * 4;
        ui_straight_pixel(p);
        unsigned alpha = p[3];
        ((uint32_t *)pixels)[i] = alpha << 24 | ((p[0] * alpha + 127) / 255) << 16 |
                                 ((p[1] * alpha + 127) / 255) << 8 | (p[2] * alpha + 127) / 255;
    }
    cairo_surface_mark_dirty(img);
    if (shell.image) cairo_surface_destroy(shell.image);
    shell.image = img;
    repaint();
    return true;
}

void ui_cursor(int cursor) {
    if (!selected || !shell.display || shell.closed) return;
    if (shell.cursor && shell.cursor_style == cursor) return;
    if (shell.cursor) XFreeCursor(shell.display, shell.cursor);
    static const unsigned shapes[] = {XC_left_ptr, XC_left_ptr, XC_hand2, XC_xterm, XC_crosshair,
                                     XC_sb_h_double_arrow, XC_sb_v_double_arrow, XC_top_left_corner, XC_top_right_corner};
    unsigned index = (unsigned)cursor;
    unsigned shape = index < sizeof(shapes) / sizeof(shapes[0]) ? shapes[index] : XC_left_ptr;
    shell.cursor = XCreateFontCursor(shell.display, shape);
    shell.cursor_style = cursor;
    XDefineCursor(shell.display, shell.window, shell.cursor);
    XFlush(shell.display);
}

void ui_clipboard(const char *value, size_t length) {
    if (!selected || !shell.display || shell.closed) return;
    clipboard_save(value, length);
    if (!shell.text) return;
    XSetSelectionOwner(shell.display, shell.clipboard, shell.window, CurrentTime);
    shell.owner = shell.window;
    XFlush(shell.display);
}

char *ui_pasteboard(size_t *length) {
    if (!selected || !shell.display || shell.closed) return NULL;
    Window owner = XGetSelectionOwner(shell.display, shell.clipboard);
    if (owner != shell.owner) {
        clipboard_clear();
        shell.owner = owner;
        shell.requested_owner = owner;
        if (owner != None && owner != shell.window) {
            XConvertSelection(shell.display, shell.clipboard, shell.utf8, shell.property,
                              shell.window, CurrentTime);
            XFlush(shell.display);
        }
    }
    if (!shell.text) return NULL;
    char *copy = malloc(shell.text_size ? shell.text_size : 1);
    if (copy && shell.text_size) memcpy(copy, shell.text, shell.text_size);
    *length = shell.text_size;
    return copy;
}
