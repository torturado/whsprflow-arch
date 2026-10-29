#include <gio/gio.h>
#include <glib-unix.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

#define SERVICE "org.freedesktop.portal.Desktop"
#define PORTAL "/org/freedesktop/portal/desktop"
#define SHORTCUTS "org.freedesktop.portal.GlobalShortcuts"

static GDBusConnection *connection;
static GMainLoop *loop;
static char *request_path;
static char *session_path;
static int argument_count;
static char **arguments;
static int result = 1;
static guint deadline;
static char *hyprland_owner;
static GHashTable *active_shortcuts;

static gboolean hyprland_eval(const char *code) {
    char *output = NULL;
    char *errors = NULL;
    int status;
    GError *error = NULL;
    char *command[] = {"hyprctl", "eval", (char *)code, NULL};
    gboolean ok = g_spawn_sync(NULL, command, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL,
                               &output, &errors, &status, &error);
    ok = ok && status == 0 && output && g_str_has_prefix(output, "ok");
    if (!ok) fprintf(stderr, "Hyprland shortcuts: %s%s%s\n", error ? error->message : "",
                      output ? output : "", errors ? errors : "");
    g_clear_error(&error);
    g_free(output);
    g_free(errors);
    return ok;
}

static void clear_hyprland_bindings(void) {
    if (!hyprland_owner) return;
    /* Hyprland 0.56's Keybind:remove() crashes for Lua-created bindings. The
       top-level unbind API removes by the chord without touching that object. */
    char *code = g_strdup_printf("if _G.%s then for _,chord in ipairs(_G.%s) do hl.unbind(chord) end _G.%s=nil end",
                                  hyprland_owner, hyprland_owner, hyprland_owner);
    hyprland_eval(code);
    g_free(code);
}

static gboolean bind_hyprland(void) {
    if (!g_getenv("WISPR_FLOW_HYPRLAND_BINDINGS")) return TRUE;
    hyprland_owner = g_strdup_printf("wispr_flow_shortcuts_%ld", (long)getpid());
    GString *code = g_string_new(NULL);
    g_string_append_printf(code, "_G.%s={};", hyprland_owner);
    for (int i = 2; i < argument_count; i += 4) {
        char **parts = g_strsplit(arguments[i + 1], "+", -1);
        for (int j = 0; parts[j]; j++) {
            if (!strcmp(parts[j], "LOGO")) { g_free(parts[j]); parts[j] = g_strdup("SUPER"); }
            if (!strcmp(parts[j], "Space")) { g_free(parts[j]); parts[j] = g_strdup("space"); }
        }
        char *chord = g_strjoinv(" + ", parts);
        char *safe_chord = g_strescape(chord, NULL);
        char *id = g_strdup_printf("%s:%s", arguments[1], arguments[i]);
        char *safe_id = g_strescape(id, NULL);
        gboolean passthrough = strcmp(arguments[i + 3], "passthrough") == 0;
        /* Pair press/release explicitly, as Omarchy's bind_hold does. A plain
           Lua release bind misses key-up after a modifier is released first. */
        g_string_append_printf(code,
            "do local held=false;local action=hl.dsp.global(\"%s\");"
            "hl.bind(\"%s\",function() held=true;hl.dispatch(action) end,{description=\"Wispr Flow\"%s});"
            "hl.bind(\"%s\",function() if held then held=false;hl.dispatch(action) end end,"
            "{release=true,transparent=true,ignore_mods=true,non_consuming=true,description=\"Wispr Flow\"});end;",
            safe_id, safe_chord, passthrough ? ",non_consuming=true" : "", safe_chord);
        g_string_append_printf(code, "table.insert(_G.%s,\"%s\");", hyprland_owner, safe_chord);
        g_free(safe_id); g_free(id); g_free(safe_chord); g_free(chord); g_strfreev(parts);
    }
    gboolean ok = hyprland_eval(code->str);
    g_string_free(code, TRUE);
    return ok;
}

static void fail(const char *message) {
    fprintf(stderr, "Wayland shortcuts: %s\n", message);
    g_main_loop_quit(loop);
}

static gboolean stop(gpointer data) {
    (void)data;
    g_main_loop_quit(loop);
    return G_SOURCE_REMOVE;
}

static gboolean timeout(gpointer data) {
    (void)data;
    deadline = 0;
    fail("shortcut permission request timed out");
    return G_SOURCE_REMOVE;
}

static void bind_shortcuts(void) {
    GVariantBuilder shortcuts;
    GVariantBuilder options;
    g_variant_builder_init(&shortcuts, G_VARIANT_TYPE("a(sa{sv})"));
    for (int i = 2; i < argument_count; i += 4) {
        GVariantBuilder properties;
        g_variant_builder_init(&properties, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&properties, "{sv}", "description", g_variant_new_string(arguments[i + 2]));
        g_variant_builder_add(&properties, "{sv}", "preferred_trigger", g_variant_new_string(arguments[i + 1]));
        g_variant_builder_add(&shortcuts, "(sa{sv})", arguments[i], &properties);
    }
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string("wispr_bind"));
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(connection, SERVICE, PORTAL, SHORTCUTS,
        "BindShortcuts", g_variant_new("(oa(sa{sv})sa{sv})", session_path, &shortcuts, "", &options),
        G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 10000, NULL, &error);
    if (!reply) {
        fail(error->message);
        g_error_free(error);
        return;
    }
    g_free(request_path);
    g_variant_get(reply, "(o)", &request_path);
    g_variant_unref(reply);
}

static void response(GDBusConnection *bus, const char *sender, const char *path,
                     const char *interface, const char *signal, GVariant *parameters, gpointer data) {
    (void)bus; (void)sender; (void)interface; (void)signal; (void)data;
    if (!request_path || strcmp(path, request_path)) return;
    guint status;
    GVariant *values;
    g_variant_get(parameters, "(u@a{sv})", &status, &values);
    if (status) {
        fail(status == 1 ? "shortcut permission was cancelled" : "shortcut request was denied");
    } else if (!session_path) {
        const char *session;
        if (g_variant_lookup(values, "session_handle", "&s", &session)) {
            session_path = g_strdup(session);
            bind_shortcuts();
        } else fail("portal returned no session handle");
    } else {
        GVariantIter *items = NULL;
        if (g_variant_lookup(values, "shortcuts", "a(sa{sv})", &items)) {
            char *id;
            GVariant *properties;
            while (g_variant_iter_next(items, "(s@a{sv})", &id, &properties)) {
                printf("bound\t%s\n", id);
                g_free(id);
                g_variant_unref(properties);
            }
            g_variant_iter_free(items);
        }
        if (deadline) { g_source_remove(deadline); deadline = 0; }
        if (bind_hyprland()) {
            result = 0;
            puts("ready");
            fflush(stdout);
        } else fail("could not install Hyprland shortcut bindings");
    }
    g_variant_unref(values);
}

static void shortcut(GDBusConnection *bus, const char *sender, const char *path,
                     const char *interface, const char *signal, GVariant *parameters, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)interface; (void)data;
    const char *session, *id;
    guint64 timestamp;
    GVariant *options;
    g_variant_get(parameters, "(&o&st@a{sv})", &session, &id, &timestamp, &options);
    if (session_path && strcmp(session, session_path) == 0) {
        gboolean pressed = strcmp(signal, "Activated") == 0;
        gboolean was_pressed = g_hash_table_contains(active_shortcuts, id);
        if (pressed != was_pressed) {
            if (pressed) g_hash_table_add(active_shortcuts, g_strdup(id));
            else g_hash_table_remove(active_shortcuts, id);
            printf("%s\t%s\n", pressed ? "press" : "release", id);
            fflush(stdout);
        }
    }
    g_variant_unref(options);
}

int main(int argc, char **argv) {
    if (argc < 6 || (argc - 2) % 4) {
        fprintf(stderr, "Usage: linux-wayland-shortcuts APP_ID ID TRIGGER DESCRIPTION PASSTHROUGH...\n");
        return 2;
    }
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() == 1) return 1;
    argument_count = argc;
    arguments = argv;
    loop = g_main_loop_new(NULL, FALSE);
    active_shortcuts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GError *error = NULL;
    connection = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (!connection) { fprintf(stderr, "%s\n", error->message); g_error_free(error); return 1; }

    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    GVariant *registered = g_dbus_connection_call_sync(connection, SERVICE, PORTAL,
        "org.freedesktop.host.portal.Registry", "Register", g_variant_new("(sa{sv})", argv[1], &options),
        NULL, G_DBUS_CALL_FLAGS_NONE, 10000, NULL, &error);
    if (!registered) {
        /* The portal specification permits implementations without Registry. */
        if (!g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD) &&
            !g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_INTERFACE)) {
            fprintf(stderr, "Wayland shortcut registration: %s\n", error->message);
            g_error_free(error);
            return 1;
        }
        g_clear_error(&error);
    } else g_variant_unref(registered);

    g_dbus_connection_signal_subscribe(connection, SERVICE, "org.freedesktop.portal.Request",
        "Response", NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE, response, NULL, NULL);
    for (int i = 0; i < 2; i++)
        g_dbus_connection_signal_subscribe(connection, SERVICE, SHORTCUTS,
            i == 0 ? "Activated" : "Deactivated", PORTAL, NULL, G_DBUS_SIGNAL_FLAGS_NONE, shortcut, NULL, NULL);

    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string("wispr_create"));
    g_variant_builder_add(&options, "{sv}", "session_handle_token", g_variant_new_string("wispr_shortcuts"));
    GVariant *reply = g_dbus_connection_call_sync(connection, SERVICE, PORTAL, SHORTCUTS, "CreateSession",
        g_variant_new("(a{sv})", &options), G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 10000, NULL, &error);
    if (!reply) { fprintf(stderr, "Wayland shortcuts: %s\n", error->message); g_error_free(error); return 1; }
    g_variant_get(reply, "(o)", &request_path);
    g_variant_unref(reply);
    deadline = g_timeout_add_seconds(120, timeout, NULL);
    g_unix_signal_add(SIGTERM, stop, NULL);
    g_unix_signal_add(SIGINT, stop, NULL);
    g_main_loop_run(loop);
    clear_hyprland_bindings();
    if (session_path) {
        GVariant *closed = g_dbus_connection_call_sync(connection, SERVICE, session_path,
            "org.freedesktop.portal.Session", "Close", NULL, NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, NULL);
        if (closed) g_variant_unref(closed);
    }
    g_free(session_path);
    g_free(request_path);
    g_free(hyprland_owner);
    g_object_unref(connection);
    g_main_loop_unref(loop);
    g_hash_table_unref(active_shortcuts);
    return result;
}

