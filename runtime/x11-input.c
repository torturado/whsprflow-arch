#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/extensions/XTest.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int wait_for_modifiers(Display *display) {
    Window root, child;
    int root_x, root_y, window_x, window_y;
    unsigned int mask;
    for (int i = 0; i < 100; i++) {
        XQueryPointer(display, DefaultRootWindow(display), &root, &child,
                      &root_x, &root_y, &window_x, &window_y, &mask);
        if (!(mask & (ShiftMask | ControlMask | Mod1Mask | Mod4Mask))) return 0;
        usleep(20000);
    }
    fprintf(stderr, "Release modifier keys before pasting\n");
    return 1;
}

/* Focus usually sits on a child of the managed window, which carries
   WM_CLASS; walk up to it. */
static Window focused_window(Display *display) {
    Window window, root = DefaultRootWindow(display);
    int revert;
    XGetInputFocus(display, &window, &revert);
    while (window != None && window != PointerRoot && window != root) {
        XClassHint hint = {0};
        if (XGetClassHint(display, window, &hint)) {
            if (hint.res_name) XFree(hint.res_name);
            if (hint.res_class) XFree(hint.res_class);
            return window;
        }
        Window parent, *children = NULL;
        unsigned int count;
        if (!XQueryTree(display, window, &root, &parent, &children, &count)) break;
        if (children) XFree(children);
        window = parent;
    }
    return root;
}

int main(int argc, char **argv) {
    Display *display = XOpenDisplay(NULL);
    if (!display) { fprintf(stderr, "Cannot open X11 display\n"); return 1; }
    int result = 0;
    if (argc == 2 && strcmp(argv[1], "active") == 0) {
        Window window = focused_window(display);
        XClassHint hint = {0};
        char *name = NULL;
        XGetClassHint(display, window, &hint);
        XFetchName(display, window, &name);
        printf("%s%c%s%c%lu", hint.res_class ? hint.res_class : "", 0, name ? name : "", 0, window);
        if (hint.res_name) XFree(hint.res_name);
        if (hint.res_class) XFree(hint.res_class);
        if (name) XFree(name);
    } else if (argc >= 3 && strcmp(argv[1], "release") == 0) {
        /* The shortcut ends as soon as its chord stops being held, as with the
           release binds on Wayland. */
        for (int attempt = 0; attempt < 12000; attempt++) {
            char keys[32];
            int held = 1;
            XQueryKeymap(display, keys);
            for (int i = 2; i < argc; i++) {
                KeyCode code = XKeysymToKeycode(display, XStringToKeysym(argv[i]));
                if (!code || !(keys[code / 8] & (1 << (code % 8)))) held = 0;
            }
            if (!held) break;
            if (attempt == 11999) result = 1;
            usleep(20000);
        }
    } else if (argc >= 2 && (strcmp(argv[1], "paste") == 0 || strcmp(argv[1], "key") == 0)) {
        int event, error, major, minor;
        if (!XTestQueryExtension(display, &event, &error, &major, &minor)) {
            fprintf(stderr, "XTEST extension is unavailable\n"); result = 1;
        } else {
            /* Waiting for the user to release modifiers must not redirect the
               keystrokes to a window focused in the meantime. */
            Window target = focused_window(display);
            if (!(result = wait_for_modifiers(display)) && focused_window(display) != target) {
                fprintf(stderr, "Focus changed before typing\n");
                result = 1;
            }
        }
        if (!result) {
            int paste = strcmp(argv[1], "paste") == 0;
            KeyCode codes[16];
            int count = paste ? 2 : argc - 2;
            if (count < 1 || count > 16) result = 1;
            for (int i = 0; !result && i < count; i++) {
                KeySym symbol = paste ? (i == 0 ? XK_Control_L : XK_v) : XStringToKeysym(argv[i + 2]);
                codes[i] = symbol == NoSymbol ? 0 : XKeysymToKeycode(display, symbol);
                if (!codes[i]) result = 1;
            }
            if (!result) {
                for (int i = 0; i < count; i++) XTestFakeKeyEvent(display, codes[i], True, CurrentTime);
                XFlush(display);
                usleep(100000);
                for (int i = count - 1; i >= 0; i--) XTestFakeKeyEvent(display, codes[i], False, CurrentTime);
                XSync(display, False);
            }
        }
    } else {
        fprintf(stderr, "Usage: linux-x11-input active|paste|key KEY...|release KEY...\n"); result = 2;
    }
    XCloseDisplay(display);
    return result;
}
