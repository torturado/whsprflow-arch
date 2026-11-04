/*
 * Owns the Wayland clipboard with the text read from stdin, through the
 * compositor's data-control protocol, and prints "sent" each time an app
 * reads it. A paste that reaches its target reads the clipboard; one whose
 * shortcut is ignored does not. Prints "ready" once the selection is set and
 * exits when another client takes the clipboard.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>
#include "ext-data-control-v1-client-protocol.h"

static const char *const mime_types[] = {
	"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "TEXT", "STRING",
};
static struct wl_seat *seat;
static struct ext_data_control_manager_v1 *manager;
static char *text;
static size_t text_length;
static int running = 1;

static void registry_global(void *data, struct wl_registry *registry,
		uint32_t name, const char *interface, uint32_t version) {
	(void)data; (void)version;
	if (!seat && strcmp(interface, wl_seat_interface.name) == 0)
		seat = wl_registry_bind(registry, name, &wl_seat_interface, 1);
	else if (strcmp(interface, ext_data_control_manager_v1_interface.name) == 0)
		manager = wl_registry_bind(registry, name,
			&ext_data_control_manager_v1_interface, 1);
}

static void registry_global_remove(void *data, struct wl_registry *registry,
		uint32_t name) {
	(void)data; (void)registry; (void)name;
}

static const struct wl_registry_listener registry_listener = {
	registry_global, registry_global_remove,
};

static void source_send(void *data, struct ext_data_control_source_v1 *source,
		const char *mime_type, int32_t fd) {
	(void)data; (void)source; (void)mime_type;
	/* A reader that stops reading must not block the clipboard owner. */
	pid_t child = fork();
	if (child == 0) {
		size_t written = 0;
		while (written < text_length) {
			ssize_t count = write(fd, text + written, text_length - written);
			if (count < 0 && errno == EINTR) continue;
			if (count <= 0) _exit(1);
			written += (size_t)count;
		}
		_exit(0);
	}
	close(fd);
	if (child > 0) {
		puts("sent");
		fflush(stdout);
	}
}

static void source_cancelled(void *data, struct ext_data_control_source_v1 *source) {
	(void)data; (void)source;
	running = 0;
}

static const struct ext_data_control_source_v1_listener source_listener = {
	source_send, source_cancelled,
};

static void offer_type(void *data, struct ext_data_control_offer_v1 *offer,
		const char *mime_type) {
	(void)data; (void)offer; (void)mime_type;
}

static const struct ext_data_control_offer_v1_listener offer_listener = {offer_type};

/* The device reports every selection as an offer; this owner never reads them. */
static void device_data_offer(void *data, struct ext_data_control_device_v1 *device,
		struct ext_data_control_offer_v1 *offer) {
	(void)data; (void)device;
	ext_data_control_offer_v1_add_listener(offer, &offer_listener, NULL);
}

static void device_selection(void *data, struct ext_data_control_device_v1 *device,
		struct ext_data_control_offer_v1 *offer) {
	(void)data; (void)device;
	if (offer) ext_data_control_offer_v1_destroy(offer);
}

static void device_finished(void *data, struct ext_data_control_device_v1 *device) {
	(void)data; (void)device;
	running = 0;
}

static const struct ext_data_control_device_v1_listener device_listener = {
	device_data_offer, device_selection, device_finished, device_selection,
};

static int read_input(void) {
	size_t capacity = 65536;
	text = malloc(capacity);
	if (!text) return 0;
	for (;;) {
		if (text_length == capacity) {
			char *larger = realloc(text, capacity *= 2);
			if (!larger) return 0;
			text = larger;
		}
		ssize_t count = read(STDIN_FILENO, text + text_length, capacity - text_length);
		if (count < 0 && errno == EINTR) continue;
		if (count < 0) return 0;
		if (count == 0) return 1;
		text_length += (size_t)count;
	}
}

int main(void) {
	signal(SIGPIPE, SIG_IGN);
	signal(SIGCHLD, SIG_IGN);
	if (!read_input()) {
		fprintf(stderr, "Wayland clipboard: could not read the text\n");
		return 1;
	}
	struct wl_display *display = wl_display_connect(NULL);
	if (!display) {
		fprintf(stderr, "Wayland clipboard: no Wayland display\n");
		return 1;
	}
	struct wl_registry *registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (!seat || !manager) {
		fprintf(stderr, "Wayland clipboard: the compositor lacks ext-data-control-v1\n");
		return 3;
	}

	struct ext_data_control_device_v1 *device =
		ext_data_control_manager_v1_get_data_device(manager, seat);
	ext_data_control_device_v1_add_listener(device, &device_listener, NULL);
	struct ext_data_control_source_v1 *source =
		ext_data_control_manager_v1_create_data_source(manager);
	for (size_t index = 0; index < sizeof mime_types / sizeof *mime_types; index++)
		ext_data_control_source_v1_offer(source, mime_types[index]);
	ext_data_control_source_v1_add_listener(source, &source_listener, NULL);
	ext_data_control_device_v1_set_selection(device, source);
	if (wl_display_roundtrip(display) < 0) return 1;
	puts("ready");
	fflush(stdout);

	while (running && wl_display_dispatch(display) != -1) {}
	return 0;
}
