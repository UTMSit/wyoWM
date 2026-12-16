#ifndef INPUT_H
#define INPUT_H

#include <stdbool.h>
#include <wlr/xcursor.h>
#include <pixman.h>
#include <stdint.h>
#include <wayland-server.h>
#include "server.h"
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#define WYO_POINTER_BUTTONS_CAP 16
#include "pointer-constraints-unstable-v1-protocol.h"
#include "primary-selection-unstable-v1-protocol.h"
#include "text-input-unstable-v3-protocol.h"
#include "input-method-unstable-v2-protocol.h"
#include "pointer-gestures-unstable-v1-protocol.h"
#include "idle-inhibit-unstable-v1-protocol.h"

struct Server;
struct View;
struct wlr_buffer;
struct wyo_seat;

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
    struct wyo_seat *seat;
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
void input_handle_virtual_keyboard(struct Server *server, struct wlr_input_device *device);
void input_set_virtual_pointer_server(struct Server *server);
void wyo_pointer_warp_v1_create(struct wl_display *display);
void input_set_pointer_warp_server(struct Server *server);
struct wlr_virtual_pointer_manager_v1 *wlr_virtual_pointer_manager_v1_create(
	struct wl_display *display);
struct wlr_ext_data_control_manager_v1 *wlr_ext_data_control_manager_v1_create(
	struct wl_display *display, uint32_t version);
struct wlr_virtual_keyboard_manager_v1 *wlr_virtual_keyboard_manager_v1_create(
	struct wl_display *display);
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
    struct wyo_seat *seat, uint64_t time_usec, double dx, double dy,
    double dx_unaccel, double dy_unaccel);
#ifdef WYO_WS_DEBUG
void input_debug_click(struct Server *server, double x, double y, int button);
void input_debug_toggle_floating(struct Server *server);
#endif

struct wyo_seat;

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
	struct wyo_surface *surface;
	struct wyo_seat *seat;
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

		struct wyo_surface_synced synced;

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
	struct wyo_surface *surface, struct wyo_seat *seat);

void wyo_pointer_constraint_v1_send_activated(
	struct wyo_pointer_constraint_v1 *constraint);
/**
 * Deactivate the constraint. May destroy the constraint.
 */
void wyo_pointer_constraint_v1_send_deactivated(
	struct wyo_pointer_constraint_v1 *constraint);


struct wyo_surface;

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
	struct wyo_seat *seat,
	uint32_t time_msec,
	uint32_t fingers);
void wyo_pointer_gestures_v1_send_swipe_update(
	struct wyo_pointer_gestures_v1 *gestures,
	struct wyo_seat *seat,
	uint32_t time_msec,
	double dx,
	double dy);
void wyo_pointer_gestures_v1_send_swipe_end(
	struct wyo_pointer_gestures_v1 *gestures,
	struct wyo_seat *seat,
	uint32_t time_msec,
	bool cancelled);

void wyo_pointer_gestures_v1_send_pinch_begin(
	struct wyo_pointer_gestures_v1 *gestures,
	struct wyo_seat *seat,
	uint32_t time_msec,
	uint32_t fingers);
void wyo_pointer_gestures_v1_send_pinch_update(
	struct wyo_pointer_gestures_v1 *gestures,
	struct wyo_seat *seat,
	uint32_t time_msec,
	double dx,
	double dy,
	double scale,
	double rotation);
void wyo_pointer_gestures_v1_send_pinch_end(
	struct wyo_pointer_gestures_v1 *gestures,
	struct wyo_seat *seat,
	uint32_t time_msec,
	bool cancelled);

void wyo_pointer_gestures_v1_send_hold_begin(
	struct wyo_pointer_gestures_v1 *gestures,
	struct wyo_seat *seat,
	uint32_t time_msec,
	uint32_t fingers);
void wyo_pointer_gestures_v1_send_hold_end(
	struct wyo_pointer_gestures_v1 *gestures,
	struct wyo_seat *seat,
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
	struct wyo_surface *surface;
	struct wl_resource *resource;

	struct wl_list link; // wyo_idle_inhibit_manager_v1.inhibitors

	struct {
		struct wl_signal destroy;
	} events;

	void *data;


		struct wl_listener surface_destroy;
	};

struct wyo_idle_inhibit_manager_v1 *wlr_idle_inhibit_v1_create(struct wl_display *display);


struct wyo_surface;

#define WLR_SERIAL_RINGSET_SIZE 128

struct wlr_serial_range {
	uint32_t min_incl;
	uint32_t max_incl;
};
struct wlr_serial_ringset {
	struct wlr_serial_range data[WLR_SERIAL_RINGSET_SIZE];
	int end;
	int count;
};

/**
 * Contains state for a single client's bound wl_seat resource and can be used
 * to issue input events to that client. The lifetime of these objects is
 * managed by struct wyo_seat; some may be NULL.
 */
struct wyo_seat_client {
	struct wl_client *client;
	struct wyo_seat *seat;
	struct wl_list link;

	// lists of wl_resource
	struct wl_list resources;
	struct wl_list pointers;
	struct wl_list keyboards;
	struct wl_list touches;
	struct wl_list data_devices;

	struct {
		struct wl_signal destroy;
	} events;

	// set of serials which were sent to the client on this seat
	// for use by wyo_seat_client_{next_serial,validate_event_serial}
	struct wlr_serial_ringset serials;
	bool needs_touch_frame;

	// When the client doesn't support high-resolution scroll, accumulate deltas
	// until we can notify a discrete event.
	// Some mice have a free spinning wheel, making possible to lock the wheel
	// when the accumulator value is not 0. To avoid synchronization issues
	// between the mouse wheel and the accumulators, store the last delta and
	// when the scroll direction changes, reset the accumulator.
	// Indexed by wlr_axis_orientation.
	struct {
		int32_t acc_discrete[2];
		int32_t last_discrete[2];
		double acc_axis[2];
	} value120;
};

struct wyo_touch_point {
	int32_t touch_id;
	struct wyo_surface *surface; // may be NULL if destroyed
	struct wyo_seat_client *client;

	struct wyo_surface *focus_surface;
	struct wyo_seat_client *focus_client;
	double sx, sy;

	struct {
		struct wl_signal destroy;
	} events;

	struct wl_list link;


		struct wl_listener surface_destroy;
		struct wl_listener focus_surface_destroy;
		struct wl_listener client_destroy;
	};

struct wyo_seat_pointer_grab;

struct wyo_pointer_grab_interface {
	void (*enter)(struct wyo_seat_pointer_grab *grab,
			struct wyo_surface *surface, double sx, double sy);
	void (*clear_focus)(struct wyo_seat_pointer_grab *grab);
	void (*motion)(struct wyo_seat_pointer_grab *grab, uint32_t time_msec,
			double sx, double sy);
	uint32_t (*button)(struct wyo_seat_pointer_grab *grab, uint32_t time_msec,
			uint32_t button, enum wl_pointer_button_state state);
	void (*axis)(struct wyo_seat_pointer_grab *grab, uint32_t time_msec,
			enum wl_pointer_axis orientation, double value,
			int32_t value_discrete, enum wl_pointer_axis_source source,
			enum wl_pointer_axis_relative_direction relative_direction);
	void (*frame)(struct wyo_seat_pointer_grab *grab);
	void (*cancel)(struct wyo_seat_pointer_grab *grab);
};

struct wyo_seat_keyboard_grab;

struct wyo_keyboard_grab_interface {
	void (*enter)(struct wyo_seat_keyboard_grab *grab,
			struct wyo_surface *surface, const uint32_t keycodes[],
			size_t num_keycodes, const struct wlr_keyboard_modifiers *modifiers);
	void (*clear_focus)(struct wyo_seat_keyboard_grab *grab);
	void (*key)(struct wyo_seat_keyboard_grab *grab, uint32_t time_msec,
			uint32_t key, uint32_t state);
	void (*modifiers)(struct wyo_seat_keyboard_grab *grab,
			const struct wlr_keyboard_modifiers *modifiers);
	void (*cancel)(struct wyo_seat_keyboard_grab *grab);
};

struct wyo_seat_touch_grab;

struct wyo_touch_grab_interface {
	uint32_t (*down)(struct wyo_seat_touch_grab *grab, uint32_t time_msec,
			struct wyo_touch_point *point);
	uint32_t (*up)(struct wyo_seat_touch_grab *grab, uint32_t time_msec,
			struct wyo_touch_point *point);
	void (*motion)(struct wyo_seat_touch_grab *grab, uint32_t time_msec,
			struct wyo_touch_point *point);
	void (*enter)(struct wyo_seat_touch_grab *grab, uint32_t time_msec,
			struct wyo_touch_point *point);
	void (*frame)(struct wyo_seat_touch_grab *grab);
	// Cancel grab
	void (*cancel)(struct wyo_seat_touch_grab *grab);
	// Send wl_touch.cancel
	void (*wl_cancel)(struct wyo_seat_touch_grab *grab,
			struct wyo_seat_client *seat_client);
	void (*clear_focus)(struct wyo_seat_touch_grab *grab, uint32_t time_msec,
			struct wyo_touch_point *point);
};

/**
 * Passed to wyo_seat_touch_start_grab() to start a grab of the touch device.
 * The grabber is responsible for handling touch events for the seat.
 */
struct wyo_seat_touch_grab {
	const struct wyo_touch_grab_interface *interface;
	struct wyo_seat *seat;
	void *data;
};

/**
 * Passed to wyo_seat_keyboard_start_grab() to start a grab of the keyboard.
 * The grabber is responsible for handling keyboard events for the seat.
 */
struct wyo_seat_keyboard_grab {
	const struct wyo_keyboard_grab_interface *interface;
	struct wyo_seat *seat;
	void *data;
};

/**
 * Passed to wyo_seat_pointer_start_grab() to start a grab of the pointer. The
 * grabber is responsible for handling pointer events for the seat.
 */
struct wyo_seat_pointer_grab {
	const struct wyo_pointer_grab_interface *interface;
	struct wyo_seat *seat;
	void *data;
};

struct wyo_seat_pointer_button {
	uint32_t button;
	size_t n_pressed;
};

struct wyo_seat_pointer_state {
	struct wyo_seat *seat;
	struct wyo_seat_client *focused_client;
	struct wyo_surface *focused_surface;
	double sx, sy;

	struct wyo_seat_pointer_grab *grab;
	struct wyo_seat_pointer_grab *default_grab;

	bool sent_axis_source;
	enum wl_pointer_axis_source cached_axis_source;

	struct wyo_seat_pointer_button buttons[WYO_POINTER_BUTTONS_CAP];
	size_t button_count;

	uint32_t grab_button;
	uint32_t grab_serial;
	uint32_t grab_time;


	struct {
		struct wl_signal focus_change; // struct wyo_seat_pointer_focus_change_event
	} events;


		struct wl_listener surface_destroy;
	};

struct wyo_seat_keyboard_state {
	struct wyo_seat *seat;
	struct wlr_keyboard *keyboard;

	struct wyo_seat_client *focused_client;
	struct wyo_surface *focused_surface;

	struct wyo_seat_keyboard_grab *grab;
	struct wyo_seat_keyboard_grab *default_grab;

	struct {
		struct wl_signal focus_change; // struct wyo_seat_keyboard_focus_change_event
	} events;


		struct wl_listener keyboard_destroy;
		struct wl_listener keyboard_keymap;
		struct wl_listener keyboard_repeat_info;

		struct wl_listener surface_destroy;
	};

struct wyo_seat_touch_state {
	struct wyo_seat *seat;
	struct wl_list touch_points; // wyo_touch_point.link

	uint32_t grab_serial;
	uint32_t grab_id;

	struct wyo_seat_touch_grab *grab;
	struct wyo_seat_touch_grab *default_grab;
};

struct wyo_primary_selection_source;

struct wyo_seat {
	struct wl_global *global;
	struct wl_display *display;
	struct wl_list clients;

	char *name;
	uint32_t capabilities;
	uint32_t accumulated_capabilities;

	struct wyo_data_source *selection_source;
	uint32_t selection_serial;
	struct wl_list selection_offers; // wyo_data_offer.link

	struct wyo_primary_selection_source *primary_selection_source;
	uint32_t primary_selection_serial;

	// `drag` goes away before `drag_source`, when the implicit grab ends
	struct wyo_drag *drag;
	struct wyo_data_source *drag_source;
	uint32_t drag_serial;
	struct wl_list drag_offers; // wyo_data_offer.link

	struct wyo_seat_pointer_state pointer_state;
	struct wyo_seat_keyboard_state keyboard_state;
	struct wyo_seat_touch_state touch_state;

	struct {
		struct wl_signal pointer_grab_begin;
		struct wl_signal pointer_grab_end;

		struct wl_signal keyboard_grab_begin;
		struct wl_signal keyboard_grab_end;

		struct wl_signal touch_grab_begin;
		struct wl_signal touch_grab_end;

		// struct wyo_seat_pointer_request_set_cursor_event
		struct wl_signal request_set_cursor;

		// Called when an application _wants_ to set the selection (user copies some data).
		// Compositors should listen to this event and call wyo_seat_set_selection()
		// if they want to accept the client's request.
		struct wl_signal request_set_selection; // struct wyo_seat_request_set_selection_event
		// Called after the data source is set for the selection.
		struct wl_signal set_selection;

		// Called when an application _wants_ to set the primary selection (user selects some data).
		// Compositors should listen to this event and call wyo_seat_set_primary_selection()
		// if they want to accept the client's request.
		struct wl_signal request_set_primary_selection; // struct wyo_seat_request_set_primary_selection_event
		// Called after the primary selection source object is set.
		struct wl_signal set_primary_selection;

		// struct wyo_seat_request_start_drag_event
		struct wl_signal request_start_drag;
		struct wl_signal start_drag; // struct wyo_drag

		struct wl_signal destroy;
	} events;

	void *data;


		struct wl_listener display_destroy;
		struct wl_listener selection_source_destroy;
		struct wl_listener primary_selection_source_destroy;
		struct wl_listener drag_source_destroy;
	};

struct wyo_seat_pointer_request_set_cursor_event {
	struct wyo_seat_client *seat_client;
	struct wyo_surface *surface;
	uint32_t serial;
	int32_t hotspot_x, hotspot_y;
};

struct wyo_seat_request_set_selection_event {
	struct wyo_data_source *source;
	uint32_t serial;
};

struct wyo_seat_request_set_primary_selection_event {
	struct wyo_primary_selection_source *source;
	uint32_t serial;
};

struct wyo_seat_request_start_drag_event {
	struct wyo_drag *drag;
	struct wyo_surface *origin;
	uint32_t serial;
};

struct wyo_seat_pointer_focus_change_event {
	struct wyo_seat *seat;
	struct wyo_surface *old_surface, *new_surface;
	double sx, sy;
};

struct wyo_seat_keyboard_focus_change_event {
	struct wyo_seat *seat;
	struct wyo_surface *old_surface, *new_surface;
};

/**
 * Allocates a new struct wyo_seat and adds a wl_seat global to the display.
 */
struct wyo_seat *wyo_seat_create(struct wl_display *display, const char *name);
/**
 * Destroys a seat, removes its wl_seat global and clears focus for all
 * devices belonging to the seat.
 */
void wyo_seat_destroy(struct wyo_seat *wyo_seat);
/**
 * Gets a struct wyo_seat_client for the specified client, or returns NULL if no
 * client is bound for that client.
 */
struct wyo_seat_client *wyo_seat_client_for_wl_client(struct wyo_seat *wyo_seat,
		struct wl_client *wl_client);
/**
 * Updates the capabilities available on this seat.
 * Will automatically send them to all clients.
 */
void wyo_seat_set_capabilities(struct wyo_seat *wyo_seat,
		uint32_t capabilities);
/**
 * Updates the name of this seat.
 * Will automatically send it to all clients.
 */
void wyo_seat_set_name(struct wyo_seat *wyo_seat, const char *name);

/**
 * Whether or not the surface has pointer focus
 */
bool wyo_seat_pointer_surface_has_focus(struct wyo_seat *wyo_seat,
		struct wyo_surface *surface);

/**
 * Send a pointer enter event to the given surface and consider it to be the
 * focused surface for the pointer. This will send a leave event to the last
 * surface that was entered. Coordinates for the enter event are surface-local.
 * This function does not respect pointer grabs: you probably want
 * wyo_seat_pointer_notify_enter() instead.
 */
void wyo_seat_pointer_enter(struct wyo_seat *wyo_seat,
		struct wyo_surface *surface, double sx, double sy);

/**
 * Clear the focused surface for the pointer and leave all entered surfaces.
 * This function does not respect pointer grabs: you probably want
 * wyo_seat_pointer_notify_clear_focus() instead.
 */
void wyo_seat_pointer_clear_focus(struct wyo_seat *wyo_seat);

/**
 * Send a motion event to the surface with pointer focus. Coordinates for the
 * motion event are surface-local. This function does not respect pointer grabs:
 * you probably want wyo_seat_pointer_notify_motion() instead.
 */
void wyo_seat_pointer_send_motion(struct wyo_seat *wyo_seat, uint32_t time_msec,
		double sx, double sy);

/**
 * Send a button event to the surface with pointer focus. Coordinates for the
 * button event are surface-local. Returns the serial. This function does not
 * respect pointer grabs: you probably want wyo_seat_pointer_notify_button()
 * instead.
 */
uint32_t wyo_seat_pointer_send_button(struct wyo_seat *wyo_seat,
		uint32_t time_msec, uint32_t button, enum wl_pointer_button_state state);

/**
 * Send an axis event to the surface with pointer focus. This function does not
 * respect pointer grabs: you probably want wyo_seat_pointer_notify_axis()
 * instead.
 */
void wyo_seat_pointer_send_axis(struct wyo_seat *wyo_seat, uint32_t time_msec,
		enum wl_pointer_axis orientation, double value,
		int32_t value_discrete, enum wl_pointer_axis_source source,
		enum wl_pointer_axis_relative_direction relative_direction);

/**
 * Send a frame event to the surface with pointer focus. This function does not
 * respect pointer grabs: you probably want wyo_seat_pointer_notify_frame()
 * instead.
 */
void wyo_seat_pointer_send_frame(struct wyo_seat *wyo_seat);

/**
 * Notify the seat of a pointer enter event to the given surface and request it
 * to be the focused surface for the pointer. Pass surface-local coordinates
 * where the enter occurred. This will send a leave event to the currently-
 * focused surface. Defers to any grab of the pointer.
 */
void wyo_seat_pointer_notify_enter(struct wyo_seat *wyo_seat,
		struct wyo_surface *surface, double sx, double sy);

/**
 * Notify the seat of a pointer leave event to the currently-focused surface.
 * Defers to any grab of the pointer.
 */
void wyo_seat_pointer_notify_clear_focus(struct wyo_seat *wyo_seat);

/**
 * Warp the pointer of this seat to the given surface-local coordinates, without
 * generating motion events.
 */
void wyo_seat_pointer_warp(struct wyo_seat *wyo_seat, double sx, double sy);

/**
 * Notify the seat of motion over the given surface. Pass surface-local
 * coordinates where the pointer motion occurred. Defers to any grab of the
 * pointer.
 */
void wyo_seat_pointer_notify_motion(struct wyo_seat *wyo_seat,
		uint32_t time_msec, double sx, double sy);

/**
 * Notify the seat that a button has been pressed. Returns the serial of the
 * button press or zero if no button press was sent. Defers to any grab of the
 * pointer.
 */
uint32_t wyo_seat_pointer_notify_button(struct wyo_seat *wyo_seat,
		uint32_t time_msec, uint32_t button, enum wl_pointer_button_state state);

/**
 * Notify the seat of an axis event. Defers to any grab of the pointer.
 */
void wyo_seat_pointer_notify_axis(struct wyo_seat *wyo_seat, uint32_t time_msec,
		enum wl_pointer_axis orientation, double value,
		int32_t value_discrete, enum wl_pointer_axis_source source,
		enum wl_pointer_axis_relative_direction relative_direction);

/**
 * Notify the seat of a frame event. Frame events are sent to end a group of
 * events that logically belong together. Motion, button and axis events should
 * all be followed by a frame event. Defers to any grab of the pointer.
 */
void wyo_seat_pointer_notify_frame(struct wyo_seat *wyo_seat);

/**
 * Start a grab of the pointer of this seat. The grabber is responsible for
 * handling all pointer events until the grab ends.
 */
void wyo_seat_pointer_start_grab(struct wyo_seat *wyo_seat,
		struct wyo_seat_pointer_grab *grab);

/**
 * End the grab of the pointer of this seat. This reverts the grab back to the
 * default grab for the pointer.
 */
void wyo_seat_pointer_end_grab(struct wyo_seat *wyo_seat);

/**
 * Whether or not the pointer has a grab other than the default grab.
 */
bool wyo_seat_pointer_has_grab(struct wyo_seat *seat);

/**
 * Set this keyboard as the active keyboard for the seat.
 */
void wyo_seat_set_keyboard(struct wyo_seat *seat, struct wlr_keyboard *keyboard);

/**
 * Get the active keyboard for the seat.
 */
struct wlr_keyboard *wyo_seat_get_keyboard(struct wyo_seat *seat);

/**
 * Send the keyboard key to focused keyboard resources. This function does not
 * respect keyboard grabs: you probably want wyo_seat_keyboard_notify_key()
 * instead.
 */
void wyo_seat_keyboard_send_key(struct wyo_seat *seat, uint32_t time_msec,
		uint32_t key, uint32_t state);

/**
 * Send the modifier state to focused keyboard resources. This function does
 * not respect keyboard grabs: you probably want
 * wyo_seat_keyboard_notify_modifiers() instead.
 */
void wyo_seat_keyboard_send_modifiers(struct wyo_seat *seat,
		const struct wlr_keyboard_modifiers *modifiers);

/**
 * Send a keyboard enter event to the given surface and consider it to be the
 * focused surface for the keyboard. This will send a leave event to the last
 * surface that was entered. This function does not respect keyboard grabs: you
 * probably want wyo_seat_keyboard_notify_enter() instead.
 */
void wyo_seat_keyboard_enter(struct wyo_seat *seat,
		struct wyo_surface *surface, const uint32_t keycodes[], size_t num_keycodes,
		const struct wlr_keyboard_modifiers *modifiers);

/**
 * Clear the focused surface for the keyboard and leave all entered surfaces.
 * This function does not respect keyboard grabs: you probably want
 * wyo_seat_keyboard_notify_clear_focus() instead.
 */
void wyo_seat_keyboard_clear_focus(struct wyo_seat *wyo_seat);

/**
 * Notify the seat that a key has been pressed on the keyboard. Defers to any
 * keyboard grabs.
 */
void wyo_seat_keyboard_notify_key(struct wyo_seat *seat, uint32_t time_msec,
		uint32_t key, uint32_t state);

/**
 * Notify the seat that the modifiers for the keyboard have changed. Defers to
 * any keyboard grabs.
 */
void wyo_seat_keyboard_notify_modifiers(struct wyo_seat *seat,
		const struct wlr_keyboard_modifiers *modifiers);

/**
 * Notify the seat that the keyboard focus has changed and request it to be the
 * focused surface for this keyboard. Defers to any current grab of the seat's
 * keyboard.
 */
void wyo_seat_keyboard_notify_enter(struct wyo_seat *seat,
		struct wyo_surface *surface, const uint32_t keycodes[], size_t num_keycodes,
		const struct wlr_keyboard_modifiers *modifiers);

/**
 * Notify the seat of a keyboard leave event to the currently-focused surface.
 * Defers to any keyboard grabs.
 */
void wyo_seat_keyboard_notify_clear_focus(struct wyo_seat *wyo_seat);

/**
 * Start a grab of the keyboard of this seat. The grabber is responsible for
 * handling all keyboard events until the grab ends.
 */
void wyo_seat_keyboard_start_grab(struct wyo_seat *wyo_seat,
		struct wyo_seat_keyboard_grab *grab);

/**
 * End the grab of the keyboard of this seat. This reverts the grab back to the
 * default grab for the keyboard.
 */
void wyo_seat_keyboard_end_grab(struct wyo_seat *wyo_seat);

/**
 * Whether or not the keyboard has a grab other than the default grab
 */
bool wyo_seat_keyboard_has_grab(struct wyo_seat *seat);

/**
 * Get the active touch point with the given `touch_id`. If the touch point does
 * not exist or is no longer active, returns NULL.
 */
struct wyo_touch_point *wyo_seat_touch_get_point(struct wyo_seat *seat,
		int32_t touch_id);

/**
 * Notify the seat that the touch point given by `touch_id` has entered a new
 * surface. The surface is required. To clear focus, use
 * wyo_seat_touch_point_clear_focus().
 */
void wyo_seat_touch_point_focus(struct wyo_seat *seat,
		struct wyo_surface *surface, uint32_t time_msec,
		int32_t touch_id, double sx, double sy);

/**
 * Clear the focused surface for the touch point given by `touch_id`.
 */
void wyo_seat_touch_point_clear_focus(struct wyo_seat *seat, uint32_t time_msec,
		int32_t touch_id);

/**
 * Send a touch down event to the client of the given surface. All future touch
 * events for this point will go to this surface. If the touch down is valid,
 * this will add a new touch point with the given `touch_id`. The touch down may
 * not be valid if the surface seat client does not accept touch input.
 * Coordinates are surface-local. This function does not respect touch grabs:
 * you probably want wyo_seat_touch_notify_down() instead.
 */
uint32_t wyo_seat_touch_send_down(struct wyo_seat *seat,
		struct wyo_surface *surface, uint32_t time_msec,
		int32_t touch_id, double sx, double sy);

/**
 * Send a touch up event for the touch point given by the `touch_id`. The event
 * will go to the client for the surface given in the corresponding touch down
 * event. This will remove the touch point. This function does not respect touch
 * grabs: you probably want wyo_seat_touch_notify_up() instead.
 */
uint32_t wyo_seat_touch_send_up(struct wyo_seat *seat, uint32_t time_msec,
		int32_t touch_id);

/**
 * Send a touch motion event for the touch point given by the `touch_id`. The
 * event will go to the client for the surface given in the corresponding touch
 * down event. This function does not respect touch grabs: you probably want
 * wyo_seat_touch_notify_motion() instead.
 */
void wyo_seat_touch_send_motion(struct wyo_seat *seat, uint32_t time_msec,
		int32_t touch_id, double sx, double sy);

/**
 * Notify the seat that this is a global gesture and the client should cancel
 * processing it. The event will go to the client given.
 * This function does not respect touch grabs: you probably want
 * wyo_seat_touch_notify_cancel() instead.
 */
void wyo_seat_touch_send_cancel(struct wyo_seat *seat,
		struct wyo_seat_client *seat_client);

void wyo_seat_touch_send_frame(struct wyo_seat *seat);

/**
 * Notify the seat of a touch down on the given surface. Defers to any grab of
 * the touch device.
 */
uint32_t wyo_seat_touch_notify_down(struct wyo_seat *seat,
		struct wyo_surface *surface, uint32_t time_msec,
		int32_t touch_id, double sx, double sy);

/**
 * Notify the seat that the touch point given by `touch_id` is up. Defers to any
 * grab of the touch device.
 */
uint32_t wyo_seat_touch_notify_up(struct wyo_seat *seat, uint32_t time_msec,
		int32_t touch_id);

/**
 * Notify the seat that the touch point given by `touch_id` has moved. Defers to
 * any grab of the touch device. The seat should be notified of touch motion
 * even if the surface is not the owner of the touch point for processing by
 * grabs.
 */
void wyo_seat_touch_notify_motion(struct wyo_seat *seat, uint32_t time_msec,
		int32_t touch_id, double sx, double sy);

/**
 * Notify the seat that this is a global gesture and the client should
 * cancel processing it. Defers to any grab of the touch device.
 */
void wyo_seat_touch_notify_cancel(struct wyo_seat *seat,
		struct wyo_seat_client *seat_client);

void wyo_seat_touch_notify_frame(struct wyo_seat *seat);
void wyo_seat_touch_notify_clear_focus(struct wyo_seat *seat,
		uint32_t time_msec, int32_t touch_id);

/**
 * How many touch points are currently down for the seat.
 */
int wyo_seat_touch_num_points(struct wyo_seat *seat);

/**
 * Start a grab of the touch device of this seat. The grabber is responsible for
 * handling all touch events until the grab ends.
 */
void wyo_seat_touch_start_grab(struct wyo_seat *wyo_seat,
		struct wyo_seat_touch_grab *grab);

/**
 * End the grab of the touch device of this seat. This reverts the grab back to
 * the default grab for the touch device.
 */
void wyo_seat_touch_end_grab(struct wyo_seat *wyo_seat);

/**
 * Whether or not the seat has a touch grab other than the default grab.
 */
bool wyo_seat_touch_has_grab(struct wyo_seat *seat);

/**
 * Check whether this serial is valid to start a pointer grab action.
 */
bool wyo_seat_validate_pointer_grab_serial(struct wyo_seat *seat,
	struct wyo_surface *origin, uint32_t serial);

/**
 * Check whether this serial is valid to start a touch grab action. If it's the
 * case and point_ptr is non-NULL, `*point_ptr` is set to the touch point matching
 * the serial.
 */
bool wyo_seat_validate_touch_grab_serial(struct wyo_seat *seat,
	struct wyo_surface *origin, uint32_t serial,
	struct wyo_touch_point **point_ptr);

/**
 * Return a new serial (from wl_display_serial_next()) for the client, and
 * update the seat client's set of valid serials. Use this for all input
 * events; otherwise wyo_seat_client_validate_event_serial() may fail when
 * handed a correctly functioning client's request serials.
 */
uint32_t wyo_seat_client_next_serial(struct wyo_seat_client *client);

/**
 * Return true if the serial number could have been produced by
 * wyo_seat_client_next_serial() and is "older" (by less than UINT32_MAX/2) than
 * the current display serial value.
 *
 * This function should have no false negatives, and the only false positive
 * responses allowed are for elements that are still "older" than the current
 * display serial value and also older than all serial values remaining in
 * the seat client's serial ring buffer, if that buffer is also full.
 */
bool wyo_seat_client_validate_event_serial(struct wyo_seat_client *client,
	uint32_t serial);

/**
 * Get a seat client from a seat resource. Returns NULL if inert.
 */
struct wyo_seat_client *wyo_seat_client_from_resource(
	struct wl_resource *resource);

/**
 * Get a seat client from a pointer resource. Returns NULL if inert.
 */
struct wyo_seat_client *wyo_seat_client_from_pointer_resource(
	struct wl_resource *resource);

/**
 * Check whether a surface has bound to touch events.
 */
bool wyo_surface_accepts_touch(struct wyo_surface *surface, struct wyo_seat *wyo_seat);


struct wyo_data_device_manager {
	struct wl_global *global;
	struct wl_list data_sources;

	struct {
		struct wl_signal destroy;
	} events;

	void *data;


		struct wl_listener display_destroy;
	};

enum wyo_data_offer_type {
	WLR_DATA_OFFER_SELECTION,
	WLR_DATA_OFFER_DRAG,
};

struct wyo_data_offer {
	struct wl_resource *resource;
	struct wyo_data_source *source;
	enum wyo_data_offer_type type;
	struct wl_list link; // wyo_seat.{selection_offers,drag_offers}

	uint32_t actions;
	enum wl_data_device_manager_dnd_action preferred_action;
	bool in_ask;


		struct wl_listener source_destroy;
	};

/**
 * A data source implementation. Only the `send` function is mandatory. Refer to
 * the matching `wyo_data_source_*` functions documentation to know what they do.
 */
struct wyo_data_source_impl {
	void (*send)(struct wyo_data_source *source, const char *mime_type,
		int32_t fd);
	void (*accept)(struct wyo_data_source *source, uint32_t serial,
		const char *mime_type);
	void (*destroy)(struct wyo_data_source *source);

	void (*dnd_drop)(struct wyo_data_source *source);
	void (*dnd_finish)(struct wyo_data_source *source);
	void (*dnd_action)(struct wyo_data_source *source,
		enum wl_data_device_manager_dnd_action action);
};

struct wyo_data_source {
	const struct wyo_data_source_impl *impl;

	// source metadata
	struct wl_array mime_types;
	int32_t actions;

	// source status
	bool accepted;

	// drag'n'drop status
	enum wl_data_device_manager_dnd_action current_dnd_action;
	uint32_t compositor_action;

	struct {
		struct wl_signal destroy;
	} events;
};

struct wyo_drag;

struct wyo_drag_icon {
	struct wyo_drag *drag;
	struct wyo_surface *surface;

	struct {
		struct wl_signal destroy;
	} events;

	void *data;


		struct wl_listener surface_destroy;
	};

enum wyo_drag_grab_type {
	WYO_DRAG_GRAB_KEYBOARD,
	WYO_DRAG_GRAB_KEYBOARD_POINTER,
	WYO_DRAG_GRAB_KEYBOARD_TOUCH,
};

struct wyo_drag {
	enum wyo_drag_grab_type grab_type;
	struct wyo_seat_keyboard_grab keyboard_grab;
	struct wyo_seat_pointer_grab pointer_grab;
	struct wyo_seat_touch_grab touch_grab;

	struct wyo_seat *seat;
	struct wyo_seat_client *seat_client;
	struct wyo_seat_client *focus_client;

	struct wyo_drag_icon *icon; // can be NULL
	struct wyo_surface *focus; // can be NULL
	struct wyo_data_source *source; // can be NULL

	bool started, dropped, cancelling;
	int32_t grab_touch_id, touch_id; // if WYO_DRAG_GRAB_TOUCH

	struct {
		struct wl_signal focus;
		struct wl_signal motion; // struct wyo_drag_motion_event
		struct wl_signal drop; // struct wyo_drag_drop_event
		struct wl_signal destroy;
	} events;

	void *data;


		struct wl_listener source_destroy;
		struct wl_listener seat_client_destroy;
		struct wl_listener focus_destroy;
		struct wl_listener icon_destroy;
	};

struct wyo_drag_motion_event {
	struct wyo_drag *drag;
	uint32_t time;
	double sx, sy;
};

struct wyo_drag_drop_event {
	struct wyo_drag *drag;
	uint32_t time;
};

/**
 * Create a wl_data_device_manager global for this display.
 */
struct wyo_data_device_manager *wyo_data_device_manager_create(
	struct wl_display *display);

/**
 * Requests a selection to be set for the seat. If the request comes from
 * a client, then set `client` to be the matching seat client so that this
 * function can verify that the serial provided was once sent to the client
 * on this seat.
 */
void wyo_seat_request_set_selection(struct wyo_seat *seat,
	struct wyo_seat_client *client, struct wyo_data_source *source,
	uint32_t serial);

/**
 * Sets the current selection for the seat. NULL can be provided to clear it.
 * This removes the previous one if there was any. In case the selection doesn't
 * come from a client, wl_display_next_serial() can be used to generate a
 * serial.
 */
void wyo_seat_set_selection(struct wyo_seat *seat,
	struct wyo_data_source *source, uint32_t serial);

/**
 * Creates a new drag. To request to start the drag, call
 * wyo_seat_request_start_drag().
 */
struct wyo_drag *wyo_drag_create(struct wyo_seat_client *seat_client,
	struct wyo_data_source *source, struct wyo_surface *icon_surface);

/**
 * Requests a drag to be started on the seat.
 */
void wyo_seat_request_start_drag(struct wyo_seat *seat, struct wyo_drag *drag,
	struct wyo_surface *origin, uint32_t serial);

/**
 * Starts a drag on the seat. This starts an implicit keyboard grab, but doesn't
 * start a pointer or a touch grab.
 */
void wyo_seat_start_drag(struct wyo_seat *seat, struct wyo_drag *drag,
	uint32_t serial);

/**
 * Starts a pointer drag on the seat. This starts implicit keyboard and pointer
 * grabs.
 */
void wyo_seat_start_pointer_drag(struct wyo_seat *seat, struct wyo_drag *drag,
	uint32_t serial);

/**
 * Starts a touch drag on the seat. This starts implicit keyboard and touch
 * grabs.
 */
void wyo_seat_start_touch_drag(struct wyo_seat *seat, struct wyo_drag *drag,
	uint32_t serial, struct wyo_touch_point *point);

/**
 * Initializes the data source with the provided implementation.
 */
void wyo_data_source_init(struct wyo_data_source *source,
	const struct wyo_data_source_impl *impl);

/**
 * Sends the data as the specified MIME type over the passed file descriptor,
 * then close it.
 */
void wyo_data_source_send(struct wyo_data_source *source, const char *mime_type,
	int32_t fd);

/**
 * Notifies the data source that a target accepts one of the offered MIME types.
 * If a target doesn't accept any of the offered types, `mime_type` is NULL.
 */
void wyo_data_source_accept(struct wyo_data_source *source, uint32_t serial,
	const char *mime_type);

/**
 * Notifies the data source it is no longer valid and should be destroyed. That
 * destroys immediately the data source.
 */
void wyo_data_source_destroy(struct wyo_data_source *source);

/**
 * Notifies the data source that the drop operation was performed. This does not
 * indicate acceptance.
 *
 * The data source may still be used in the future and should not be destroyed
 * here.
 */
void wyo_data_source_dnd_drop(struct wyo_data_source *source);

/**
 * Notifies the data source that the drag-and-drop operation concluded. That
 * potentially destroys immediately the data source.
 */
void wyo_data_source_dnd_finish(struct wyo_data_source *source);

/**
 * Notifies the data source that a target accepts the drag with the specified
 * action.
 *
 * This shouldn't be called after wyo_data_source_dnd_drop() unless the
 * drag-and-drop operation ended in an "ask" action.
 */
void wyo_data_source_dnd_action(struct wyo_data_source *source,
	enum wl_data_device_manager_dnd_action action);


struct wyo_primary_selection_v1_device_manager {
	struct wl_global *global;
	struct wl_list devices; // wyo_primary_selection_v1_device.link

	struct {
		struct wl_signal destroy;
	} events;

	void *data;


		struct wl_listener display_destroy;
	};

/**
 * A device is a per-seat object used to set and get the current selection.
 */
struct wyo_primary_selection_v1_device {
	struct wyo_primary_selection_v1_device_manager *manager;
	struct wyo_seat *seat;
	struct wl_list link; // wyo_primary_selection_v1_device_manager.devices
	struct wl_list resources; // wl_resource_get_link()

	struct wl_list offers; // wl_resource_get_link()

	void *data;


		struct wl_listener seat_destroy;
		struct wl_listener seat_focus_change;
		struct wl_listener seat_set_primary_selection;
	};

struct wyo_primary_selection_v1_device_manager *
	wyo_primary_selection_v1_device_manager_create(struct wl_display *display);


struct wyo_primary_selection_source;

/**
 * A data source implementation. Only the `send` function is mandatory.
 */
struct wyo_primary_selection_source_impl {
	void (*send)(struct wyo_primary_selection_source *source,
		const char *mime_type, int fd);
	void (*destroy)(struct wyo_primary_selection_source *source);
};

/**
 * A source is the sending side of a selection.
 */
struct wyo_primary_selection_source {
	const struct wyo_primary_selection_source_impl *impl;

	// source metadata
	struct wl_array mime_types;

	struct {
		struct wl_signal destroy;
	} events;

	void *data;
};

void wyo_primary_selection_source_init(
	struct wyo_primary_selection_source *source,
	const struct wyo_primary_selection_source_impl *impl);
void wyo_primary_selection_source_destroy(
	struct wyo_primary_selection_source *source);
void wyo_primary_selection_source_send(
	struct wyo_primary_selection_source *source, const char *mime_type,
	int fd);

/**
 * Request setting the primary selection. If `client` is not null, then the
 * serial will be checked against the set of serials sent to the client on that
 * seat.
 */
void wyo_seat_request_set_primary_selection(struct wyo_seat *seat,
	struct wyo_seat_client *client,
	struct wyo_primary_selection_source *source, uint32_t serial);
/**
 * Sets the current primary selection for the seat. NULL can be provided to
 * clear it. This removes the previous one if there was any. In case the
 * selection doesn't come from a client, wl_display_next_serial() can be used to
 * generate a serial.
 */
void wyo_seat_set_primary_selection(struct wyo_seat *seat,
	struct wyo_primary_selection_source *source, uint32_t serial);


struct wyo_surface;

enum wyo_text_input_v3_features {
	WYO_TEXT_INPUT_V3_FEATURE_SURROUNDING_TEXT = 1 << 0,
	WYO_TEXT_INPUT_V3_FEATURE_CONTENT_TYPE = 1 << 1,
	WYO_TEXT_INPUT_V3_FEATURE_CURSOR_RECTANGLE = 1 << 2,
};

struct wyo_text_input_v3_state {
	struct {
		char *text; // NULL is allowed and equivalent to empty string
		uint32_t cursor;
		uint32_t anchor;
	} surrounding;

	uint32_t text_change_cause;

	struct {
		uint32_t hint;
		uint32_t purpose;
	} content_type;

	struct wlr_box cursor_rectangle;

	// Tracks which features were used in the current commit.
	// Useful in the enabling commit, where usage means support.
	uint32_t features; // bitfield of enum wyo_text_input_v3_features
};

struct wyo_text_input_v3 {
	struct wyo_seat *seat; // becomes null when seat destroyed
	struct wl_resource *resource;
	struct wyo_surface *focused_surface;
	struct wyo_text_input_v3_state pending;
	struct wyo_text_input_v3_state current;
	uint32_t current_serial; // next in line to send
	bool pending_enabled;
	bool current_enabled;
	// supported in the current text input, more granular than surface
	uint32_t active_features; // bitfield of enum wyo_text_input_v3_features

	struct wl_list link;

	struct {
		struct wl_signal enable;
		struct wl_signal commit;
		struct wl_signal disable;
		struct wl_signal destroy;
	} events;


		struct wl_listener surface_destroy;
		struct wl_listener seat_destroy;
	};

struct wyo_text_input_manager_v3 {
	struct wl_global *global;
	struct wl_list text_inputs; // wyo_text_input_v3.link

	struct {
		struct wl_signal new_text_input; // struct wyo_text_input_v3
		struct wl_signal destroy;
	} events;


		struct wl_listener display_destroy;
	};

struct wyo_text_input_manager_v3 *wyo_text_input_manager_v3_create(
	struct wl_display *wl_display);

// Sends enter to the surface and saves it
void wyo_text_input_v3_send_enter(struct wyo_text_input_v3 *text_input,
	struct wyo_surface *wyo_surface);
// Sends leave to the currently focused surface and clears it
void wyo_text_input_v3_send_leave(struct wyo_text_input_v3 *text_input);
void wyo_text_input_v3_send_preedit_string(struct wyo_text_input_v3 *text_input,
	const char *text, int32_t cursor_begin, int32_t cursor_end);
void wyo_text_input_v3_send_commit_string(struct wyo_text_input_v3 *text_input,
	const char *text);
void wyo_text_input_v3_send_delete_surrounding_text(
	struct wyo_text_input_v3 *text_input, uint32_t before_length,
	uint32_t after_length);
void wyo_text_input_v3_send_done(struct wyo_text_input_v3 *text_input);


struct wyo_input_method_v2_preedit_string {
	char *text;
	int32_t cursor_begin;
	int32_t cursor_end;
};

struct wyo_input_method_v2_delete_surrounding_text {
	uint32_t before_length;
	uint32_t after_length;
};

struct wyo_input_method_v2_state {
	struct wyo_input_method_v2_preedit_string preedit;
	char *commit_text;
	struct wyo_input_method_v2_delete_surrounding_text delete;
};

struct wyo_input_method_v2 {
	struct wl_resource *resource;

	struct wyo_seat *seat;
	struct wyo_seat_client *seat_client;

	struct wyo_input_method_v2_state pending;
	struct wyo_input_method_v2_state current;
	bool active; // pending compositor-side state
	bool client_active; // state known to the client
	uint32_t current_serial; // received in last commit call

	struct wl_list popup_surfaces;
	struct wyo_input_method_keyboard_grab_v2 *keyboard_grab;

	struct wl_list link;

	struct {
		struct wl_signal commit;
		struct wl_signal new_popup_surface; // struct wlr_input_popup_surface_v2
		struct wl_signal grab_keyboard; // struct wyo_input_method_keyboard_grab_v2
		struct wl_signal destroy;
	} events;


		struct wl_listener seat_client_destroy;
	};

struct wlr_input_popup_surface_v2 {
	struct wl_resource *resource;
	struct wyo_input_method_v2 *input_method;
	struct wl_list link;

	struct wyo_surface *surface;

	struct {
		struct wl_signal destroy;
	} events;

	void *data;
};

struct wyo_input_method_keyboard_grab_v2 {
	struct wl_resource *resource;
	struct wyo_input_method_v2 *input_method;
	struct wlr_keyboard *keyboard;

	struct {
		struct wl_signal destroy; // struct wyo_input_method_keyboard_grab_v2
	} events;


		struct wl_listener keyboard_keymap;
		struct wl_listener keyboard_repeat_info;
		struct wl_listener keyboard_destroy;
	};

struct wyo_input_method_manager_v2 {
	struct wl_global *global;
	struct wl_list input_methods; // struct wyo_input_method_v2.link

	struct {
		struct wl_signal new_input_method; // struct wyo_input_method_v2
		struct wl_signal destroy;
	} events;


		struct wl_listener display_destroy;
	};

struct wyo_input_method_manager_v2 *wyo_input_method_manager_v2_create(
	struct wl_display *display);
void input_method_bridge_init(struct Server *server);
void input_method_bridge_set_managers(
	struct wyo_input_method_manager_v2 *im_manager,
	struct wyo_text_input_manager_v3 *ti_manager);

void wyo_input_method_v2_send_activate(
	struct wyo_input_method_v2 *input_method);
void wyo_input_method_v2_send_deactivate(
	struct wyo_input_method_v2 *input_method);
void wyo_input_method_v2_send_surrounding_text(
	struct wyo_input_method_v2 *input_method, const char *text,
	uint32_t cursor, uint32_t anchor);
void wyo_input_method_v2_send_content_type(
	struct wyo_input_method_v2 *input_method, uint32_t hint,
	uint32_t purpose);
void wyo_input_method_v2_send_text_change_cause(
	struct wyo_input_method_v2 *input_method, uint32_t cause);
void wyo_input_method_v2_send_done(struct wyo_input_method_v2 *input_method);
void wyo_input_method_v2_send_unavailable(
	struct wyo_input_method_v2 *input_method);

/**
 * Get a struct wlr_input_popup_surface_v2 from a struct wyo_surface.
 *
 * Returns NULL if the surface has a different role or if the input popup
 * surface has been destroyed.
 */
struct wlr_input_popup_surface_v2 *wlr_input_popup_surface_v2_try_from_wlr_surface(
	struct wyo_surface *surface);

void wlr_input_popup_surface_v2_send_text_input_rectangle(
    struct wlr_input_popup_surface_v2 *popup_surface, struct wlr_box *sbox);

void wyo_input_method_keyboard_grab_v2_send_key(
	struct wyo_input_method_keyboard_grab_v2 *keyboard_grab,
	uint32_t time, uint32_t key, uint32_t state);
void wyo_input_method_keyboard_grab_v2_send_modifiers(
	struct wyo_input_method_keyboard_grab_v2 *keyboard_grab,
	struct wlr_keyboard_modifiers *modifiers);
void wyo_input_method_keyboard_grab_v2_set_keyboard(
	struct wyo_input_method_keyboard_grab_v2 *keyboard_grab,
	struct wlr_keyboard *keyboard);
void wyo_input_method_keyboard_grab_v2_destroy(
	struct wyo_input_method_keyboard_grab_v2 *keyboard_grab);



#define DATA_DEVICE_ALL_ACTIONS (WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY | \
	WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE | \
	WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK)

struct wlr_client_data_source {
	struct wyo_data_source source;
	struct wyo_data_source_impl impl;
	struct wl_resource *resource;
	bool finalized;
};

extern const struct wyo_surface_role drag_icon_surface_role;

struct wyo_data_offer *data_offer_create(struct wl_resource *device_resource,
	struct wyo_data_source *source, enum wyo_data_offer_type type);
void data_offer_update_action(struct wyo_data_offer *offer);
void data_offer_destroy(struct wyo_data_offer *offer);

struct wlr_client_data_source *client_data_source_create(
	struct wl_client *client, uint32_t version, uint32_t id,
	struct wl_list *resource_list);
struct wlr_client_data_source *client_data_source_from_resource(
	struct wl_resource *resource);
void data_source_notify_finish(struct wyo_data_source *source);

struct wyo_seat_client *seat_client_from_data_device_resource(
	struct wl_resource *resource);
/**
 * Creates a new wl_data_offer if there is a wl_data_source currently set as
 * the seat selection and sends it to the seat client, followed by the
 * wl_data_device.selection() event.  If there is no current selection, the
 * wl_data_device.selection() event will carry a NULL wl_data_offer.  If the
 * client does not have a wl_data_device for the seat nothing will be done.
 */
void seat_client_send_selection(struct wyo_seat_client *seat_client);

/* Input device types, ported in-tree from wlroots 0.20.2 (MIT). */
struct wlr_keyboard *wyo_keyboard_from_input_device( struct wlr_input_device *input_device);
bool wyo_keyboard_set_keymap(struct wlr_keyboard *kb, struct xkb_keymap *keymap);
bool wyo_keyboard_keymaps_match(struct xkb_keymap *km1, struct xkb_keymap *km2);
uint32_t wlr_keyboard_keysym_to_pointer_button(xkb_keysym_t keysym);
void wlr_keyboard_keysym_to_pointer_motion(xkb_keysym_t keysym, int *dx, int *dy);
void wyo_keyboard_set_repeat_info(struct wlr_keyboard *kb, int32_t rate_hz, int32_t delay_ms);
void wyo_keyboard_led_update(struct wlr_keyboard *keyboard, uint32_t leds);
uint32_t wyo_keyboard_get_modifiers(struct wlr_keyboard *keyboard);
struct wlr_pointer *wyo_pointer_from_input_device( struct wlr_input_device *input_device);
struct wlr_switch *wyo_switch_from_input_device( struct wlr_input_device *input_device);
struct wlr_touch *wyo_touch_from_input_device( struct wlr_input_device *input_device);
struct wlr_tablet_v2_tablet *wlr_tablet_create( struct wlr_tablet_manager_v2 *manager, struct wlr_seat *wlr_seat, struct wlr_input_device *wlr_device);
struct wlr_tablet_v2_tablet_pad *wlr_tablet_pad_create( struct wlr_tablet_manager_v2 *manager, struct wlr_seat *wlr_seat, struct wlr_input_device *wlr_device);
struct wlr_tablet_v2_tablet_tool *wlr_tablet_tool_create( struct wlr_tablet_manager_v2 *manager, struct wlr_seat *wlr_seat, struct wlr_tablet_tool *wlr_tool);
struct wlr_tablet_manager_v2 *wlr_tablet_v2_create(struct wl_display *display);
void wlr_tablet_v2_tablet_tool_notify_proximity_in( struct wlr_tablet_v2_tablet_tool *tool, struct wlr_tablet_v2_tablet *tablet, struct wlr_surface *surface);
void wlr_tablet_v2_tablet_tool_notify_down(struct wlr_tablet_v2_tablet_tool *tool);
void wlr_tablet_v2_tablet_tool_notify_up(struct wlr_tablet_v2_tablet_tool *tool);
void wlr_tablet_v2_tablet_tool_notify_motion( struct wlr_tablet_v2_tablet_tool *tool, double x, double y);
void wlr_tablet_v2_tablet_tool_notify_pressure( struct wlr_tablet_v2_tablet_tool *tool, double pressure);
void wlr_tablet_v2_tablet_tool_notify_distance( struct wlr_tablet_v2_tablet_tool *tool, double distance);
void wlr_tablet_v2_tablet_tool_notify_tilt( struct wlr_tablet_v2_tablet_tool *tool, double x, double y);
void wlr_tablet_v2_tablet_tool_notify_rotation( struct wlr_tablet_v2_tablet_tool *tool, double degrees);
void wlr_tablet_v2_tablet_tool_notify_slider( struct wlr_tablet_v2_tablet_tool *tool, double position);
void wlr_tablet_v2_tablet_tool_notify_wheel( struct wlr_tablet_v2_tablet_tool *tool, double degrees, int32_t clicks);
void wlr_tablet_v2_tablet_tool_notify_proximity_out( struct wlr_tablet_v2_tablet_tool *tool);
void wlr_tablet_v2_tablet_tool_notify_button( struct wlr_tablet_v2_tablet_tool *tool, uint32_t button, enum zwp_tablet_pad_v2_button_state state);
void wlr_tablet_tool_v2_start_grab(struct wlr_tablet_v2_tablet_tool *tool, struct wlr_tablet_tool_v2_grab *grab);
void wlr_tablet_tool_v2_end_grab(struct wlr_tablet_v2_tablet_tool *tool);
void wlr_tablet_tool_v2_start_implicit_grab(struct wlr_tablet_v2_tablet_tool *tool);
bool wlr_tablet_tool_v2_has_implicit_grab( struct wlr_tablet_v2_tablet_tool *tool);
uint32_t wlr_tablet_v2_tablet_pad_notify_enter( struct wlr_tablet_v2_tablet_pad *pad, struct wlr_tablet_v2_tablet *tablet, struct wlr_surface *surface);
void wlr_tablet_v2_tablet_pad_notify_button( struct wlr_tablet_v2_tablet_pad *pad, size_t button, uint32_t time, enum zwp_tablet_pad_v2_button_state state);
void wlr_tablet_v2_tablet_pad_notify_strip( struct wlr_tablet_v2_tablet_pad *pad, uint32_t strip, double position, bool finger, uint32_t time);
void wlr_tablet_v2_tablet_pad_notify_ring( struct wlr_tablet_v2_tablet_pad *pad, uint32_t ring, double position, bool finger, uint32_t time);
uint32_t wlr_tablet_v2_tablet_pad_notify_leave( struct wlr_tablet_v2_tablet_pad *pad, struct wlr_surface *surface);
uint32_t wlr_tablet_v2_tablet_pad_notify_mode( struct wlr_tablet_v2_tablet_pad *pad, size_t group, uint32_t mode, uint32_t time);
void wlr_tablet_v2_end_grab(struct wlr_tablet_v2_tablet_pad *pad);
void wlr_tablet_v2_start_grab(struct wlr_tablet_v2_tablet_pad *pad, struct wlr_tablet_pad_v2_grab *grab);
void wyo_keyboard_init(struct wlr_keyboard *keyboard, const struct wlr_keyboard_impl *impl, const char *name);
void wyo_keyboard_finish(struct wlr_keyboard *keyboard);
void wyo_keyboard_notify_key(struct wlr_keyboard *keyboard, struct wlr_keyboard_key_event *event);
void wyo_keyboard_notify_modifiers(struct wlr_keyboard *keyboard, uint32_t mods_depressed, uint32_t mods_latched, uint32_t mods_locked, uint32_t group);
void wyo_pointer_init(struct wlr_pointer *pointer, const struct wlr_pointer_impl *impl, const char *name);
void wyo_pointer_finish(struct wlr_pointer *pointer);
void wyo_pointer_notify_button(struct wlr_pointer *pointer, struct wlr_pointer_button_event *event);
void wyo_switch_init(struct wlr_switch *switch_device, const struct wlr_switch_impl *impl, const char *name);
void wyo_switch_finish(struct wlr_switch *switch_device);
void wyo_touch_init(struct wlr_touch *touch, const struct wlr_touch_impl *impl, const char *name);
void wyo_touch_finish(struct wlr_touch *touch);
void wyo_tablet_pad_init(struct wlr_tablet_pad *pad, const struct wlr_tablet_pad_impl *impl, const char *name);
void wyo_tablet_pad_finish(struct wlr_tablet_pad *pad);
void wyo_tablet_init(struct wlr_tablet *tablet, const struct wlr_tablet_impl *impl, const char *name);
void wyo_tablet_finish(struct wlr_tablet *tablet);
struct wlr_tablet *wyo_tablet_from_input_device(struct wlr_input_device *dev);;
struct wlr_tablet_pad *wyo_tablet_pad_from_input_device(struct wlr_input_device *dev);;

/* Tablet v2 protocol (zwp_tablet_manager_v2), implemented in input.c */
struct wlr_tablet_manager_v2 *wyo_tablet_v2_create(struct wl_display *display);
struct wlr_tablet_v2_tablet *wyo_tablet_create(struct wlr_tablet_manager_v2 *manager,
	struct wyo_seat *seat, struct wlr_input_device *device);
struct wlr_tablet_v2_tablet_pad *wyo_tablet_pad_create(struct wlr_tablet_manager_v2 *manager,
	struct wyo_seat *seat, struct wlr_input_device *device);
struct wlr_tablet_v2_tablet_tool *wyo_tablet_tool_create(struct wlr_tablet_manager_v2 *manager,
	struct wyo_seat *seat, struct wlr_tablet_tool *tool);
void wyo_tablet_v2_tablet_tool_notify_proximity_in(struct wlr_tablet_v2_tablet_tool *tool,
	struct wlr_tablet_v2_tablet *tablet, struct wyo_surface *surface);
void wyo_tablet_v2_tablet_tool_notify_proximity_out(struct wlr_tablet_v2_tablet_tool *tool);
void wyo_tablet_v2_tablet_tool_notify_down(struct wlr_tablet_v2_tablet_tool *tool);
void wyo_tablet_v2_tablet_tool_notify_up(struct wlr_tablet_v2_tablet_tool *tool);
void wyo_tablet_v2_tablet_tool_notify_motion(struct wlr_tablet_v2_tablet_tool *tool, double x, double y);
void wyo_tablet_v2_tablet_tool_notify_pressure(struct wlr_tablet_v2_tablet_tool *tool, double pressure);
void wyo_tablet_v2_tablet_tool_notify_distance(struct wlr_tablet_v2_tablet_tool *tool, double distance);
void wyo_tablet_v2_tablet_tool_notify_tilt(struct wlr_tablet_v2_tablet_tool *tool, double x, double y);
void wyo_tablet_v2_tablet_tool_notify_rotation(struct wlr_tablet_v2_tablet_tool *tool, double degrees);
void wyo_tablet_v2_tablet_tool_notify_slider(struct wlr_tablet_v2_tablet_tool *tool, double position);
void wyo_tablet_v2_tablet_tool_notify_wheel(struct wlr_tablet_v2_tablet_tool *tool, double degrees, int32_t clicks);
void wyo_tablet_v2_tablet_tool_notify_button(struct wlr_tablet_v2_tablet_tool *tool, uint32_t button,
	enum zwp_tablet_pad_v2_button_state state);
void wyo_tablet_tool_v2_start_implicit_grab(struct wlr_tablet_v2_tablet_tool *tool);
uint32_t wyo_tablet_v2_tablet_pad_notify_enter(struct wlr_tablet_v2_tablet_pad *pad,
	struct wlr_tablet_v2_tablet *tablet, struct wyo_surface *surface);
uint32_t wyo_tablet_v2_tablet_pad_notify_leave(struct wlr_tablet_v2_tablet_pad *pad, struct wyo_surface *surface);
void wyo_tablet_v2_tablet_pad_notify_button(struct wlr_tablet_v2_tablet_pad *pad, size_t button,
	uint32_t time, enum zwp_tablet_pad_v2_button_state state);
void wyo_tablet_v2_tablet_pad_notify_ring(struct wlr_tablet_v2_tablet_pad *pad,
	uint32_t ring, double position, bool finger, uint32_t time);
void wyo_tablet_v2_tablet_pad_notify_strip(struct wlr_tablet_v2_tablet_pad *pad,
	uint32_t strip, double position, bool finger, uint32_t time);

bool wyo_wlr_xcursor_manager_load(struct wlr_xcursor_manager *manager, float scale);
struct wlr_xcursor *wyo_wlr_xcursor_manager_get_xcursor(struct wlr_xcursor_manager *manager, const char *name, float scale);
struct wlr_buffer *wyo_wlr_xcursor_image_get_buffer(struct wlr_xcursor_image *image);
#endif
