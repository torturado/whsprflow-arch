#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <atspi/atspi.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAX_TREE_NODES 500
#define MAX_TREE_DEPTH 40
#define MAX_FOCUSED_MATCHES 8
#define CALL_TIMEOUT_MS 75
#define COLLECTION_TIMEOUT_MS 200
#define MAX_FLATTEN_NODES 100
#define MAX_FLATTEN_DEPTH 20
#define MAX_FLATTEN_CHARS 20000
#define EMBEDDED_OBJECT_CHARACTER 0xFFFC
#define TEXT_RETRY_ATTEMPTS 5
#define TEXT_RETRY_DELAY_MS 10
#define MAX_CONTEXT_CHARS 500
#define MAX_SELECTION_CHARS 10000
#define MAX_SENSITIVE_ATTRIBUTES 64
#define MAX_ATTRIBUTE_BYTES 4096
#define MAX_IDE_CONTEXT_CHARS 6000
#define MAX_IDE_FILENAME_CHARS 512
#define MAX_IDE_FILENAME_BYTES (MAX_IDE_FILENAME_CHARS * 4)
#define MAX_IDE_FILENAME_LABEL_DECORATION_BYTES 32
#define MAX_IDE_APPLICATION_NAME_BYTES 128
#define MAX_IDE_SELECTED_TABS 32
#define MAX_URL_TREE_NODES 256
#define MAX_URL_TREE_DEPTH 40
#define MAX_URL_DOCUMENTS 32
#define MAX_URL_BYTES 8192
#define MAX_URL_SEARCH_MS 100
#define MAX_OBSERVED_PASTE_CHARS 10000
#define MAX_OBSERVED_PASTE_BYTES (MAX_OBSERVED_PASTE_CHARS * 4)
#define MAX_OBSERVED_PASTE_BASE64_BYTES (((MAX_OBSERVED_PASTE_BYTES + 2) / 3) * 4)
#define EDIT_OBSERVATION_INPUT_TIMEOUT_MS 1000
#define EDIT_OBSERVATION_TIMEOUT_MS 12000
#define EDIT_OBSERVATION_IDLE_MS 1000

typedef struct {
	AtspiAccessible *accessible;
	AtspiText *text;
	gint depth;
} SearchNode;

typedef struct {
	gchar *file_name;
	gchar *contents;
	gboolean screen_reader_mode;
} IdeContext;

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

typedef struct {
	AtspiAccessible *application;
	/* The focused editable field, and the object inside it that reports edits. */
	AtspiAccessible *field;
	AtspiAccessible *target;
	AtspiText *text;
	AtspiEventListener *listener;
	GMainLoop *loop;
	gchar *pasted_text;
	guint pid;
	gulong window_id;
	gint insertion_start;
	gint selection_end;
	gint span_start;
	gint span_end;
	gint replacement_offset;
	gint64 deadline;
	gint64 arm_deadline;
	gint64 last_change;
	gboolean paste_listening;
	gboolean armed;
	gboolean paste_observed;
	gboolean changed;
	gboolean replacement_pending;
	gboolean replacement_started;
	gboolean replacement_ambiguous;
	gboolean finished;
} EditObservation;

static void clear_error(GError **error) {
	if (*error != NULL) g_clear_error(error);
}

static void print_json_string(const gchar *value);

static gboolean has_sensitive_marker(GHashTable *attributes) {
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	if (attributes == NULL) return FALSE;
	if (g_hash_table_size(attributes) > MAX_SENSITIVE_ATTRIBUTES) return TRUE;
	/* Unknown oversized metadata is treated as sensitive without copying it. */
	g_hash_table_iter_init(&iter, attributes);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		if (key == NULL || value == NULL ||
			strnlen(key, MAX_ATTRIBUTE_BYTES + 1) > MAX_ATTRIBUTE_BYTES ||
			strnlen(value, MAX_ATTRIBUTE_BYTES + 1) > MAX_ATTRIBUTE_BYTES)
			return TRUE;
		gchar *key_lower = g_ascii_strdown(key, -1);
		gchar *value_lower = g_ascii_strdown(value, -1);
		gboolean marked = strstr(key_lower, "password") != NULL ||
			strstr(key_lower, "protected") != NULL ||
			strstr(key_lower, "private") != NULL ||
			strstr(value_lower, "password") != NULL ||
			strstr(value_lower, "protected") != NULL ||
			strstr(value_lower, "private") != NULL;
		g_free(key_lower);
		g_free(value_lower);
		if (marked) return TRUE;
	}
	return FALSE;
}

static gboolean is_sensitive_field(AtspiAccessible *accessible) {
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
	gboolean marked = has_sensitive_marker(attributes);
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

typedef enum {
	FOCUSED_TEXT_NONE,
	FOCUSED_TEXT_FOUND,
	FOCUSED_TEXT_SENSITIVE,
} FocusedTextMatch;

/* On FOUND, *text holds a new reference to the focused field's text. */
static FocusedTextMatch match_focused_text(AtspiAccessible *accessible,
		gboolean require_editable, gboolean require_selection, AtspiText **text) {
	AtspiStateSet *states = atspi_accessible_get_state_set(accessible);
	gboolean focused = state_contains(states, ATSPI_STATE_FOCUSED);
	gboolean editable = state_contains(states, ATSPI_STATE_EDITABLE);
	if (states != NULL) g_object_unref(states);
	if (!focused || (require_editable && !editable) ||
		!atspi_accessible_is_text(accessible)) return FOCUSED_TEXT_NONE;
	if (is_sensitive_field(accessible)) return FOCUSED_TEXT_SENSITIVE;

	AtspiText *candidate = atspi_accessible_get_text_iface(accessible);
	if (candidate == NULL) return FOCUSED_TEXT_NONE;
	if (require_selection) {
		GError *error = NULL;
		gint selections = atspi_text_get_n_selections(candidate, &error);
		if (error != NULL || selections <= 0) {
			clear_error(&error);
			g_object_unref(candidate);
			return FOCUSED_TEXT_NONE;
		}
	}
	*text = candidate;
	return FOCUSED_TEXT_FOUND;
}

/*
 * ATK-based toolkits (Chromium, Electron, Firefox and GTK3) implement the
 * Collection interface and search their own tree in one call, so a focused
 * field deep inside a long page or chat is still found. Returns FALSE when a
 * window cannot answer or reports no focused field, so the caller walks the
 * tree: Qt advertises Collection but searches only below the window, which
 * misses a top-level field. Several focused fields are resolved by the active
 * window, or the result is empty.
 */
static gboolean find_focused_text_by_collection(AtspiAccessible *application,
		gboolean require_editable, gboolean require_selection,
		gboolean *password_focused, AtspiAccessible **target_accessible,
		AtspiText **found) {
	GError *error = NULL;
	gint windows = atspi_accessible_get_child_count(application, &error);
	if (error != NULL || windows <= 0) {
		clear_error(&error);
		return FALSE;
	}
	if (windows > 128) windows = 128;

	AtspiStateSet *focused_state = atspi_state_set_new(NULL);
	atspi_state_set_add(focused_state, ATSPI_STATE_FOCUSED);
	AtspiMatchRule *rule = atspi_match_rule_new(focused_state,
		ATSPI_Collection_MATCH_ALL, NULL, ATSPI_Collection_MATCH_NONE,
		NULL, ATSPI_Collection_MATCH_NONE, NULL, ATSPI_Collection_MATCH_NONE,
		FALSE);
	g_object_unref(focused_state);

	gboolean supported = TRUE;
	gboolean sensitive = FALSE;
	gint candidates = 0;
	gint active_candidates = 0;
	AtspiText *candidate_text = NULL;
	AtspiAccessible *candidate_accessible = NULL;
	gboolean candidate_active = FALSE;
	for (gint index = 0; index < windows && supported && !sensitive; index++) {
		AtspiAccessible *window =
			atspi_accessible_get_child_at_index(application, index, &error);
		if (error != NULL || window == NULL) {
			clear_error(&error);
			supported = FALSE;
			break;
		}
		AtspiCollection *collection = atspi_accessible_get_collection_iface(window);
		GArray *matches = NULL;
		if (collection != NULL) {
			// The search is one call that walks the whole tree inside the app.
			atspi_set_timeout(COLLECTION_TIMEOUT_MS, COLLECTION_TIMEOUT_MS);
			matches = atspi_collection_get_matches(collection, rule,
				ATSPI_Collection_SORT_ORDER_CANONICAL, MAX_FOCUSED_MATCHES, TRUE,
				&error);
			atspi_set_timeout(CALL_TIMEOUT_MS, CALL_TIMEOUT_MS);
			g_object_unref(collection);
		}
		if (collection == NULL || error != NULL || matches == NULL) {
			clear_error(&error);
			if (matches != NULL) g_array_free(matches, TRUE);
			g_object_unref(window);
			supported = FALSE;
			break;
		}
		AtspiStateSet *window_states = atspi_accessible_get_state_set(window);
		gboolean active = state_contains(window_states, ATSPI_STATE_ACTIVE);
		if (window_states != NULL) g_object_unref(window_states);
		for (guint match_index = 0; match_index < matches->len; match_index++) {
			AtspiAccessible *match =
				g_array_index(matches, AtspiAccessible *, match_index);
			AtspiText *text = NULL;
			FocusedTextMatch result = sensitive ? FOCUSED_TEXT_NONE :
				match_focused_text(match, require_editable, require_selection, &text);
			if (result == FOCUSED_TEXT_SENSITIVE) sensitive = TRUE;
			if (result == FOCUSED_TEXT_FOUND) {
				candidates++;
				if (active) active_candidates++;
				if (candidate_text == NULL || (active && !candidate_active)) {
					if (candidate_text != NULL) g_object_unref(candidate_text);
					if (candidate_accessible != NULL) g_object_unref(candidate_accessible);
					candidate_text = text;
					candidate_accessible = g_object_ref(match);
					candidate_active = active;
				} else {
					g_object_unref(text);
				}
			}
			g_object_unref(match);
		}
		g_array_free(matches, TRUE);
		g_object_unref(window);
	}
	g_object_unref(rule);

	gboolean unique = candidates == 1 || active_candidates == 1;
	if (supported && !sensitive && unique) {
		*found = candidate_text;
		if (target_accessible != NULL) *target_accessible = candidate_accessible;
		else g_object_unref(candidate_accessible);
		candidate_text = NULL;
		candidate_accessible = NULL;
	}
	if (candidate_text != NULL) g_object_unref(candidate_text);
	if (candidate_accessible != NULL) g_object_unref(candidate_accessible);
	if (supported && sensitive) *password_focused = TRUE;
	return supported && (sensitive || candidates > 0);
}

static AtspiText *find_focused_text_in_tree(AtspiAccessible *application,
		gboolean require_editable, gboolean require_selection,
		gboolean *password_focused, AtspiAccessible **target_accessible) {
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
		FocusedTextMatch match = match_focused_text(node->accessible,
			require_editable, require_selection, &found);
		if (match == FOCUSED_TEXT_SENSITIVE) *password_focused = TRUE;
		if (match != FOCUSED_TEXT_NONE) {
			if (match == FOCUSED_TEXT_FOUND && target_accessible != NULL)
				*target_accessible = g_object_ref(node->accessible);
			g_object_unref(node->accessible);
			g_free(node);
			break;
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

static AtspiText *find_focused_text(AtspiAccessible *application,
		gboolean require_editable, gboolean require_selection,
		gboolean *password_focused, AtspiAccessible **target_accessible) {
	AtspiText *found = NULL;
	if (find_focused_text_by_collection(application, require_editable,
		require_selection, password_focused, target_accessible, &found))
		return found;
	return find_focused_text_in_tree(application, require_editable,
		require_selection, password_focused, target_accessible);
}

/*
 * Chromium and Electron join the accessibility bus when asked to
 * (ACCESSIBILITY_ENABLED=1 or org.a11y.Status.IsEnabled), but expose web
 * content only when started with --force-renderer-accessibility or while Orca
 * runs. Returns TRUE only when every window answers that it holds no web
 * document; an error or timeout leaves the cause unknown.
 */
static gboolean chromium_lacks_web_content(AtspiAccessible *application) {
	GError *error = NULL;
	gchar *toolkit = atspi_accessible_get_toolkit_name(application, &error);
	gboolean chromium = error == NULL && g_strcmp0(toolkit, "Chromium") == 0;
	clear_error(&error);
	g_free(toolkit);
	if (!chromium) return FALSE;
	gint windows = atspi_accessible_get_child_count(application, &error);
	if (error != NULL || windows <= 0) {
		clear_error(&error);
		return FALSE;
	}
	if (windows > 128) windows = 128;

	AtspiStateSet *any_state = atspi_state_set_new(NULL);
	GArray *roles = g_array_new(FALSE, FALSE, sizeof(gint));
	gint document_role = ATSPI_ROLE_DOCUMENT_WEB;
	g_array_append_val(roles, document_role);
	AtspiMatchRule *rule = atspi_match_rule_new(any_state,
		ATSPI_Collection_MATCH_NONE, NULL, ATSPI_Collection_MATCH_NONE,
		roles, ATSPI_Collection_MATCH_ANY, NULL, ATSPI_Collection_MATCH_NONE,
		FALSE);
	g_array_free(roles, TRUE);
	g_object_unref(any_state);

	gboolean lacks = TRUE;
	for (gint index = 0; index < windows && lacks; index++) {
		AtspiAccessible *window =
			atspi_accessible_get_child_at_index(application, index, &error);
		if (error != NULL || window == NULL) {
			clear_error(&error);
			lacks = FALSE;
			break;
		}
		AtspiCollection *collection = atspi_accessible_get_collection_iface(window);
		GArray *matches = NULL;
		if (collection != NULL) {
			atspi_set_timeout(COLLECTION_TIMEOUT_MS, COLLECTION_TIMEOUT_MS);
			matches = atspi_collection_get_matches(collection, rule,
				ATSPI_Collection_SORT_ORDER_CANONICAL, 1, TRUE, &error);
			atspi_set_timeout(CALL_TIMEOUT_MS, CALL_TIMEOUT_MS);
			g_object_unref(collection);
		}
		if (collection == NULL || error != NULL || matches == NULL ||
			matches->len > 0) lacks = FALSE;
		clear_error(&error);
		if (matches != NULL) {
			for (guint match = 0; match < matches->len; match++)
				g_object_unref(g_array_index(matches, AtspiAccessible *, match));
			g_array_free(matches, TRUE);
		}
		g_object_unref(window);
	}
	g_object_unref(rule);
	return lacks;
}

/* Why no focused field could be read, when the cause is a setup the user can fix. */
static const gchar *unavailable_reason(AtspiAccessible *application) {
	if (application == NULL) return "application";
	return chromium_lacks_web_content(application) ? "web-content" : NULL;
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

static void print_unavailable_reason(const gchar *reason, guint pid) {
	if (reason == NULL) return;
	fputs(",\"unavailableReason\":", stdout);
	print_json_string(reason);
	if (pid != 0) printf(",\"processId\":%u", pid);
}

static void print_context(gboolean functioning, const TextData *data,
		const gchar *reason, guint pid) {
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
	print_unavailable_reason(reason, pid);
	fputs("}\n", stdout);
}

static gchar *ide_editor_label_decoration(gchar *name) {
	gchar *separator = strrchr(name, ',');
	if (separator == NULL || separator[1] != ' ') return NULL;
	const gchar *suffix = separator + 2;
	if (g_strcmp0(suffix, "preview") == 0 ||
		g_strcmp0(suffix, "pinned") == 0)
		return separator;
	const gchar *group = NULL;
	if (g_str_has_prefix(suffix, "Group ")) group = suffix + 6;
	else if (g_str_has_prefix(suffix, "Editor Group ")) group = suffix + 13;
	if (group == NULL || *group == '\0') return NULL;
	gboolean nonzero = FALSE;
	for (const guchar *cursor = (const guchar *)group; *cursor != '\0'; cursor++) {
		if (!g_ascii_isdigit(*cursor)) return NULL;
		if (*cursor != '0') nonzero = TRUE;
	}
	return nonzero ? separator : NULL;
}

static gchar *ide_file_name(const gchar *value) {
	gsize maximum_label_bytes = MAX_IDE_FILENAME_BYTES +
		MAX_IDE_FILENAME_LABEL_DECORATION_BYTES;
	if (value == NULL ||
		strnlen(value, maximum_label_bytes + 1) > maximum_label_bytes ||
		!g_utf8_validate(value, -1, NULL) || strstr(value, "://") != NULL)
		return NULL;
	gchar *name = g_path_get_basename(value);
	g_strstrip(name);
	gchar *decoration;
	while ((decoration = ide_editor_label_decoration(name)) != NULL) {
		*decoration = '\0';
		g_strstrip(name);
	}
	glong length = g_utf8_strlen(name, -1);
	const gchar *extension = strrchr(name, '.');
	if (length <= 0 || length > MAX_IDE_FILENAME_CHARS || extension == NULL ||
		extension == name || extension[1] == '\0') {
		g_free(name);
		return NULL;
	}
	for (const gchar *cursor = name; *cursor != '\0'; cursor = g_utf8_next_char(cursor)) {
		gunichar character = g_utf8_get_char(cursor);
		if (g_unichar_iscntrl(character) || character == '/' || character == '\\' ||
			character == ':' || character == '?' || character == '#' || character == '*' ||
			character == '<' || character == '>' || character == '|' || character == '"') {
			g_free(name);
			return NULL;
		}
	}
	for (const guchar *cursor = (const guchar *)extension + 1; *cursor != '\0'; cursor++) {
		if (!g_ascii_isalnum(*cursor) && *cursor != '_' && *cursor != '-' && *cursor != '+') {
			g_free(name);
			return NULL;
		}
	}
	return name;
}

static gchar *read_ide_text(AtspiText *text) {
	GError *error = NULL;
	gint count = atspi_text_get_character_count(text, &error);
	if (error != NULL || count <= 0) {
		clear_error(&error);
		return NULL;
	}
	gint caret = atspi_text_get_caret_offset(text, &error);
	if (error != NULL || caret < 0 || caret > count) {
		clear_error(&error);
		return NULL;
	}
	gint start = MAX(0, caret - MAX_IDE_CONTEXT_CHARS / 2);
	gint end = MIN(count, start + MAX_IDE_CONTEXT_CHARS);
	if (end - start < MAX_IDE_CONTEXT_CHARS && end == count)
		start = MAX(0, end - MAX_IDE_CONTEXT_CHARS);
	gchar *contents = atspi_text_get_text(text, start, end, &error);
	if (error != NULL || contents == NULL || !g_utf8_validate(contents, -1, NULL)) {
		clear_error(&error);
		g_free(contents);
		return NULL;
	}
	return contents;
}

static IdeContext *read_ide_context(AtspiAccessible *window) {
	GQueue queue = G_QUEUE_INIT;
	SearchNode *initial = g_new0(SearchNode, 1);
	initial->accessible = g_object_ref(window);
	g_queue_push_tail(&queue, initial);
	guint visited = 0;
	gboolean complete = TRUE;
	gboolean protected_focus = FALSE;
	gboolean multiple_focused_editors = FALSE;
	gboolean screen_reader_mode = FALSE;
	AtspiAccessible *focused_accessible = NULL;
	AtspiText *focused_text = NULL;
	gchar *focused_name = NULL;
	GPtrArray *selected_tabs = g_ptr_array_new_with_free_func(g_free);

	while (!g_queue_is_empty(&queue) && visited < MAX_TREE_NODES) {
		SearchNode *node = g_queue_pop_head(&queue);
		visited++;
		GError *error = NULL;
		AtspiRole role = atspi_accessible_get_role(node->accessible, &error);
		if (error != NULL) {
			clear_error(&error);
			complete = FALSE;
			g_object_unref(node->accessible);
			g_free(node);
			break;
		}
		AtspiStateSet *states = atspi_accessible_get_state_set(node->accessible);
		gboolean focused = state_contains(states, ATSPI_STATE_FOCUSED);
		gboolean editable = state_contains(states, ATSPI_STATE_EDITABLE);
		gboolean selected = state_contains(states, ATSPI_STATE_SELECTED);
		if (states != NULL) g_object_unref(states);

		if (focused && editable && atspi_accessible_is_text(node->accessible)) {
			if (is_sensitive_field(node->accessible)) {
				protected_focus = TRUE;
			} else if (focused_accessible != NULL) {
				multiple_focused_editors = TRUE;
			} else {
				focused_accessible = g_object_ref(node->accessible);
				focused_text = atspi_accessible_get_text_iface(node->accessible);
				focused_name = atspi_accessible_get_name(node->accessible, &error);
				if (error != NULL) {
					clear_error(&error);
					complete = FALSE;
				}
			}
		}

		if (role == ATSPI_ROLE_PAGE_TAB && selected) {
			if (selected_tabs->len >= MAX_IDE_SELECTED_TABS) {
				complete = FALSE;
			} else {
				gchar *tab_name = atspi_accessible_get_name(node->accessible, &error);
				if (error != NULL) {
					clear_error(&error);
					complete = FALSE;
				} else {
					gchar *file_name = ide_file_name(tab_name);
					if (file_name != NULL) g_ptr_array_add(selected_tabs, file_name);
				}
				g_free(tab_name);
			}
		} else if (role == ATSPI_ROLE_BUTTON) {
			gchar *name = atspi_accessible_get_name(node->accessible, &error);
			static const gchar screen_reader_name[] = "Screen Reader Optimized";
			if (error != NULL) clear_error(&error);
			else if (name != NULL &&
				strnlen(name, sizeof(screen_reader_name)) == sizeof(screen_reader_name) - 1 &&
				memcmp(name, screen_reader_name, sizeof(screen_reader_name) - 1) == 0)
				screen_reader_mode = TRUE;
			g_free(name);
		}

		gint children = atspi_accessible_get_child_count(node->accessible, &error);
		if (error != NULL) {
			clear_error(&error);
			complete = FALSE;
			children = 0;
		}
		if (node->depth >= MAX_TREE_DEPTH && children > 0) complete = FALSE;
		if (children > 0 && node->depth < MAX_TREE_DEPTH) {
			gint remaining = MAX_TREE_NODES - visited - (gint)queue.length;
			if (children > remaining) {
				complete = FALSE;
				children = remaining;
			}
			for (gint index = 0; index < children; index++) {
				AtspiAccessible *child = atspi_accessible_get_child_at_index(
					node->accessible, index, &error);
				if (error != NULL) {
					clear_error(&error);
					complete = FALSE;
					continue;
				}
				if (child == NULL) {
					complete = FALSE;
					continue;
				}
				SearchNode *next = g_new0(SearchNode, 1);
				next->accessible = child;
				next->depth = node->depth + 1;
				g_queue_push_tail(&queue, next);
			}
		}
		g_object_unref(node->accessible);
		g_free(node);
	}
	if (!g_queue_is_empty(&queue)) complete = FALSE;
	while (!g_queue_is_empty(&queue)) {
		SearchNode *node = g_queue_pop_head(&queue);
		g_object_unref(node->accessible);
		g_free(node);
	}

	IdeContext *context = g_new0(IdeContext, 1);
	if (complete && !protected_focus && !multiple_focused_editors &&
		focused_accessible != NULL && focused_text != NULL && focused_name != NULL) {
		gchar *editor_file = ide_file_name(focused_name);
		guint matching_tabs = 0;
		if (editor_file != NULL) {
			for (guint index = 0; index < selected_tabs->len; index++) {
				if (g_strcmp0(editor_file, g_ptr_array_index(selected_tabs, index)) == 0)
					matching_tabs++;
			}
		}
		if (matching_tabs == 1) {
			context->contents = read_ide_text(focused_text);
			if (context->contents != NULL && context->contents[0] != '\0') {
				context->file_name = editor_file;
				context->screen_reader_mode = screen_reader_mode;
				editor_file = NULL;
			}
		}
		g_free(editor_file);
	}

	if (focused_accessible != NULL) g_object_unref(focused_accessible);
	if (focused_text != NULL) g_object_unref(focused_text);
	g_free(focused_name);
	g_ptr_array_unref(selected_tabs);
	return context;
}

static void print_ide_context(const IdeContext *context) {
	fputs("{\"fileNames\":[", stdout);
	if (context != NULL && context->file_name != NULL)
		print_json_string(context->file_name);
	fputs("],\"textAreaContents\":[", stdout);
	if (context != NULL && context->contents != NULL)
		print_json_string(context->contents);
	fputs("]", stdout);
	if (context != NULL && context->screen_reader_mode)
		fputs(",\"screenReaderMode\":true", stdout);
	fputs("}\n", stdout);
}

static void free_ide_context(IdeContext *context) {
	if (context == NULL) return;
	g_free(context->file_name);
	g_free(context->contents);
	g_free(context);
}

static void print_selection(const gchar *selected, const gchar *reason,
		guint pid) {
	fputs("{\"afterText\":\"\",\"beforeText\":\"\",\"contents\":\"\","
		"\"selectedText\":", stdout);
	print_json_string(selected == NULL ? "" : selected);
	print_unavailable_reason(reason, pid);
	fputs("}\n", stdout);
}

/*
 * Toolkits may answer for selection 0 even when there is none; Chromium
 * returns 0..0, which would move the caret to the start of the field.
 */
static AtspiRange *read_selection(AtspiText *text) {
	GError *error = NULL;
	gint selections = atspi_text_get_n_selections(text, &error);
	if (error != NULL || selections <= 0) {
		clear_error(&error);
		return NULL;
	}
	AtspiRange *selection = atspi_text_get_selection(text, 0, &error);
	if (error != NULL || selection == NULL ||
		selection->end_offset <= selection->start_offset) {
		clear_error(&error);
		g_free(selection);
		return NULL;
	}
	return selection;
}

typedef struct {
	GString *text;
	glong length;
	gunichar last;
	gint nodes;
	gboolean pending_break;
	gboolean failed;
} FlatText;

typedef struct {
	glong caret;
	glong selection_start;
	glong selection_end;
} FlatPositions;

static gboolean is_block_role(AtspiAccessible *accessible) {
	GError *error = NULL;
	AtspiRole role = atspi_accessible_get_role(accessible, &error);
	if (error != NULL) {
		clear_error(&error);
		return FALSE;
	}
	switch (role) {
		case ATSPI_ROLE_BLOCK_QUOTE:
		case ATSPI_ROLE_HEADING:
		case ATSPI_ROLE_LIST:
		case ATSPI_ROLE_LIST_ITEM:
		case ATSPI_ROLE_PANEL:
		case ATSPI_ROLE_PARAGRAPH:
		case ATSPI_ROLE_SECTION:
			return TRUE;
		default:
			return FALSE;
	}
}

static void flat_break(FlatText *flat) {
	flat->pending_break = FALSE;
	if (flat->length == 0 || flat->last == '\n') return;
	if (flat->length >= MAX_FLATTEN_CHARS) {
		flat->failed = TRUE;
		return;
	}
	g_string_append_c(flat->text, '\n');
	flat->length++;
	flat->last = '\n';
}

static void flat_append(FlatText *flat, gunichar character) {
	if (flat->pending_break && character != '\n') flat_break(flat);
	flat->pending_break = FALSE;
	if (flat->failed || flat->length >= MAX_FLATTEN_CHARS) {
		flat->failed = TRUE;
		return;
	}
	g_string_append_unichar(flat->text, character);
	flat->length++;
	flat->last = character;
}

static AtspiAccessible *embedded_object(AtspiHypertext *hypertext, gint offset) {
	if (hypertext == NULL) return NULL;
	GError *error = NULL;
	gint index = atspi_hypertext_get_link_index(hypertext, offset, &error);
	if (error != NULL || index < 0) {
		clear_error(&error);
		return NULL;
	}
	AtspiHyperlink *link = atspi_hypertext_get_link(hypertext, index, &error);
	if (error != NULL || link == NULL) {
		clear_error(&error);
		return NULL;
	}
	AtspiAccessible *object = atspi_hyperlink_get_object(link, 0, &error);
	g_object_unref(link);
	if (error != NULL) {
		clear_error(&error);
		if (object != NULL) g_object_unref(object);
		return NULL;
	}
	return object;
}

/*
 * Rich editors (contenteditable in Chromium and Firefox) expose each block as
 * a child, represented in the parent's text by U+FFFC. Replaces those
 * characters with the children's text and maps the caret and selection, which
 * the parent reports at the embedded character, to the child's position.
 */
static void flatten_text(FlatText *flat, AtspiAccessible *accessible,
		gint depth, FlatPositions *positions) {
	positions->caret = -1;
	positions->selection_start = -1;
	positions->selection_end = -1;
	if (flat->failed) return;
	if (++flat->nodes > MAX_FLATTEN_NODES || depth > MAX_FLATTEN_DEPTH) {
		flat->failed = TRUE;
		return;
	}
	AtspiText *text = atspi_accessible_get_text_iface(accessible);
	if (text == NULL) return;

	GError *error = NULL;
	gint count = atspi_text_get_character_count(text, &error);
	if (error != NULL || count < 0 || flat->length + count > MAX_FLATTEN_CHARS) {
		clear_error(&error);
		g_object_unref(text);
		flat->failed = TRUE;
		return;
	}
	gint caret = atspi_text_get_caret_offset(text, &error);
	if (error != NULL) {
		clear_error(&error);
		caret = -1;
	}
	AtspiRange *selection = read_selection(text);
	gint selection_start = selection == NULL ? -1 : selection->start_offset;
	gint selection_end = selection == NULL ? -1 : selection->end_offset;
	g_free(selection);
	gchar *value = read_text(text, 0, count, &error);
	g_object_unref(text);
	if (value == NULL) {
		clear_error(&error);
		flat->failed = TRUE;
		return;
	}

	AtspiHypertext *hypertext = atspi_accessible_get_hypertext_iface(accessible);
	const gchar *cursor = value;
	for (gint index = 0; index <= count && !flat->failed; index++) {
		// Text after a block starts on a new line, so positions there do too.
		if (flat->pending_break && index < count && *cursor != '\0' &&
				g_utf8_get_char(cursor) != '\n')
			flat_break(flat);
		if (caret == index && positions->caret < 0)
			positions->caret = flat->length;
		if (selection_start == index && positions->selection_start < 0)
			positions->selection_start = flat->length;
		if (selection_end == index && positions->selection_end < 0)
			positions->selection_end = flat->length;
		if (index == count || *cursor == '\0') break;

		gunichar character = g_utf8_get_char(cursor);
		cursor = g_utf8_next_char(cursor);
		if (character != EMBEDDED_OBJECT_CHARACTER) {
			flat_append(flat, character);
			continue;
		}
		AtspiAccessible *child = embedded_object(hypertext, index);
		if (child == NULL) continue;
		if (is_sensitive_field(child)) {
			g_object_unref(child);
			flat->failed = TRUE;
			break;
		}
		gboolean block = is_block_role(child);
		if (block) flat_break(flat);
		glong child_start = flat->length;
		FlatPositions inner;
		flatten_text(flat, child, depth + 1, &inner);
		g_object_unref(child);
		if (block) flat->pending_break = TRUE;
		// Firefox may not know the parent's caret yet while the child does.
		if ((caret == index || caret == index + 1 ||
				(caret < 0 && positions->caret < 0)) && inner.caret >= 0)
			positions->caret = inner.caret;
		else if (caret == index)
			positions->caret = child_start;
		if (selection_start == index && inner.selection_start >= 0)
			positions->selection_start = inner.selection_start;
		else if (selection_start == index)
			positions->selection_start = child_start;
		if (selection_end == index + 1 && inner.selection_end >= 0)
			positions->selection_end = inner.selection_end;
	}
	if (hypertext != NULL) g_object_unref(hypertext);
	g_free(value);
}

static gchar *utf8_substring(const gchar *value, glong start, glong end) {
	const gchar *from = g_utf8_offset_to_pointer(value, start);
	const gchar *to = g_utf8_offset_to_pointer(value, end);
	return g_strndup(from, to - from);
}

static TextData *read_flattened_context(AtspiText *text, gboolean selection_only) {
	FlatText flat = {.text = g_string_new(NULL)};
	FlatPositions positions;
	flatten_text(&flat, ATSPI_ACCESSIBLE(text), 0, &positions);
	gboolean has_selection = positions.selection_start >= 0 &&
		positions.selection_end > positions.selection_start;
	gchar *value = g_string_free(flat.text, FALSE);
	// Polish replaces the whole selection. Never return only a prefix of it.
	if (flat.failed || (!has_selection && positions.caret < 0) ||
		(has_selection &&
			positions.selection_end - positions.selection_start > MAX_SELECTION_CHARS)) {
		g_free(value);
		return NULL;
	}

	TextData *data = g_new0(TextData, 1);
	data->selected = has_selection ? utf8_substring(value,
		positions.selection_start, positions.selection_end) : g_strdup("");
	if (selection_only) {
		data->contents = g_strdup("");
		data->before = g_strdup("");
		data->after = g_strdup("");
		g_free(value);
		return data;
	}
	glong before_end = has_selection ? positions.selection_start : positions.caret;
	glong after_start = has_selection ? positions.selection_end : positions.caret;
	data->before = utf8_substring(value,
		MAX(0, before_end - MAX_CONTEXT_CHARS), before_end);
	data->after = utf8_substring(value, after_start,
		MIN(flat.length, after_start + MAX_CONTEXT_CHARS));
	data->contents = utf8_substring(value,
		MAX(0, flat.length - MAX_CONTEXT_CHARS), flat.length);
	g_free(value);
	return data;
}

static gboolean has_embedded_objects(AtspiText *text) {
	AtspiHypertext *hypertext =
		atspi_accessible_get_hypertext_iface(ATSPI_ACCESSIBLE(text));
	if (hypertext == NULL) return FALSE;
	GError *error = NULL;
	gint links = atspi_hypertext_get_n_links(hypertext, &error);
	g_object_unref(hypertext);
	clear_error(&error);
	return links > 0;
}

/*
 * Firefox loads a field's text into its accessibility cache on the first
 * request from a client and answers that request as an empty field without a
 * caret. A real empty field still reports caret 0.
 */
static void wait_for_text(AtspiText *text) {
	for (gint attempt = 0; attempt < TEXT_RETRY_ATTEMPTS; attempt++) {
		GError *error = NULL;
		gint count = atspi_text_get_character_count(text, &error);
		gint caret = error == NULL ? atspi_text_get_caret_offset(text, &error) : 0;
		gboolean pending = error == NULL && count == 0 && caret < 0;
		clear_error(&error);
		if (!pending) return;
		g_usleep(TEXT_RETRY_DELAY_MS * 1000);
	}
}

static TextData *read_context(AtspiText *text, gboolean selection_only) {
	wait_for_text(text);
	if (has_embedded_objects(text))
		return read_flattened_context(text, selection_only);
	GError *error = NULL;
	gint count = atspi_text_get_character_count(text, &error);
	if (error != NULL || count < 0) {
		clear_error(&error);
		return NULL;
	}
	AtspiRange *selection = read_selection(text);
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

static gboolean is_ide_application(AtspiAccessible *application) {
	GError *error = NULL;
	gchar *name = atspi_accessible_get_name(application, &error);
	if (error != NULL || name == NULL ||
		strnlen(name, MAX_IDE_APPLICATION_NAME_BYTES) >= MAX_IDE_APPLICATION_NAME_BYTES) {
		clear_error(&error);
		g_free(name);
		return FALSE;
	}
	gchar *normalized = g_ascii_strdown(name, -1);
	g_strstrip(normalized);
	static const gchar *const supported_names[] = {
		"code", "code - insiders", "code - oss", "codium", "com.todesktop.230313mzl4w4u92",
		"cursor", "vscodium",
	};
	gboolean supported = FALSE;
	for (guint index = 0; index < G_N_ELEMENTS(supported_names); index++) {
		if (g_strcmp0(normalized, supported_names[index]) == 0) {
			supported = TRUE;
			break;
		}
	}
	g_free(normalized);
	g_free(name);
	return supported;
}

static int print_active_ide_context(int argc, char **argv) {
	gulong requested_pid_value = 0;
	gulong requested_window = 0;
	if (argc >= 3 && argv[2][0] != '\0' &&
		!parse_unsigned_argument(argv[2], G_MAXUINT, &requested_pid_value)) {
		print_ide_context(NULL);
		return 0;
	}
	if (argc >= 4 && argv[3][0] != '\0' &&
		!parse_unsigned_argument(argv[3], G_MAXULONG, &requested_window)) {
		print_ide_context(NULL);
		return 0;
	}
	guint requested_pid = (guint)requested_pid_value;
	guint pid = requested_pid;
	if (requested_window != 0) {
		if ((gulong)active_x11_window() != requested_window) {
			print_ide_context(NULL);
			return 0;
		}
		guint current_pid = focused_x11_pid();
		if (current_pid == 0 || (requested_pid != 0 && current_pid != requested_pid)) {
			print_ide_context(NULL);
			return 0;
		}
		pid = current_pid;
	} else if (pid == 0) {
		pid = focused_pid();
	}
	if (pid == 0) {
		print_ide_context(NULL);
		return 0;
	}

	atspi_set_timeout(CALL_TIMEOUT_MS, CALL_TIMEOUT_MS);
	if (atspi_init() != 0) {
		print_ide_context(NULL);
		return 0;
	}
	AtspiAccessible *desktop = atspi_get_desktop(0);
	AtspiAccessible *application = desktop == NULL ? NULL : find_application(desktop, pid);
	if (desktop != NULL) g_object_unref(desktop);
	if (application == NULL || !is_ide_application(application)) {
		if (application != NULL) g_object_unref(application);
		atspi_exit();
		print_ide_context(NULL);
		return 0;
	}
	AtspiAccessible *window = find_active_window(application);
	IdeContext *context = window == NULL ? NULL : read_ide_context(window);
	if (window != NULL) g_object_unref(window);
	gboolean same_focus = requested_window != 0
		? (gulong)active_x11_window() == requested_window && focused_x11_pid() == pid
		: requested_pid != 0 || active_x11_pid() == pid;
	print_ide_context(same_focus ? context : NULL);
	free_ide_context(context);
	g_object_unref(application);
	atspi_exit();
	return 0;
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

	atspi_set_timeout(CALL_TIMEOUT_MS, CALL_TIMEOUT_MS);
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

static gchar *read_observer_paste_text(void) {
	gchar line[MAX_OBSERVED_PASTE_BASE64_BYTES + 1];
	gsize length = 0;
	gboolean complete = FALSE;
	gint64 deadline = g_get_monotonic_time() +
		EDIT_OBSERVATION_INPUT_TIMEOUT_MS * 1000;
	while (!complete) {
		gint64 remaining = deadline - g_get_monotonic_time();
		if (remaining <= 0) return NULL;
		struct pollfd input = { .fd = STDIN_FILENO, .events = POLLIN };
		gint timeout = (gint)((remaining + 999) / 1000);
		gint ready = poll(&input, 1, timeout);
		if (ready < 0) {
			if (errno == EINTR) continue;
			return NULL;
		}
		if (ready == 0 || (input.revents & (POLLERR | POLLNVAL)) != 0)
			return NULL;
		if ((input.revents & (POLLIN | POLLHUP)) == 0) continue;

		gchar buffer[4096];
		gsize remaining_bytes = MAX_OBSERVED_PASTE_BASE64_BYTES - length;
		gsize read_size = MIN(sizeof(buffer), remaining_bytes + 1);
		ssize_t count = read(STDIN_FILENO, buffer, read_size);
		if (count < 0) {
			if (errno == EINTR || errno == EAGAIN) continue;
			return NULL;
		}
		if (count == 0) return NULL;
		for (ssize_t index = 0; index < count; index++) {
			if (buffer[index] == '\n') {
				complete = TRUE;
				break;
			}
			if (length == MAX_OBSERVED_PASTE_BASE64_BYTES) return NULL;
			line[length++] = buffer[index];
		}
	}
	if (length > 0 && line[length - 1] == '\r') length--;
	if (length == 0) return NULL;
	line[length] = '\0';
	gsize decoded_length = 0;
	guchar *decoded = g_base64_decode(line, &decoded_length);
	if (decoded == NULL || decoded_length == 0 ||
		decoded_length > MAX_OBSERVED_PASTE_BYTES ||
		!g_utf8_validate((const gchar *)decoded, decoded_length, NULL)) {
		g_free(decoded);
		return NULL;
	}
	gchar *text = g_strndup((const gchar *)decoded, decoded_length);
	g_free(decoded);
	glong characters = g_utf8_strlen(text, -1);
	if (characters <= 0 || characters > MAX_OBSERVED_PASTE_CHARS) {
		g_free(text);
		return NULL;
	}
	return text;
}

static gboolean same_accessible(AtspiAccessible *left,
		AtspiAccessible *right) {
	if (left == NULL || right == NULL || !ATSPI_IS_OBJECT(left) ||
		!ATSPI_IS_OBJECT(right)) return FALSE;
	const gchar *left_path = ATSPI_OBJECT(left)->path;
	const gchar *right_path = ATSPI_OBJECT(right)->path;
	return left_path != NULL && right_path != NULL &&
		g_strcmp0(left_path, right_path) == 0;
}

static gboolean observation_target_focused(EditObservation *observation) {
	AtspiStateSet *states = atspi_accessible_get_state_set(observation->field);
	if (states == NULL) return FALSE;
	gboolean focused = state_contains(states, ATSPI_STATE_FOCUSED) &&
		state_contains(states, ATSPI_STATE_EDITABLE);
	g_object_unref(states);
	guint active_pid = observation->window_id != 0
		? focused_x11_pid() : focused_pid();
	if (!focused || active_pid != observation->pid) return FALSE;
	if (observation->window_id != 0 &&
		(gulong)active_x11_window() != observation->window_id) return FALSE;
	return TRUE;
}

/*
 * Browsers keep the trailing and repeated spaces of a contenteditable as
 * U+00A0, so a rich editor can report a pasted space as a no-break space.
 */
static gchar *plain_spaces(const gchar *text) {
	GString *plain = g_string_sized_new(strlen(text));
	for (const gchar *cursor = text; *cursor != '\0';
			cursor = g_utf8_next_char(cursor)) {
		gunichar character = g_utf8_get_char(cursor);
		g_string_append_unichar(plain, character == 0x00A0 ? ' ' : character);
	}
	return g_string_free(plain, FALSE);
}

static gboolean same_plain_text(const gchar *left, const gchar *right) {
	gchar *plain_left = plain_spaces(left);
	gchar *plain_right = plain_spaces(right);
	gboolean same = g_strcmp0(plain_left, plain_right) == 0;
	g_free(plain_left);
	g_free(plain_right);
	return same;
}

/* Returns the span with plain spaces, as the app pasted it. */
static gchar *read_observed_span(EditObservation *observation) {
	if (is_sensitive_field(observation->field)) return NULL;
	GError *error = NULL;
	gint count = atspi_text_get_character_count(observation->text, &error);
	if (error != NULL || count < 0 || observation->span_start < 0 ||
		observation->span_end < observation->span_start ||
		observation->span_end > count) {
		clear_error(&error);
		return NULL;
	}
	gchar *value = atspi_text_get_text(observation->text,
		observation->span_start, observation->span_end, &error);
	if (error != NULL) {
		clear_error(&error);
		g_free(value);
		return NULL;
	}
	if (value == NULL || !g_utf8_validate(value, -1, NULL) ||
		g_utf8_strlen(value, -1) > MAX_OBSERVED_PASTE_CHARS) {
		g_free(value);
		return NULL;
	}
	gchar *plain = plain_spaces(value);
	g_free(value);
	return plain;
}

static gint event_text_length(AtspiEvent *event);

static gboolean inserted_text_matches(EditObservation *observation,
		AtspiEvent *event) {
	if (event->detail1 != observation->insertion_start ||
		event_text_length(event) !=
			g_utf8_strlen(observation->pasted_text, -1)) return FALSE;
	if (G_VALUE_HOLDS_STRING(&event->any_data)) {
		const gchar *inserted = g_value_get_string(&event->any_data);
		if (inserted != NULL)
			return g_utf8_validate(inserted, -1, NULL) &&
				same_plain_text(inserted, observation->pasted_text);
	}
	gint original_start = observation->span_start;
	gint original_end = observation->span_end;
	observation->span_start = observation->insertion_start;
	observation->span_end = observation->insertion_start + event->detail2;
	gchar *current = read_observed_span(observation);
	observation->span_start = original_start;
	observation->span_end = original_end;
	gboolean matches = current != NULL &&
		same_plain_text(current, observation->pasted_text);
	g_free(current);
	return matches;
}

static gint event_text_length(AtspiEvent *event) {
	if (G_VALUE_HOLDS_STRING(&event->any_data)) {
		const gchar *text = g_value_get_string(&event->any_data);
		if (text != NULL && *text != '\0' && g_utf8_validate(text, -1, NULL)) {
			glong characters = g_utf8_strlen(text, -1);
			if (characters > 0 && characters <= G_MAXINT)
				return (gint)characters;
		}
	}
	return event->detail2;
}

/* Reports why the observer learns nothing, without the field's text. */
static void print_observation_status(const gchar *type, const gchar *reason,
		guint pid) {
	fputs("{\"type\":", stdout);
	print_json_string(type);
	fputs(",\"reason\":", stdout);
	print_json_string(reason);
	if (pid != 0) printf(",\"processId\":%u", pid);
	fputs("}\n", stdout);
	fflush(stdout);
}

/*
 * Rich editors (contenteditable) show each block as U+FFFC in the focused
 * field's text, and Chromium reports pastes and typing on the block that holds
 * the caret, not on the field. Follows the caret down to that block and
 * returns the caret there, or -1. Like flatten_text, a block that does not
 * know its caret (Chromium's empty paragraph) has it at its start.
 */
static gint follow_caret_into_block(AtspiAccessible **accessible,
		AtspiText **text) {
	GError *error = NULL;
	gint caret = atspi_text_get_caret_offset(*text, &error);
	if (error != NULL) {
		clear_error(&error);
		return -1;
	}
	for (gint depth = 0; depth < MAX_FLATTEN_DEPTH && caret >= 0; depth++) {
		AtspiHypertext *hypertext = atspi_accessible_get_hypertext_iface(*accessible);
		AtspiAccessible *block = embedded_object(hypertext, caret);
		if (hypertext != NULL) g_object_unref(hypertext);
		if (block == NULL) break;
		AtspiText *block_text = atspi_accessible_get_text_iface(block);
		if (block_text == NULL) {
			g_object_unref(block);
			break;
		}
		g_object_unref(*text);
		g_object_unref(*accessible);
		*accessible = block;
		*text = block_text;
		caret = atspi_text_get_caret_offset(block_text, &error);
		if (error != NULL || caret < 0) {
			clear_error(&error);
			caret = 0;
		}
	}
	return caret;
}

static gboolean finish_edit_observation(EditObservation *observation,
		gboolean emit_update) {
	if (observation->finished) return G_SOURCE_REMOVE;
	if (emit_update && observation->armed && !observation->paste_observed)
		print_observation_status("finished", "paste-not-observed",
			observation->pid);
	else if (emit_update && observation->armed && observation->changed &&
		observation->replacement_ambiguous)
		print_observation_status("finished", "ambiguous-edit",
			observation->pid);
	if (emit_update && observation->armed && observation->paste_observed &&
		observation->changed && !observation->replacement_ambiguous) {
		gchar *edited_text = read_observed_span(observation);
		if (edited_text != NULL && *edited_text != '\0' &&
			!same_plain_text(edited_text, observation->pasted_text)) {
			fputs("{\"type\":\"update\",\"pastedText\":", stdout);
			print_json_string(observation->pasted_text);
			fputs(",\"editedText\":", stdout);
			print_json_string(edited_text);
			fputs("}\n", stdout);
			fflush(stdout);
		}
		g_free(edited_text);
	}
	observation->finished = TRUE;
	if (observation->loop != NULL) g_main_loop_quit(observation->loop);
	return G_SOURCE_REMOVE;
}

static void edit_text_changed(AtspiEvent *event, void *user_data) {
	EditObservation *observation = user_data;
	if (observation->finished || !same_accessible(event->source,
			observation->target) || event->type == NULL) return;
	gboolean inserted = g_str_has_suffix(event->type, ":insert");
	gboolean deleted = g_str_has_suffix(event->type, ":delete");
	if ((!inserted && !deleted) || event->detail1 < 0 || event->detail2 < 0 ||
		(event->detail2 == 0 && event_text_length(event) <= 0))
		return;

	if (!observation->paste_observed) {
		if (observation->paste_listening && inserted &&
			inserted_text_matches(observation, event)) {
			observation->paste_observed = TRUE;
			observation->span_start = observation->insertion_start;
			observation->span_end = observation->insertion_start +
				event_text_length(event);
		}
		return;
	}
	gint start = observation->span_start;
	gint end = observation->span_end;
	gint offset = event->detail1;
	/* Read event text only when needed to track the pasted span. */
	if (inserted) {
		if (offset < start) {
			gint length = event_text_length(event);
			if (length <= 0) return;
			if (observation->replacement_pending &&
				observation->replacement_started)
				observation->replacement_ambiguous = TRUE;
			observation->span_start += length;
			observation->span_end += length;
			if (observation->replacement_pending &&
				offset <= observation->replacement_offset)
				observation->replacement_offset += length;
		} else if (offset < end) {
			gint length = event_text_length(event);
			if (length <= 0) return;
			if (observation->replacement_pending &&
				observation->replacement_started)
				observation->replacement_ambiguous = TRUE;
			observation->span_end += length;
			observation->changed = TRUE;
			observation->replacement_pending = FALSE;
			observation->replacement_started = FALSE;
		} else if (observation->replacement_pending &&
			offset == observation->replacement_offset) {
			gint length = event_text_length(event);
			if (length <= 0) return;
			/* AT-SPI has no transaction marker: endpoint inserts continue through spaces. */
			observation->span_end += length;
			observation->replacement_offset += length;
			observation->replacement_started = TRUE;
			observation->changed = TRUE;
		} else {
			if (observation->replacement_pending &&
				observation->replacement_started)
				observation->replacement_ambiguous = TRUE;
			observation->replacement_pending = FALSE;
			observation->replacement_started = FALSE;
		}
	} else {
		/* Text after the pasted span can belong to a later dictation. */
		if (offset >= end) {
			if (observation->replacement_pending &&
				observation->replacement_started)
				observation->replacement_ambiguous = TRUE;
			observation->replacement_pending = FALSE;
			observation->replacement_started = FALSE;
			return;
		}
		gint length = event_text_length(event);
		if (length <= 0) return;
		gint deleted_end = offset + length;
		if (deleted_end <= start) {
			observation->span_start -= length;
			observation->span_end -= length;
			if (observation->replacement_pending &&
				deleted_end <= observation->replacement_offset)
				observation->replacement_offset -= length;
		} else if (offset < end) {
			observation->span_start = offset < start ? offset : start;
			observation->span_end = MAX(observation->span_start, end - length);
			observation->changed = TRUE;
			observation->replacement_offset = offset;
			observation->replacement_pending = TRUE;
			observation->replacement_started = FALSE;
		} else {
			observation->replacement_pending = FALSE;
			observation->replacement_started = FALSE;
		}
	}
	if (observation->changed) observation->last_change = g_get_monotonic_time();
}

static gboolean edit_observation_input(GIOChannel *channel,
		GIOCondition condition, gpointer user_data) {
	EditObservation *observation = user_data;
	if ((condition & (G_IO_HUP | G_IO_ERR)) != 0)
		return finish_edit_observation(observation, FALSE);
	gchar *line = NULL;
	gsize length = 0;
	GError *error = NULL;
	GIOStatus status = g_io_channel_read_line(channel, &line, &length, NULL, &error);
	if (error != NULL) clear_error(&error);
	if (status == G_IO_STATUS_EOF || status == G_IO_STATUS_ERROR) {
		g_free(line);
		return finish_edit_observation(observation, FALSE);
	}
	if (status == G_IO_STATUS_NORMAL && line != NULL) {
		g_strchomp(line);
		if (g_strcmp0(line, "arm") == 0) {
			observation->armed = TRUE;
			observation->arm_deadline = g_get_monotonic_time() + G_USEC_PER_SEC;
		} else if (g_strcmp0(line, "begin") == 0) {
			observation->paste_listening = TRUE;
		} else if (g_strcmp0(line, "finish") == 0) {
			g_free(line);
			return finish_edit_observation(observation, TRUE);
		} else if (g_strcmp0(line, "cancel") == 0) {
			g_free(line);
			return finish_edit_observation(observation, FALSE);
		}
	}
	g_free(line);
	return G_SOURCE_CONTINUE;
}

static gboolean edit_observation_tick(gpointer user_data) {
	EditObservation *observation = user_data;
	if (observation->finished) return G_SOURCE_REMOVE;
	gint64 now = g_get_monotonic_time();
	if (now >= observation->deadline)
		return finish_edit_observation(observation, TRUE);
	if (observation->armed && !observation->paste_observed &&
		observation->arm_deadline != 0 && now >= observation->arm_deadline)
		return finish_edit_observation(observation, TRUE);
	if (!observation_target_focused(observation))
		return finish_edit_observation(observation, TRUE);
	if (observation->armed && observation->changed &&
		(now - observation->last_change) >= EDIT_OBSERVATION_IDLE_MS * 1000)
		return finish_edit_observation(observation, TRUE);
	return G_SOURCE_CONTINUE;
}

static int observe_edited_text(int argc, char **argv) {
	gulong pid_value = 0;
	gulong window_id = 0;
	if (argc < 4) return 2;
	if (g_strcmp0(argv[2], "0") != 0 &&
		!parse_unsigned_argument(argv[2], G_MAXUINT, &pid_value)) return 2;
	if (argc >= 4 && argv[3][0] != '\0' &&
		!parse_unsigned_argument(argv[3], G_MAXULONG, &window_id)) return 2;
	if (pid_value == 0 && window_id == 0) return 2;
	if (pid_value == 0) {
		Display *display = XOpenDisplay(NULL);
		if (display != NULL) {
			pid_value = window_pid(display, (Window)window_id);
			XCloseDisplay(display);
		}
		if (pid_value == 0) return 0;
	}
	if (window_id == 0) g_setenv("WISPR_FLOW_FOCUSED_PID", argv[2], TRUE);
	gchar *pasted_text = read_observer_paste_text();
	if (pasted_text == NULL) return 2;
	EditObservation observation = {
		.pid = (guint)pid_value,
		.window_id = window_id,
		.pasted_text = pasted_text,
		.deadline = g_get_monotonic_time() + EDIT_OBSERVATION_TIMEOUT_MS * 1000,
	};
	if (window_id != 0 && (gulong)active_x11_window() != window_id) {
		g_free(pasted_text);
		return 0;
	}
	atspi_set_timeout(CALL_TIMEOUT_MS, CALL_TIMEOUT_MS);
	if (atspi_init() != 0) {
		print_observation_status("unavailable", "bus", observation.pid);
		g_free(pasted_text);
		return 0;
	}
	AtspiAccessible *desktop = atspi_get_desktop(0);
	observation.application = desktop == NULL ? NULL :
		find_application(desktop, observation.pid);
	if (desktop != NULL) g_object_unref(desktop);
	if (observation.application == NULL) {
		print_observation_status("unavailable", unavailable_reason(NULL),
			observation.pid);
		atspi_exit();
		g_free(pasted_text);
		return 0;
	}
	gboolean password_focused = FALSE;
	observation.text = find_focused_text(observation.application, TRUE, FALSE,
		&password_focused, &observation.field);
	GError *error = NULL;
	if (observation.text == NULL && !password_focused) {
		const gchar *reason = unavailable_reason(observation.application);
		if (reason != NULL)
			print_observation_status("unavailable", reason, observation.pid);
	}
	if (observation.text == NULL || observation.field == NULL ||
		password_focused || !observation_target_focused(&observation)) {
		if (observation.text != NULL) g_object_unref(observation.text);
		if (observation.field != NULL) g_object_unref(observation.field);
		g_object_unref(observation.application);
		atspi_exit();
		g_free(pasted_text);
		return 0;
	}
	observation.target = g_object_ref(observation.field);
	gint caret = follow_caret_into_block(&observation.target, &observation.text);
	if (ATSPI_OBJECT(observation.target)->path == NULL) {
		g_object_unref(observation.text);
		g_object_unref(observation.target);
		g_object_unref(observation.field);
		g_object_unref(observation.application);
		atspi_exit();
		g_free(pasted_text);
		return 0;
	}
	gint selection_count = atspi_text_get_n_selections(observation.text, &error);
	AtspiRange *selection = NULL;
	if (error == NULL && selection_count > 0)
		selection = atspi_text_get_selection(observation.text, 0, &error);
	if (error != NULL) {
		clear_error(&error);
		if (selection != NULL) g_free(selection);
		selection = NULL;
	}
	if (selection != NULL) {
		observation.insertion_start = MAX(0, selection->start_offset);
		observation.selection_end = MAX(observation.insertion_start,
			selection->end_offset);
		g_free(selection);
	} else {
		observation.insertion_start = caret;
		if (observation.insertion_start < 0) {
			g_object_unref(observation.text);
			g_object_unref(observation.target);
			g_object_unref(observation.field);
			g_object_unref(observation.application);
			atspi_exit();
			g_free(pasted_text);
			return 0;
		}
		observation.selection_end = observation.insertion_start;
	}
	gint original_count = atspi_text_get_character_count(observation.text, &error);
	if (error != NULL || observation.selection_end > original_count) {
		clear_error(&error);
		g_object_unref(observation.text);
		g_object_unref(observation.target);
		g_object_unref(observation.field);
		g_object_unref(observation.application);
		atspi_exit();
		g_free(pasted_text);
		return 0;
	}
	observation.listener = atspi_event_listener_new(edit_text_changed,
		&observation, NULL);
	if (observation.listener == NULL ||
		!atspi_event_listener_register_with_app(observation.listener,
			"object:text-changed:insert", NULL, observation.application, &error) ||
		!atspi_event_listener_register_with_app(observation.listener,
			"object:text-changed:delete", NULL, observation.application, &error)) {
		clear_error(&error);
		if (observation.listener != NULL) g_object_unref(observation.listener);
		g_object_unref(observation.text);
		g_object_unref(observation.target);
		g_object_unref(observation.field);
		g_object_unref(observation.application);
		atspi_exit();
		g_free(pasted_text);
		return 0;
	}
	observation.loop = g_main_loop_new(NULL, FALSE);
	GIOChannel *input = g_io_channel_unix_new(STDIN_FILENO);
	g_io_channel_set_encoding(input, NULL, NULL);
	g_io_add_watch(input, G_IO_IN | G_IO_HUP | G_IO_ERR,
		edit_observation_input, &observation);
	g_timeout_add(100, edit_observation_tick, &observation);
	fputs("{\"type\":\"ready\"}\n", stdout);
	fflush(stdout);
	g_main_loop_run(observation.loop);
	g_io_channel_unref(input);
	g_main_loop_unref(observation.loop);
	atspi_event_listener_deregister(observation.listener,
		"object:text-changed:insert", NULL);
	atspi_event_listener_deregister(observation.listener,
		"object:text-changed:delete", NULL);
	g_object_unref(observation.listener);
	g_object_unref(observation.text);
	g_object_unref(observation.target);
	g_object_unref(observation.field);
	g_object_unref(observation.application);
	atspi_exit();
	g_free(pasted_text);
	return 0;
}

int main(int argc, char **argv) {
	if (argc >= 2 && strcmp(argv[1], "url") == 0)
		return print_active_url(argc, argv);
	if (argc >= 2 && strcmp(argv[1], "ide") == 0)
		return print_active_ide_context(argc, argv);
	if (argc >= 2 && strcmp(argv[1], "observe") == 0)
		return observe_edited_text(argc, argv);
	if (argc < 2 || (strcmp(argv[1], "context") != 0 &&
		strcmp(argv[1], "selection") != 0)) {
		print_context(FALSE, NULL, NULL, 0);
		return 0;
	}
	const gboolean selection_only = strcmp(argv[1], "selection") == 0;
	if (argc >= 3) g_setenv("WISPR_FLOW_FOCUSED_PID", argv[2], TRUE);
	guint pid = focused_pid();
	if (pid == 0) {
		if (selection_only) print_selection("", NULL, 0);
		else print_context(FALSE, NULL, NULL, 0);
		return 0;
	}

	/*
	 * A new client first downloads the application's whole cached tree
	 * (GetItems). In long Chromium pages that reply delays the next calls past
	 * the timeout; these lookups make only a few calls and need no cache.
	 */
	g_setenv("ATSPI_NO_CACHE", "1", TRUE);
	atspi_set_timeout(CALL_TIMEOUT_MS, CALL_TIMEOUT_MS);
	if (atspi_init() != 0) {
		if (selection_only) print_selection("", "bus", pid);
		else print_context(FALSE, NULL, "bus", pid);
		return 0;
	}
	AtspiAccessible *desktop = atspi_get_desktop(0);
	AtspiAccessible *application = desktop == NULL ? NULL : find_application(desktop, pid);
	if (desktop != NULL) g_object_unref(desktop);
	if (application == NULL) {
		atspi_exit();
		if (selection_only) print_selection("", unavailable_reason(NULL), pid);
		else print_context(FALSE, NULL, unavailable_reason(NULL), pid);
		return 0;
	}

	gboolean password_focused = FALSE;
	AtspiText *text = find_focused_text(application, !selection_only,
		selection_only, &password_focused, NULL);
	TextData *data = text == NULL || password_focused ? NULL : read_context(text, selection_only);
	if (text != NULL) g_object_unref(text);
	const gchar *reason = text == NULL && !password_focused
		? unavailable_reason(application) : NULL;
	gboolean same_application = focused_pid() == pid;
	if (selection_only) print_selection(
		same_application && data != NULL ? data->selected : "", reason, pid);
	else print_context(TRUE, same_application ? data : NULL, reason, pid);
	free_text_data(data);
	g_object_unref(application);
	atspi_exit();
	return 0;
}
