#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <atspi/atspi.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_TREE_NODES 500
#define MAX_TREE_DEPTH 40
#define MAX_CONTEXT_CHARS 500
#define MAX_SELECTION_CHARS 10000
#define MAX_URL_TREE_NODES 256
#define MAX_URL_TREE_DEPTH 40
#define MAX_URL_DOCUMENTS 32
#define MAX_URL_BYTES 8192
#define MAX_URL_SEARCH_MS 100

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

typedef struct {
	AtspiAccessible *accessible;
	gchar *name;
	gchar *url;
	gboolean showing;
	gboolean focused;
	gboolean under_selected_tab;
	gboolean matches_selected_tab;
} UrlCandidate;

typedef struct {
	AtspiAccessible *accessible;
	UrlCandidate *root_document;
	gint depth;
	gboolean under_selected_tab;
} UrlSearchNode;

static void clear_error(GError **error) {
	if (*error != NULL) g_clear_error(error);
}

static void print_json_string(const gchar *value);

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

static Window focused_x11_window(Display *display) {
	Window window;
	Window root = DefaultRootWindow(display);
	int revert;
	XGetInputFocus(display, &window, &revert);
	while (window != None && window != PointerRoot && window != root) {
		XClassHint hint = {0};
		if (XGetClassHint(display, window, &hint)) {
			if (hint.res_name != NULL) XFree(hint.res_name);
			if (hint.res_class != NULL) XFree(hint.res_class);
			return window;
		}
		Window parent;
		Window tree_root;
		Window *children = NULL;
		unsigned int count;
		if (!XQueryTree(display, window, &tree_root, &parent, &children, &count)) break;
		if (children != NULL) XFree(children);
		window = parent;
	}
	return None;
}

static guint window_pid(Display *display, Window window) {
	if (window == None) return 0;
	Atom pid_atom = XInternAtom(display, "_NET_WM_PID", True);
	if (pid_atom == None) return 0;
	Atom type;
	int format;
	unsigned long count;
	unsigned long remaining;
	unsigned char *property = NULL;
	guint pid = 0;
	if (XGetWindowProperty(display, window, pid_atom, 0, 1, False, XA_CARDINAL,
			&type, &format, &count, &remaining, &property) == Success &&
		property != NULL && format == 32 && count == 1) {
		unsigned long value = *(unsigned long *)property;
		if (value > 0 && value <= G_MAXUINT) pid = (guint)value;
	}
	if (property != NULL) XFree(property);
	return pid;
}

static Window active_x11_window(void) {
	Display *display = XOpenDisplay(NULL);
	if (display == NULL) return None;
	Window window = focused_x11_window(display);
	XCloseDisplay(display);
	return window;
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
		XGetWindowProperty(display, active_window, pid_atom, 0, 1, False,
			XA_CARDINAL, &type, &format, &count, &remaining, &property) == Success &&
		property != NULL && format == 32 && count == 1) {
		unsigned long value = *(unsigned long *)property;
		if (value > 0 && value <= G_MAXUINT) pid = (guint)value;
	}
	if (property != NULL) XFree(property);
	XCloseDisplay(display);
	return pid;
}

static guint focused_x11_pid(void) {
	Display *display = XOpenDisplay(NULL);
	if (display == NULL) return 0;
	Window window = focused_x11_window(display);
	guint pid = window_pid(display, window);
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

static gboolean state_contains(AtspiStateSet *states, AtspiStateType state) {
	return states != NULL && atspi_state_set_contains(states, state);
}

static gboolean is_window_role(AtspiRole role) {
	return role == ATSPI_ROLE_FRAME || role == ATSPI_ROLE_WINDOW;
}

static AtspiAccessible *find_active_window(AtspiAccessible *application) {
	GError *error = NULL;
	gint count = atspi_accessible_get_child_count(application, &error);
	if (error != NULL || count <= 0) {
		clear_error(&error);
		return NULL;
	}
	if (count > 128) count = 128;
	AtspiAccessible *active_window = NULL;
	for (gint index = 0; index < count; index++) {
		AtspiAccessible *child =
			atspi_accessible_get_child_at_index(application, index, &error);
		if (error != NULL) {
			clear_error(&error);
			continue;
		}
		if (child == NULL) continue;
		AtspiRole role = atspi_accessible_get_role(child, &error);
		if (error != NULL) {
			clear_error(&error);
			g_object_unref(child);
			continue;
		}
		if (is_window_role(role)) {
			AtspiStateSet *states = atspi_accessible_get_state_set(child);
			gboolean active = state_contains(states, ATSPI_STATE_ACTIVE);
			if (states != NULL) g_object_unref(states);
			if (active) {
				if (active_window != NULL) {
					g_object_unref(active_window);
					active_window = NULL;
					g_object_unref(child);
					return NULL;
				}
				active_window = child;
				continue;
			}
		}
		g_object_unref(child);
	}
	return active_window;
}

static gchar *document_url(AtspiAccessible *accessible) {
	static const gchar *const names[] = {"DocURL", "URI", "URL"};
	GError *error = NULL;
	GHashTable *attributes = NULL;
	if (ATSPI_IS_DOCUMENT(accessible)) {
		attributes = atspi_document_get_document_attributes(
			ATSPI_DOCUMENT(accessible), &error);
		if (error != NULL) {
			clear_error(&error);
			attributes = NULL;
		}
	}
	if (attributes == NULL)
		attributes = atspi_accessible_get_attributes(accessible, &error);
	if (error != NULL) {
		clear_error(&error);
		if (attributes != NULL) g_hash_table_unref(attributes);
		return NULL;
	}
	if (attributes == NULL) return NULL;
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	gchar *url = NULL;
	g_hash_table_iter_init(&iter, attributes);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		if (key == NULL || value == NULL) continue;
		for (guint index = 0; index < G_N_ELEMENTS(names); index++) {
			if (g_ascii_strcasecmp(key, names[index]) == 0 && *(gchar *)value != '\0') {
				url = g_strdup(value);
				break;
			}
		}
		if (url != NULL) break;
	}
	g_hash_table_unref(attributes);
	return url;
}

static gboolean safe_browser_url(const gchar *value) {
	if (value == NULL || *value == '\0' || strlen(value) > MAX_URL_BYTES ||
		!g_utf8_validate(value, -1, NULL)) return FALSE;
	for (const guchar *cursor = (const guchar *)value; *cursor != '\0'; cursor++) {
		if (*cursor <= 0x20 || *cursor == 0x7f) return FALSE;
	}
	GError *error = NULL;
	GUri *uri = g_uri_parse(value, G_URI_FLAGS_NONE, &error);
	if (error != NULL) clear_error(&error);
	if (uri == NULL) return FALSE;
	const gchar *scheme = g_uri_get_scheme(uri);
	const gchar *host = g_uri_get_host(uri);
	const gchar *userinfo = g_uri_get_userinfo(uri);
	gboolean safe = scheme != NULL && host != NULL && *host != '\0' &&
		userinfo == NULL &&
		(g_ascii_strcasecmp(scheme, "http") == 0 ||
		 g_ascii_strcasecmp(scheme, "https") == 0);
	g_uri_unref(uri);
	return safe;
}

static void free_url_candidate(gpointer item) {
	UrlCandidate *candidate = item;
	if (candidate == NULL) return;
	if (candidate->accessible != NULL) g_object_unref(candidate->accessible);
	g_free(candidate->name);
	g_free(candidate->url);
	g_free(candidate);
}

static void free_url_search_node(UrlSearchNode *node) {
	if (node == NULL) return;
	if (node->accessible != NULL) g_object_unref(node->accessible);
	g_free(node);
}

static UrlCandidate *unique_candidate(GPtrArray *candidates,
		gboolean (*matches)(const UrlCandidate *)) {
	UrlCandidate *found = NULL;
	for (guint index = 0; index < candidates->len; index++) {
		UrlCandidate *candidate = g_ptr_array_index(candidates, index);
		if (!matches(candidate)) continue;
		if (found != NULL) return NULL;
		found = candidate;
	}
	return found;
}

static gboolean candidate_matches_tab_name(const UrlCandidate *candidate,
		const gchar *tab_name) {
	if (tab_name == NULL || *tab_name == '\0') return FALSE;
	if (candidate->url != NULL && g_strcmp0(candidate->url, tab_name) == 0)
		return TRUE;
	if (candidate->name == NULL || *candidate->name == '\0') return FALSE;
	if (g_strcmp0(candidate->name, tab_name) == 0) return TRUE;
	gsize name_length = strlen(candidate->name);
	return g_str_has_prefix(tab_name, candidate->name) &&
		tab_name[name_length] == ' ';
}

static gboolean candidate_focused(const UrlCandidate *candidate) {
	return candidate->matches_selected_tab && candidate->showing &&
		candidate->focused;
}

static gboolean candidate_under_selected_tab(const UrlCandidate *candidate) {
	return candidate->under_selected_tab && candidate->showing;
}

static gboolean candidate_showing(const UrlCandidate *candidate) {
	return candidate->matches_selected_tab && candidate->showing;
}

static gchar *active_browser_url(AtspiAccessible *window) {
	GQueue queue = G_QUEUE_INIT;
	UrlSearchNode *initial = g_new0(UrlSearchNode, 1);
	initial->accessible = g_object_ref(window);
	g_queue_push_tail(&queue, initial);
	GPtrArray *candidates = g_ptr_array_new_with_free_func(free_url_candidate);
	GPtrArray *selected_tabs = g_ptr_array_new_with_free_func(g_free);
	gint visited = 0;
	gint64 deadline = g_get_monotonic_time() + MAX_URL_SEARCH_MS * 1000;
	gboolean has_browser_tabs = FALSE;
	GError *error = NULL;

	while (!g_queue_is_empty(&queue) && visited < MAX_URL_TREE_NODES &&
		g_get_monotonic_time() < deadline) {
		UrlSearchNode *node = g_queue_pop_head(&queue);
		visited++;
		AtspiRole role = atspi_accessible_get_role(node->accessible, &error);
		if (error != NULL) {
			clear_error(&error);
			free_url_search_node(node);
			continue;
		}
		AtspiStateSet *states = atspi_accessible_get_state_set(node->accessible);
		gboolean focused = state_contains(states, ATSPI_STATE_FOCUSED);
		gboolean selected = state_contains(states, ATSPI_STATE_SELECTED);
		gboolean showing = state_contains(states, ATSPI_STATE_SHOWING);
		if (node->root_document == NULL && role == ATSPI_ROLE_PAGE_TAB_LIST)
			has_browser_tabs = TRUE;
		gboolean under_selected_tab = node->under_selected_tab ||
			(node->root_document == NULL && role == ATSPI_ROLE_PAGE_TAB && selected);
		if (node->root_document == NULL && role == ATSPI_ROLE_PAGE_TAB && selected) {
			gchar *tab_name = atspi_accessible_get_name(node->accessible, &error);
			if (error != NULL) {
				clear_error(&error);
				g_free(tab_name);
				tab_name = NULL;
			}
			g_ptr_array_add(selected_tabs, tab_name);
		}
		UrlCandidate *root_document = node->root_document;
		if ((role == ATSPI_ROLE_DOCUMENT_WEB ||
			role == ATSPI_ROLE_DOCUMENT_FRAME) && root_document == NULL) {
			if (candidates->len < MAX_URL_DOCUMENTS) {
				root_document = g_new0(UrlCandidate, 1);
				root_document->accessible = g_object_ref(node->accessible);
				root_document->name = atspi_accessible_get_name(
					node->accessible, &error);
				if (error != NULL) {
					clear_error(&error);
					g_free(root_document->name);
					root_document->name = NULL;
				}
				root_document->url = document_url(node->accessible);
				root_document->showing = showing;
				root_document->focused = focused;
				root_document->under_selected_tab = under_selected_tab;
				g_ptr_array_add(candidates, root_document);
			}
		} else if (root_document != NULL && focused) {
			root_document->focused = TRUE;
		}
		if (states != NULL) g_object_unref(states);

		if (node->depth < MAX_URL_TREE_DEPTH &&
			g_get_monotonic_time() < deadline) {
			gint children = atspi_accessible_get_child_count(node->accessible, &error);
			if (error != NULL) {
				clear_error(&error);
				children = 0;
			}
			gint remaining = MAX_URL_TREE_NODES - visited - (gint)queue.length;
			if (children > remaining) children = remaining;
			for (gint index = 0; index < children; index++) {
				if (g_get_monotonic_time() >= deadline) break;
				AtspiAccessible *child = atspi_accessible_get_child_at_index(
					node->accessible, index, &error);
				if (error != NULL) {
					clear_error(&error);
					continue;
				}
				if (child == NULL) continue;
				UrlSearchNode *next = g_new0(UrlSearchNode, 1);
				next->accessible = child;
				next->root_document = root_document;
				next->depth = node->depth + 1;
				next->under_selected_tab = under_selected_tab;
				g_queue_push_tail(&queue, next);
			}
		}
		free_url_search_node(node);
	}
	while (!g_queue_is_empty(&queue))
		free_url_search_node(g_queue_pop_head(&queue));

	if (selected_tabs->len == 1) {
		const gchar *tab_name = g_ptr_array_index(selected_tabs, 0);
		for (guint index = 0; index < candidates->len; index++) {
			UrlCandidate *candidate = g_ptr_array_index(candidates, index);
			candidate->matches_selected_tab = candidate->under_selected_tab ||
				candidate_matches_tab_name(candidate, tab_name);
		}
	}
	UrlCandidate *chosen = NULL;
	if (has_browser_tabs && selected_tabs->len == 1)
		chosen = unique_candidate(candidates, candidate_focused);
	if (has_browser_tabs && chosen == NULL)
		chosen = unique_candidate(candidates, candidate_under_selected_tab);
	if (has_browser_tabs && selected_tabs->len == 1 && chosen == NULL)
		chosen = unique_candidate(candidates, candidate_showing);
	gchar *url = NULL;
	if (chosen != NULL && safe_browser_url(chosen->url)) url = g_strdup(chosen->url);
	g_ptr_array_unref(selected_tabs);
	g_ptr_array_unref(candidates);
	return url == NULL ? g_strdup("") : url;
}

static void print_url(const gchar *url) {
	fputs("{\"url\":", stdout);
	print_json_string(url == NULL ? "" : url);
	fputs("}\n", stdout);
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

static gboolean parse_unsigned_argument(const gchar *value, gulong maximum,
		gulong *parsed) {
	if (value == NULL || *value == '\0') return FALSE;
	errno = 0;
	char *end = NULL;
	unsigned long number = strtoul(value, &end, 10);
	if (errno != 0 || end == value || *end != '\0' || number == 0 ||
		number > maximum) return FALSE;
	*parsed = number;
	return TRUE;
}

static int print_active_url(int argc, char **argv) {
	gulong requested_pid_value = 0;
	gulong requested_window = 0;
	if (argc >= 3 && argv[2][0] != '\0' &&
		!parse_unsigned_argument(argv[2], G_MAXUINT, &requested_pid_value)) {
		print_url("");
		return 0;
	}
	if (argc >= 4 && argv[3][0] != '\0' &&
		!parse_unsigned_argument(argv[3], G_MAXULONG, &requested_window)) {
		print_url("");
		return 0;
	}
	guint requested_pid = (guint)requested_pid_value;
	guint pid = requested_pid;
	if (requested_window != 0) {
		if ((gulong)active_x11_window() != requested_window) {
			print_url("");
			return 0;
		}
		guint current_pid = focused_x11_pid();
		if (current_pid == 0 || (requested_pid != 0 && current_pid != requested_pid)) {
			print_url("");
			return 0;
		}
		pid = current_pid;
	} else if (pid == 0) {
		pid = active_x11_pid();
	}
	if (pid == 0) {
		print_url("");
		return 0;
	}

	atspi_set_timeout(75, 75);
	if (atspi_init() != 0) {
		print_url("");
		return 0;
	}
	AtspiAccessible *desktop = atspi_get_desktop(0);
	AtspiAccessible *application = desktop == NULL ? NULL : find_application(desktop, pid);
	if (desktop != NULL) g_object_unref(desktop);
	if (application == NULL) {
		print_url("");
		return 0;
	}
	AtspiAccessible *window = find_active_window(application);
	gchar *url = window == NULL ? g_strdup("") : active_browser_url(window);
	if (window != NULL) g_object_unref(window);
	gboolean same_focus = requested_window != 0
		? (gulong)active_x11_window() == requested_window && focused_x11_pid() == pid
		: requested_pid != 0 || active_x11_pid() == pid;
	print_url(same_focus ? url : "");
	g_free(url);
	g_object_unref(application);
	return 0;
}

int main(int argc, char **argv) {
	if (argc >= 2 && strcmp(argv[1], "url") == 0)
		return print_active_url(argc, argv);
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
