#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <atspi/atspi.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_TREE_NODES 500
#define MAX_TREE_DEPTH 40
#define MAX_CONTEXT_CHARS 500
#define MAX_SELECTION_CHARS 10000

typedef struct {
	AtspiAccessible *accessible;
	AtspiText *text;
	gint depth;
} SearchNode;

typedef struct {
	gchar *contents;
	gchar *before;
	gchar *after;
	gchar *selected;
} TextData;

static void clear_error(GError **error) {
	if (*error != NULL) g_clear_error(error);
}

static gboolean has_password_marker(GHashTable *attributes) {
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	if (attributes == NULL) return FALSE;
	g_hash_table_iter_init(&iter, attributes);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		if (key == NULL || value == NULL) continue;
		gchar *key_lower = g_ascii_strdown(key, -1);
		gchar *value_lower = g_ascii_strdown(value, -1);
		gboolean marked = strstr(key_lower, "password") != NULL ||
			strstr(key_lower, "protected") != NULL ||
			strstr(value_lower, "password") != NULL ||
			strstr(value_lower, "protected") != NULL;
		g_free(key_lower);
		g_free(value_lower);
		if (marked) return TRUE;
	}
	return FALSE;
}

static gboolean is_password_field(AtspiAccessible *accessible) {
	GError *error = NULL;
	AtspiRole role = atspi_accessible_get_role(accessible, &error);
	if (error != NULL) {
		clear_error(&error);
		return TRUE;
	}
	if (role == ATSPI_ROLE_PASSWORD_TEXT) return TRUE;

	GHashTable *attributes = atspi_accessible_get_attributes(accessible, &error);
	if (error != NULL) {
		clear_error(&error);
		return TRUE;
	}
	gboolean marked = has_password_marker(attributes);
	if (attributes != NULL) g_hash_table_unref(attributes);
	return marked;
}

static guint active_x11_pid(void) {
	Display *display = XOpenDisplay(NULL);
	if (display == NULL) return 0;

	Window root = DefaultRootWindow(display);
	Atom active_atom = XInternAtom(display, "_NET_ACTIVE_WINDOW", True);
	Atom pid_atom = XInternAtom(display, "_NET_WM_PID", True);
	Atom type;
	int format;
	unsigned long count;
	unsigned long remaining;
	unsigned char *property = NULL;
	Window active_window = None;
	guint pid = 0;

	if (active_atom != None && pid_atom != None &&
		XGetWindowProperty(display, root, active_atom, 0, 1, False, XA_WINDOW,
			&type, &format, &count, &remaining, &property) == Success &&
		property != NULL && format == 32 && count == 1) {
		active_window = *(Window *)property;
	}
	if (property != NULL) XFree(property);
	property = NULL;
	if (active_window != None &&
		XGetWindowProperty(display, active_window, pid_atom, 0, 1, False, XA_CARDINAL,
			&type, &format, &count, &remaining, &property) == Success &&
		property != NULL && format == 32 && count == 1) {
		unsigned long value = *(unsigned long *)property;
		if (value > 0 && value <= G_MAXUINT) pid = (guint)value;
	}
	if (property != NULL) XFree(property);
	XCloseDisplay(display);
	return pid;
}

static guint focused_pid(void) {
	const gchar *wayland_pid = g_getenv("WISPR_FLOW_FOCUSED_PID");
	if (wayland_pid != NULL) {
		char *end = NULL;
		errno = 0;
		unsigned long value = strtoul(wayland_pid, &end, 10);
		if (errno == 0 && end != wayland_pid && *end == '\0' &&
			value > 0 && value <= G_MAXUINT) return (guint)value;
		return 0;
	}
	return active_x11_pid();
}

static AtspiAccessible *find_application(AtspiAccessible *desktop, guint pid) {
	GError *error = NULL;
	gint count = atspi_accessible_get_child_count(desktop, &error);
	if (error != NULL || count <= 0) {
		clear_error(&error);
		return NULL;
	}
	if (count > 128) count = 128;
	for (gint index = 0; index < count; index++) {
		AtspiAccessible *application =
			atspi_accessible_get_child_at_index(desktop, index, &error);
		if (error != NULL) {
			clear_error(&error);
			continue;
		}
		if (application == NULL) continue;
		guint application_pid = atspi_accessible_get_process_id(application, &error);
		if (error == NULL && application_pid == pid) return application;
		clear_error(&error);
		g_object_unref(application);
	}
	return NULL;
}

static AtspiText *find_focused_text(AtspiAccessible *application,
		gboolean require_editable, gboolean require_selection,
		gboolean *password_focused) {
	GQueue queue = G_QUEUE_INIT;
	SearchNode *initial = g_new0(SearchNode, 1);
	initial->accessible = g_object_ref(application);
	g_queue_push_tail(&queue, initial);
	gint visited = 0;
	AtspiText *found = NULL;
	GError *error = NULL;

	while (!g_queue_is_empty(&queue) && visited < MAX_TREE_NODES) {
		SearchNode *node = g_queue_pop_head(&queue);
		visited++;
		AtspiStateSet *states = atspi_accessible_get_state_set(node->accessible);
		gboolean focused = states != NULL &&
			atspi_state_set_contains(states, ATSPI_STATE_FOCUSED);
		gboolean editable = states != NULL &&
			atspi_state_set_contains(states, ATSPI_STATE_EDITABLE);
		if (states != NULL) g_object_unref(states);

		if (focused && (!require_editable || editable) &&
			atspi_accessible_is_text(node->accessible)) {
			if (is_password_field(node->accessible)) {
				*password_focused = TRUE;
				g_object_unref(node->accessible);
				g_free(node);
				break;
			}
			AtspiText *text = atspi_accessible_get_text_iface(node->accessible);
			if (text != NULL) {
				gint selections = require_selection
					? atspi_text_get_n_selections(text, &error)
					: 0;
				if (error == NULL && (!require_selection || selections > 0)) {
					found = g_object_ref(text);
					g_object_unref(text);
					g_object_unref(node->accessible);
					g_free(node);
					break;
				}
				clear_error(&error);
				g_object_unref(text);
			}
		}

		if (node->depth < MAX_TREE_DEPTH) {
			gint children = atspi_accessible_get_child_count(node->accessible, &error);
			if (error == NULL && children > 0) {
				gint remaining = MAX_TREE_NODES - visited - (gint)queue.length;
				if (children > remaining) children = remaining;
				for (gint index = 0; index < children; index++) {
					AtspiAccessible *child = atspi_accessible_get_child_at_index(
						node->accessible, index, &error);
					if (error != NULL) {
						clear_error(&error);
						continue;
					}
					if (child == NULL) continue;
					SearchNode *next = g_new0(SearchNode, 1);
					next->accessible = child;
					next->depth = node->depth + 1;
					g_queue_push_tail(&queue, next);
				}
			} else {
				clear_error(&error);
			}
		}
		g_object_unref(node->accessible);
		g_free(node);
	}
	while (!g_queue_is_empty(&queue)) {
		SearchNode *node = g_queue_pop_head(&queue);
		g_object_unref(node->accessible);
		g_free(node);
	}
	return found;
}

static gchar *read_text(AtspiText *text, gint start, gint end, GError **error) {
	if (start < 0 || end < start) return g_strdup("");
	gchar *value = atspi_text_get_text(text, start, end, error);
	if (*error != NULL) return NULL;
	return value == NULL ? g_strdup("") : value;
}

static gchar *truncate_prefix(const gchar *value, glong maximum) {
	glong length = g_utf8_strlen(value, -1);
	if (length <= maximum) return g_strdup(value);
	const gchar *end = g_utf8_offset_to_pointer(value, maximum);
	return g_strndup(value, end - value);
}

static gchar *truncate_suffix(const gchar *value, glong maximum) {
	glong length = g_utf8_strlen(value, -1);
	if (length <= maximum) return g_strdup(value);
	const gchar *start = g_utf8_offset_to_pointer(value, length - maximum);
	return g_strdup(start);
}

static void print_json_string(const gchar *value) {
	putchar('"');
	for (const guchar *cursor = (const guchar *)value; *cursor != '\0'; cursor++) {
		switch (*cursor) {
			case '"': fputs("\\\"", stdout); break;
			case '\\': fputs("\\\\", stdout); break;
			case '\b': fputs("\\b", stdout); break;
			case '\f': fputs("\\f", stdout); break;
			case '\n': fputs("\\n", stdout); break;
			case '\r': fputs("\\r", stdout); break;
			case '\t': fputs("\\t", stdout); break;
			default:
				if (*cursor < 0x20) printf("\\u%04x", *cursor);
				else putchar(*cursor);
		}
	}
	putchar('"');
}

static void print_context(gboolean functioning, const TextData *data) {
	printf("{\"accessibilityIsFunctioning\":%s,\"couldNotGetTextBoxInfo\":%s,"
		"\"isEditable\":%s,\"contents\":",
		functioning ? "true" : "false", data == NULL ? "true" : "false",
		data == NULL ? "false" : "true");
	print_json_string(data == NULL ? "" : data->contents);
	fputs(",\"beforeText\":", stdout);
	print_json_string(data == NULL ? "" : data->before);
	fputs(",\"afterText\":", stdout);
	print_json_string(data == NULL ? "" : data->after);
	fputs(",\"selectedText\":", stdout);
	print_json_string(data == NULL ? "" : data->selected);
	fputs("}\n", stdout);
}

static void print_selection(const gchar *selected) {
	fputs("{\"afterText\":\"\",\"beforeText\":\"\",\"contents\":\"\","
		"\"selectedText\":", stdout);
	print_json_string(selected == NULL ? "" : selected);
	fputs("}\n", stdout);
}

static TextData *read_context(AtspiText *text, gboolean selection_only) {
	GError *error = NULL;
	gint count = atspi_text_get_character_count(text, &error);
	if (error != NULL || count < 0) {
		clear_error(&error);
		return NULL;
	}
	AtspiRange *selection = atspi_text_get_selection(text, 0, &error);
	if (error != NULL) {
		clear_error(&error);
		selection = NULL;
	}
	// Polish replaces the whole selection. Never return only a prefix of it.
	if (selection != NULL &&
		selection->end_offset - selection->start_offset > MAX_SELECTION_CHARS) {
		g_free(selection);
		return NULL;
	}
	if (selection_only) {
		gchar *selected = g_strdup("");
		if (selection != NULL) {
			gint start = CLAMP(selection->start_offset, 0, count);
			gint end = CLAMP(selection->end_offset, start, count);
			g_free(selected);
			selected = read_text(text, start, end, &error);
		}
		if (selection != NULL) g_free(selection);
		if (error != NULL) {
			clear_error(&error);
			g_free(selected);
			return NULL;
		}
		TextData *data = g_new0(TextData, 1);
		data->selected = selected == NULL ? g_strdup("") : selected;
		data->contents = g_strdup("");
		data->before = g_strdup("");
		data->after = g_strdup("");
		return data;
	}
	gint caret = atspi_text_get_caret_offset(text, &error);
	if (error != NULL || caret < 0 || caret > count) {
		clear_error(&error);
		if (selection != NULL) g_free(selection);
		return NULL;
	}

	gint before_end = selection == NULL ? caret : CLAMP(selection->start_offset, 0, count);
	gint after_start = selection == NULL ? caret : CLAMP(selection->end_offset, before_end, count);
	gint before_start = MAX(0, before_end - MAX_CONTEXT_CHARS);
	gint after_end = MIN(count, after_start + MAX_CONTEXT_CHARS);
	gint contents_start = MAX(0, count - MAX_CONTEXT_CHARS);
	gchar *before = read_text(text, before_start, before_end, &error);
	gchar *after = read_text(text, after_start, after_end, &error);
	gchar *contents = read_text(text, contents_start, count, &error);
	gchar *selected = g_strdup("");
	if (selection != NULL) {
		gint start = CLAMP(selection->start_offset, 0, count);
		gint end = CLAMP(selection->end_offset, start, count);
		g_free(selected);
		selected = read_text(text, start, end, &error);
	}
	if (selection != NULL) g_free(selection);
	if (error != NULL || before == NULL || after == NULL || contents == NULL || selected == NULL) {
		clear_error(&error);
		g_free(before);
		g_free(after);
		g_free(contents);
		g_free(selected);
		return NULL;
	}
	TextData *data = g_new0(TextData, 1);
	data->before = truncate_suffix(before, MAX_CONTEXT_CHARS);
	data->after = truncate_prefix(after, MAX_CONTEXT_CHARS);
	data->contents = truncate_suffix(contents, MAX_CONTEXT_CHARS);
	data->selected = selected;
	g_free(before);
	g_free(after);
	g_free(contents);
	return data;
}

static void free_text_data(TextData *data) {
	if (data == NULL) return;
	g_free(data->contents);
	g_free(data->before);
	g_free(data->after);
	g_free(data->selected);
	g_free(data);
}

int main(int argc, char **argv) {
	if (argc < 2 || (strcmp(argv[1], "context") != 0 &&
		strcmp(argv[1], "selection") != 0)) {
		print_context(FALSE, NULL);
		return 0;
	}
	const gboolean selection_only = strcmp(argv[1], "selection") == 0;
	if (argc >= 3) g_setenv("WISPR_FLOW_FOCUSED_PID", argv[2], TRUE);
	guint pid = focused_pid();
	if (pid == 0) {
		if (selection_only) print_selection("");
		else print_context(FALSE, NULL);
		return 0;
	}

	atspi_set_timeout(75, 75);
	if (atspi_init() != 0) {
		if (selection_only) print_selection("");
		else print_context(FALSE, NULL);
		return 0;
	}
	AtspiAccessible *desktop = atspi_get_desktop(0);
	AtspiAccessible *application = desktop == NULL ? NULL : find_application(desktop, pid);
	if (desktop != NULL) g_object_unref(desktop);
	if (application == NULL) {
		atspi_exit();
		if (selection_only) print_selection("");
		else print_context(FALSE, NULL);
		return 0;
	}

	gboolean password_focused = FALSE;
	AtspiText *text = find_focused_text(application, !selection_only,
		selection_only, &password_focused);
	TextData *data = text == NULL || password_focused ? NULL : read_context(text, selection_only);
	if (text != NULL) g_object_unref(text);
	gboolean same_application = focused_pid() == pid;
	if (selection_only) print_selection(same_application && data != NULL ? data->selected : "");
	else print_context(TRUE, same_application ? data : NULL);
	free_text_data(data);
	g_object_unref(application);
	atspi_exit();
	return 0;
}
