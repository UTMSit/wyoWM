#ifndef INPUT_H
#define INPUT_H

#include <stdbool.h>
#include <pixman.h>
#include <stdint.h>
#include <wayland-server.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_compositor.h>
#include "pointer-constraints-unstable-v1-protocol.h"
#include "pointer-gestures-unstable-v1-protocol.h"
#include "idle-inhibit-unstable-v1-protocol.h"

struct Server;
struct View;
struct wlr_buffer;
struct wlr_seat;

/* Cursor theme types, ported in-tree from wlroots. */
typedef struct WyoXCursorImage {
    uint32_t width;
    uint32_t height;
    uint32_t hotspot_x;
    uint32_t hotspot_y;
    uint32_t delay;
    uint8_t *buffer;
} WyoXCursorImage;

typedef struct WyoXCursor {
    unsigned int image_count;
    WyoXCursorImage **images;
    char *name;
    uint32_t total_delay;
} WyoXCursor;

typedef struct WyoXCursorTheme {
    unsigned int cursor_count;
    WyoXCursor **cursors;
    char *name;
    int size;
} WyoXCursorTheme;

typedef struct WyoXCursorManagerTheme {
    float scale;
    WyoXCursorTheme *theme;
    struct wl_list link;
} WyoXCursorManagerTheme;

typedef struct WyoXCursorManager {
    char *name;
    uint32_t size;
    struct wl_list scaled_themes;

    /* Last cursor buffer handed to the cursor, keyed by name and scale. */
    char *cached_name;
    float cached_scale;
    struct wlr_buffer *cached_buffer;
    int32_t cached_hotspot_x, cached_hotspot_y;
} WyoXCursorManager;

typedef struct WyoRelativePointerManager {
    struct wl_global *global;
    struct wl_list relative_pointers;
    struct {
        struct wl_signal destroy;
        struct wl_signal new_relative_pointer;
    } events;
    void *data;
    struct wl_listener display_destroy_listener;
} WyoRelativePointerManager;

typedef struct WyoRelativePointer {
    struct wl_resource *resource;
    struct wl_resource *pointer_resource;
    struct wlr_seat *seat;
    struct wl_list link;
    struct {
        struct wl_signal destroy;
    } events;
    void *data;
    struct wl_listener seat_destroy;
    struct wl_listener pointer_destroy;
} WyoRelativePointer;

typedef struct Keyboard {
    struct Server *server;
    struct wlr_input_device *device;
    struct wlr_keyboard *wlr_keyboard;

    struct wl_listener key;
    struct wl_listener modifiers;
    struct wl_listener destroy;

    struct wl_list link;
} Keyboard;

void input_init(struct Server *server);
void input_destroy(struct Server *server);
void input_spawn_command(const char *command);
void input_reload_keymaps(struct Server *server);
void input_reload_cursor(struct Server *server);
void input_mark_cursor_output(struct Server *server);
void input_refocus_pointer(struct Server *server);
WyoXCursorManager *wyo_xcursor_manager_create(const char *name, uint32_t size);
void wyo_xcursor_manager_destroy(WyoXCursorManager *manager);
bool wyo_xcursor_manager_load(WyoXCursorManager *manager, float scale);
WyoXCursor *wyo_xcursor_manager_get_xcursor(WyoXCursorManager *manager, const char *name, float scale);
struct wlr_buffer *input_cursor_image_to_buffer(struct Server *server, WyoXCursorImage *image);
void input_set_cursor(struct Server *server, const char *name);
WyoRelativePointerManager *wyo_relative_pointer_manager_create(struct wl_display *display);
void wyo_relative_pointer_send_motion(WyoRelativePointerManager *manager,
    struct wlr_seat *seat, uint64_t time_usec, double dx, double dy,
    double dx_unaccel, double dy_unaccel);
#ifdef WYO_WS_DEBUG
void input_debug_click(struct Server *server, double x, double y, int button);
#endif

struct wlr_seat;

enum wyo_pointer_constraint_v1_type {
	WYO_POINTER_CONSTRAINT_V1_LOCKED,
	WYO_POINTER_CONSTRAINT_V1_CONFINED,
};

enum wyo_pointer_constraint_v1_state_field {
	WYO_POINTER_CONSTRAINT_V1_STATE_REGION = 1 << 0,
	WYO_POINTER_CONSTRAINT_V1_STATE_CURSOR_HINT = 1 << 1,
};

struct wyo_pointer_constraint_v1_state {
	uint32_t committed; // enum wyo_pointer_constraint_v1_state_field
	pixman_region32_t region;

	// only valid for locked_pointer
	struct {
		bool enabled;
		double x, y;
	} cursor_hint;
};

struct wyo_pointer_constraint_v1 {
	struct wyo_pointer_constraints_v1 *pointer_constraints;

	struct wl_resource *resource;
	struct wlr_surface *surface;
	struct wlr_seat *seat;
	enum zwp_pointer_constraints_v1_lifetime lifetime;
	enum wyo_pointer_constraint_v1_type type;
	pixman_region32_t region;

	struct wyo_pointer_constraint_v1_state current, pending;

	struct wl_list link; // wyo_pointer_constraints_v1.constraints

	struct {
		/**
		 * Emitted when a pointer constraint's region is updated.
		 */
		struct wl_signal set_region;
		struct wl_signal destroy;
	} events;

	void *data;


		struct wl_listener surface_destroy;
		struct wl_listener seat_destroy;

		struct wlr_surface_synced synced;

		bool destroying;
	};

struct wyo_pointer_constraints_v1 {
	struct wl_global *global;
	struct wl_list constraints; // wyo_pointer_constraint_v1.link

	struct {
		struct wl_signal destroy;
		struct wl_signal new_constraint; // struct wyo_pointer_constraint_v1
	} events;

	void *data;


		struct wl_listener display_destroy;
	};

struct wyo_pointer_constraints_v1 *wyo_pointer_constraints_v1_create(
	struct wl_display *display);

struct wyo_pointer_constraint_v1 *
	wyo_pointer_constraints_v1_constraint_for_surface(
	struct wyo_pointer_constraints_v1 *pointer_constraints,
	struct wlr_surface *surface, struct wlr_seat *seat);

void wyo_pointer_constraint_v1_send_activated(
	struct wyo_pointer_constraint_v1 *constraint);
/**
 * Deactivate the constraint. May destroy the constraint.
 */
void wyo_pointer_constraint_v1_send_deactivated(
	struct wyo_pointer_constraint_v1 *constraint);


struct wlr_surface;

struct wyo_pointer_gestures_v1 {
	struct wl_global *global;
	struct wl_list swipes; // wl_resource_get_link()
	struct wl_list pinches; // wl_resource_get_link()
	struct wl_list holds; // wl_resource_get_link()

	struct {
		struct wl_signal destroy;
	} events;

	void *data;


		struct wl_listener display_destroy;
	};

struct wyo_pointer_gestures_v1 *wyo_pointer_gestures_v1_create(
	struct wl_display *display);

void wyo_pointer_gestures_v1_send_swipe_begin(
	struct wyo_pointer_gestures_v1 *gestures,
	struct wlr_seat *seat,
	uint32_t time_msec,
	uint32_t fingers);
void wyo_pointer_gestures_v1_send_swipe_update(
	struct wyo_pointer_gestures_v1 *gestures,
	struct wlr_seat *seat,
	uint32_t time_msec,
	double dx,
	double dy);
void wyo_pointer_gestures_v1_send_swipe_end(
	struct wyo_pointer_gestures_v1 *gestures,
	struct wlr_seat *seat,
	uint32_t time_msec,
	bool cancelled);

void wyo_pointer_gestures_v1_send_pinch_begin(
	struct wyo_pointer_gestures_v1 *gestures,
	struct wlr_seat *seat,
	uint32_t time_msec,
	uint32_t fingers);
void wyo_pointer_gestures_v1_send_pinch_update(
	struct wyo_pointer_gestures_v1 *gestures,
	struct wlr_seat *seat,
	uint32_t time_msec,
	double dx,
	double dy,
	double scale,
	double rotation);
void wyo_pointer_gestures_v1_send_pinch_end(
	struct wyo_pointer_gestures_v1 *gestures,
	struct wlr_seat *seat,
	uint32_t time_msec,
	bool cancelled);

void wyo_pointer_gestures_v1_send_hold_begin(
	struct wyo_pointer_gestures_v1 *gestures,
	struct wlr_seat *seat,
	uint32_t time_msec,
	uint32_t fingers);
void wyo_pointer_gestures_v1_send_hold_end(
	struct wyo_pointer_gestures_v1 *gestures,
	struct wlr_seat *seat,
	uint32_t time_msec,
	bool cancelled);


/* This interface permits clients to inhibit the idle behavior such as
 * screenblanking, locking, and screensaving.
 *
 * This allows clients to ensure they stay visible instead of being hidden by
 * power-saving.
 *
 * Inhibitors are created for surfaces. They should only be in effect, while
 * this surface is visible.
 * The effect could also be limited to outputs it is displayed on (e.g.
 * dimm/dpms off outputs, except the one a video is displayed on).
 */

struct wyo_idle_inhibit_manager_v1 {
	struct wl_list inhibitors; // wlr_idle_inhibit_inhibitor_v1.link
	struct wl_global *global;

	struct {
		struct wl_signal new_inhibitor; // struct wyo_idle_inhibitor_v1
		struct wl_signal destroy;
	} events;

	void *data;


		struct wl_listener display_destroy;
	};

struct wyo_idle_inhibitor_v1 {
	struct wlr_surface *surface;
	struct wl_resource *resource;

	struct wl_list link; // wyo_idle_inhibit_manager_v1.inhibitors

	struct {
		struct wl_signal destroy;
	} events;

	void *data;


		struct wl_listener surface_destroy;
	};

struct wyo_idle_inhibit_manager_v1 *wlr_idle_inhibit_v1_create(struct wl_display *display);

#endif
