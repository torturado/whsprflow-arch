#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/extensions/record.h>
#include <X11/extensions/XTest.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/select.h>
#include <time.h>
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

typedef struct {
    char id[64];
    KeyCode keys[8];
    int key_count;
    int active;
    int ignored;
    long long ignore_until;
} WatchedShortcut;

static WatchedShortcut watched[16];
static size_t watched_count;
static unsigned char down_keys[256];
static volatile sig_atomic_t running = 1;
static int control_open = 1;
static char control_buffer[128];
static size_t control_length;

static long long monotonic_millis(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void arm_synthetic_suppression(const char *id) {
    for (size_t index = 0; index < watched_count; index++) {
        WatchedShortcut *shortcut = &watched[index];
        if (strcmp(shortcut->id, id) == 0) {
            shortcut->ignore_until = monotonic_millis() + 3500;
            printf("armed\t%s\n", id);
            fflush(stdout);
            return;
        }
    }
}

static void clear_synthetic_suppression(Display *display, const char *id) {
    /* Drain XTest events before disarming, so their press and release cannot
       be mistaken for a later physical chord. */
    int descriptor = ConnectionNumber(display);
    for (int attempt = 0; attempt < 3; attempt++) {
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(descriptor, &read_set);
        struct timeval timeout = {.tv_sec = 0, .tv_usec = 50000};
        int result = select(descriptor + 1, &read_set, NULL, NULL, &timeout);
        if (result <= 0) {
            if (result == 0 && attempt == 0) continue;
            break;
        }
        XRecordProcessReplies(display);
    }
    for (size_t index = 0; index < watched_count; index++) {
        WatchedShortcut *shortcut = &watched[index];
        if (strcmp(shortcut->id, id) == 0) {
            shortcut->ignore_until = 0;
            printf("cleared\t%s\n", id);
            fflush(stdout);
            return;
        }
    }
}

static void read_control_commands(Display *display) {
    char input[128];
    ssize_t count = read(STDIN_FILENO, input, sizeof(input));
    if (count <= 0) {
        control_open = 0;
        return;
    }
    for (ssize_t index = 0; index < count; index++) {
        char value = input[index];
        if (value == '\n') {
            control_buffer[control_length] = '\0';
            if (strncmp(control_buffer, "ignore\t", 7) == 0)
                arm_synthetic_suppression(control_buffer + 7);
            else if (strncmp(control_buffer, "clear\t", 6) == 0)
                clear_synthetic_suppression(display, control_buffer + 6);
            else if (strcmp(control_buffer, "stop") == 0)
                running = 0;
            control_length = 0;
        } else if (control_length + 1 < sizeof(control_buffer)) {
            control_buffer[control_length++] = value;
        } else {
            control_length = 0;
        }
    }
}

static void stop_watching(int signal_number) {
    (void)signal_number;
    running = 0;
}

static KeySym virtual_keysym(int code) {
    if (code >= 48 && code <= 57) return XK_0 + (code - 48);
    if (code >= 65 && code <= 90) return XK_A + (code - 65);
    if (code >= 112 && code <= 135) return XK_F1 + (code - 112);
    switch (code) {
        case 8: return XK_BackSpace;
        case 9: return XK_Tab;
        case 13: return XK_Return;
        case 27: return XK_Escape;
        case 32: return XK_space;
        case 33: return XK_Page_Up;
        case 34: return XK_Page_Down;
        case 35: return XK_End;
        case 36: return XK_Home;
        case 37: return XK_Left;
        case 38: return XK_Up;
        case 39: return XK_Right;
        case 40: return XK_Down;
        case 46: return XK_Delete;
        case 91: return XK_Super_L;
        case 92: return XK_Super_R;
        case 160: return XK_Shift_L;
        case 161: return XK_Shift_R;
        case 162: return XK_Control_L;
        case 163: return XK_Control_R;
        case 164: return XK_Alt_L;
        case 165: return XK_Alt_R;
        default: return NoSymbol;
    }
}

static int parse_watch(Display *display, int argc, char **argv) {
    if (argc < 4 || (argc - 2) % 2 != 0) return 2;
    for (int index = 2; index < argc; index += 2) {
        if (watched_count >= sizeof(watched) / sizeof(watched[0])) return 2;
        WatchedShortcut *shortcut = &watched[watched_count];
        if (strlen(argv[index]) >= sizeof(shortcut->id)) return 2;
        strcpy(shortcut->id, argv[index]);

        char *codes = strdup(argv[index + 1]);
        if (codes == NULL) return 1;
        char *save = NULL;
        for (char *part = strtok_r(codes, ",", &save); part != NULL;
             part = strtok_r(NULL, ",", &save)) {
            char *end = NULL;
            long code = strtol(part, &end, 10);
            if (*part == '\0' || end == part || *end != '\0' || code < 0 || code > 255 ||
                shortcut->key_count >= (int)(sizeof(shortcut->keys) / sizeof(shortcut->keys[0]))) {
                free(codes);
                return 2;
            }
            KeySym symbol = virtual_keysym((int)code);
            KeyCode key = symbol == NoSymbol ? 0 : XKeysymToKeycode(display, symbol);
            if (key == 0) {
                free(codes);
                return 2;
            }
            for (int existing = 0; existing < shortcut->key_count; existing++) {
                if (shortcut->keys[existing] == key) {
                    free(codes);
                    return 2;
                }
            }
            shortcut->keys[shortcut->key_count++] = key;
        }
        free(codes);
        if (shortcut->key_count == 0) return 2;
        watched_count++;
    }
    return 0;
}

static int chord_is_down(const WatchedShortcut *shortcut) {
    for (int index = 0; index < shortcut->key_count; index++)
        if (!down_keys[shortcut->keys[index]]) return 0;
    return 1;
}

static int chord_is_exact(const WatchedShortcut *shortcut) {
    if (!chord_is_down(shortcut)) return 0;
    for (int code = 0; code < 256; code++) {
        if (!down_keys[code]) continue;
        int part_of_chord = 0;
        for (int index = 0; index < shortcut->key_count; index++)
            part_of_chord |= shortcut->keys[index] == code;
        if (!part_of_chord) return 0;
    }
    return 1;
}

static void record_event(XPointer closure, XRecordInterceptData *data) {
    (void)closure;
    if (data->category == XRecordFromServer && data->data != NULL) {
        size_t bytes = data->data_len * 4;
        for (size_t offset = 0; offset + 32 <= bytes; offset += 32) {
            const unsigned char *event = data->data + offset;
            unsigned char type = event[0] & 0x7f;
            KeyCode key = event[1];
            if ((type != KeyPress && type != KeyRelease) || key == 0) continue;
            down_keys[key] = type == KeyPress;
            for (size_t index = 0; index < watched_count; index++) {
                WatchedShortcut *shortcut = &watched[index];
                if (!shortcut->active && type == KeyPress && chord_is_exact(shortcut)) {
                    shortcut->active = 1;
                    shortcut->ignored = shortcut->ignore_until >= monotonic_millis();
                    shortcut->ignore_until = 0;
                    if (!shortcut->ignored) {
                        printf("press\t%s\n", shortcut->id);
                        fflush(stdout);
                    }
                } else if (shortcut->active && type == KeyRelease && !chord_is_down(shortcut)) {
                    shortcut->active = 0;
                    if (!shortcut->ignored) {
                        printf("release\t%s\n", shortcut->id);
                        fflush(stdout);
                    }
                    shortcut->ignored = 0;
                }
            }
        }
    }
    XRecordFreeData(data);
}

static int watch_shortcuts(Display *display, int argc, char **argv) {
    int parsed = parse_watch(display, argc, argv);
    if (parsed != 0) return parsed;
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() == 1) return 1;
    struct sigaction action = {0};
    action.sa_handler = stop_watching;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);

    int major, minor;
    if (!XRecordQueryVersion(display, &major, &minor)) {
        fprintf(stderr, "X11 RECORD extension is unavailable\n");
        return 1;
    }
    XRecordRange *range = XRecordAllocRange();
    if (range == NULL) return 1;
    range->device_events.first = KeyPress;
    range->device_events.last = KeyRelease;
    XRecordClientSpec clients = XRecordAllClients;
    XRecordRange *ranges[] = {range};
    XRecordContext context = XRecordCreateContext(display, 0, &clients, 1, ranges, 1);
    XFree(range);
    if (context == 0 || !XRecordEnableContextAsync(display, context, record_event, NULL)) {
        fprintf(stderr, "Could not enable X11 keyboard observation\n");
        if (context != 0) XRecordFreeContext(display, context);
        return 1;
    }
    puts("ready");
    fflush(stdout);
    int descriptor = ConnectionNumber(display);
    while (running) {
        fd_set read_set;
        FD_ZERO(&read_set);
        FD_SET(descriptor, &read_set);
        int maximum_descriptor = descriptor;
        if (control_open) {
            FD_SET(STDIN_FILENO, &read_set);
            if (STDIN_FILENO > maximum_descriptor) maximum_descriptor = STDIN_FILENO;
        }
        struct timeval timeout = {.tv_sec = 0, .tv_usec = 100000};
        int result = select(maximum_descriptor + 1, &read_set, NULL, NULL, &timeout);
        if (result > 0) {
            if (FD_ISSET(descriptor, &read_set)) XRecordProcessReplies(display);
            if (control_open && FD_ISSET(STDIN_FILENO, &read_set))
                read_control_commands(display);
        }
    }
    /* Closing the recording client releases its server context without a
       synchronous round trip that could wait for the context to drain. */
    return 0;
}

int main(int argc, char **argv) {
    Display *display = XOpenDisplay(NULL);
    if (!display) { fprintf(stderr, "Cannot open X11 display\n"); return 1; }
    int result = 0;
    if (argc >= 2 && strcmp(argv[1], "watch") == 0) {
        result = watch_shortcuts(display, argc, argv);
        /* XCloseDisplay can wait for an XRecord context to drain. Closing the
           process releases that context without a synchronous round trip. */
        _exit(result);
    } else if (argc == 2 && strcmp(argv[1], "wait") == 0) {
        result = wait_for_modifiers(display);
    } else if (argc == 2 && strcmp(argv[1], "active") == 0) {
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
        fprintf(stderr, "Usage: linux-x11-input active|watch ID CODES...|wait|paste|key KEY...|release KEY...\n"); result = 2;
    }
    XCloseDisplay(display);
    return result;
}
