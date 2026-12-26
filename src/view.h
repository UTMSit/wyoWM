#ifndef VIEW_H
#define VIEW_H

#include <stdbool.h>
#include <wayland-server.h>
#include "server.h"
#include "input.h"
#include "render.h"
#include "xdg-shell-protocol.h"
#include "xdg-decoration-unstable-v1-protocol.h"
#include "fractional-scale-v1-protocol.h"
#include "xdg-toplevel-icon-v1-protocol.h"
#define WYO_HAS_FOREIGN_TOPLEVEL 1
#include "wlr-foreign-toplevel-management-unstable-v1-protocol.h"
#include "animation.h"

#if __has_include(<wlr/xwayland.h>)
#include <wlr/xwayland.h>
#ifndef WYO_HAS_XWAYLAND
#define WYO_HAS_XWAYLAND 1
#endif
#endif

struct Server;
struct Workspace;

typedef enum {
    VIEW_TYPE_XDG,
    VIEW_TYPE_XWAYLAND
} ViewType;

typedef struct View {
    struct Server *server;
    struct Output *output;
    struct Workspace *workspace;
    ViewType type;
    struct wyo_scene_tree *root_tree;
    struct wyo_scene_tree *scene_tree;
    struct wyo_scene_rect *border[4];
    struct wyo_scene_rect *border_backdrop;
    struct wl_listener scene_node_destroy;
    struct wl_list link;

    int x;
    int y;
    int width;
    int height;

    /* Client size hints (0 = unset). */
    int min_width;
    int min_height;
    int max_width;
    int max_height;

    int target_x;
    int target_y;
    int target_width;
    int target_height;

    int saved_x;
    int saved_y;
    int saved_width;
    int saved_height;
    bool saved_tiled;

    bool mapped;
    bool tiled;
    bool floating;
    bool fullscreen;
    bool urgent;
    bool dragging;
    bool sticky;
    bool closing;
    bool degenerate_hidden;
    struct Output *closing_output;
    struct wlr_buffer *close_buffer;
    struct wyo_scene_buffer *closing_scene;

    AnimatedValue opacity;
    AnimatedValue anim_x;
    AnimatedValue anim_y;
    AnimatedValue anim_w;
    AnimatedValue anim_h;
    AnimatedValue anim_scale;

    union {
        struct {
            struct wyo_xdg_surface *xdg_surface;
            struct wyo_xdg_toplevel *toplevel;
            struct wl_listener map;
            struct wl_listener unmap;
            struct wl_listener commit;
            struct wl_listener destroy;
         	struct wl_listener toplevel_destroy;
			struct wl_listener request_fullscreen;
			struct wl_listener request_minimize;
			struct wl_listener request_show_window_menu;
			struct wl_listener request_move;
            struct wl_listener request_resize;
            struct wl_listener new_popup;
            struct wl_listener surface_destroy;
            bool listeners_initialized;
        } xdg;

        #if defined(WYO_HAS_XWAYLAND)
        struct {
            struct wyo_xwayland_surface *xsurface;
            struct wl_listener associate;
            struct wl_listener dissociate;
            struct wl_listener request_configure;
            struct wl_listener request_activate;
            struct wl_listener request_close;
            struct wl_listener request_fullscreen;
            struct wl_listener request_minimize;
            struct wl_listener request_sticky;
            struct wl_listener request_above;
            struct wl_listener request_below;
            struct wl_listener request_skip_taskbar;
            struct wl_listener request_skip_pager;
            struct wl_listener request_demands_attention;
            struct wl_listener destroy;
            struct wl_listener map;
            struct wl_listener unmap;
            struct wl_listener commit;
        } xwayland;
        #endif
    };

    struct wyo_xdg_toplevel_decoration *decoration;
    bool decoration_mode_set;
    struct wl_listener decoration_destroy;
    struct wl_listener decoration_request_mode;
    AnimatedValue border_blend;
    bool minimized;
    bool demands_attention;
#if defined(WYO_HAS_FOREIGN_TOPLEVEL)
    struct wyo_foreign_toplevel_handle_v1 *foreign_handle;
    struct wlr_ext_foreign_toplevel_handle_v1 *extlist_handle;
    struct wyo_output *foreign_output;
    bool foreign_activated;
    bool foreign_maximized;
    bool foreign_fullscreen;
    bool foreign_minimized;
    struct wl_listener foreign_activate;
    struct wl_listener foreign_close;
    struct wl_listener foreign_set_fullscreen;
    struct wl_listener foreign_set_maximized;
    struct wl_listener foreign_set_minimized;
    struct wl_listener foreign_destroy;
#endif
    struct wl_listener set_title;
    struct wl_listener set_app_id;
} View;

View *view_create_xdg(struct Server *server, struct wyo_xdg_surface *xdg_surface, struct wyo_xdg_toplevel *toplevel);
void view_destroy(View *view);
void view_set_minimized(View *view, bool minimized);
void view_set_geometry(View *view, int x, int y, int width, int height);
void view_update_size_hints(View *view);
const char *view_app_id(View *view);
void view_set_opacity(View *view, double opacity);
void view_apply_opacity(View *view);
void view_focus(View *view);
void view_unfocus(View *view);
void view_close(View *view);
void view_cleanup_for_shutdown(View *view);
void view_toggle_fullscreen(View *view);
void view_center(View *view);
void view_move_by(View *view, int dx, int dy);
void view_refresh_decorations(View *view);
void view_set_demands_attention(View *view, bool want);
void view_update_scene_parent(View *view);
bool view_frame_update(View *view, int64_t now_ms);
void view_foreign_sync(View *view);
void view_apply_window_rules(View *view);
void wyo_viewporter_create(struct wl_display *display);
void wyo_tearing_control_manager_create(struct wl_display *display, uint32_t version);
#if defined(WYO_HAS_XWAYLAND)
View *view_create_xwayland(struct Server *server, struct wyo_xwayland_surface *xsurface);
#endif
struct wyo_xdg_shell {
	struct wl_global *global;
	uint32_t version;
	struct wl_list clients;
	struct wl_list popup_grabs;
	uint32_t ping_timeout;

	struct {
		struct wl_signal new_surface; // struct wyo_xdg_surface
		struct wl_signal new_toplevel; // struct wyo_xdg_toplevel
		struct wl_signal new_popup; // struct wyo_xdg_popup
		struct wl_signal destroy;
	} events;

	void *data;


		struct wl_listener display_destroy;
	};

struct wyo_xdg_client {
	struct wyo_xdg_shell *shell;
	struct wl_resource *resource;
	struct wl_client *client;
	struct wl_list surfaces;

	struct wl_list link; // wyo_xdg_shell.clients

	uint32_t ping_serial;
	struct wl_event_source *ping_timer;
};

struct wyo_xdg_positioner_rules {
	struct wlr_box anchor_rect;
	enum xdg_positioner_anchor anchor;
	enum xdg_positioner_gravity gravity;
	enum xdg_positioner_constraint_adjustment constraint_adjustment;

	bool reactive;

	bool has_parent_configure_serial;
	uint32_t parent_configure_serial;

	struct {
		int32_t width, height;
	} size, parent_size;

	struct {
		int32_t x, y;
	} offset;
};

struct wyo_xdg_positioner {
	struct wl_resource *resource;
	struct wyo_xdg_positioner_rules rules;
};

struct wyo_xdg_popup_state {
	// Position of the popup relative to the upper left corner of
	// the window geometry of the parent surface
	struct wlr_box geometry;

	bool reactive;
};

enum wyo_xdg_popup_configure_field {
	WYO_XDG_POPUP_CONFIGURE_REPOSITION_TOKEN = 1 << 0,
};

struct wyo_xdg_popup_configure {
	uint32_t fields; // enum wyo_xdg_popup_configure_field
	struct wlr_box geometry;
	struct wyo_xdg_positioner_rules rules;
	uint32_t reposition_token;
};

struct wyo_xdg_popup {
	struct wyo_xdg_surface *base;
	struct wl_list link;

	struct wl_resource *resource;
	struct wyo_surface *parent;
	struct wyo_seat *seat;

	struct wyo_xdg_popup_configure scheduled;

	struct wyo_xdg_popup_state current, pending;

	struct {
		struct wl_signal destroy;

		struct wl_signal reposition;
	} events;

	struct wl_list grab_link; // wyo_xdg_popup_grab.popups


		struct wyo_surface_synced synced;
	};

// each seat gets a popup grab
struct wyo_xdg_popup_grab {
	struct wl_client *client;
	struct wyo_seat_pointer_grab pointer_grab;
	struct wyo_seat_keyboard_grab keyboard_grab;
	struct wyo_seat_touch_grab touch_grab;
	struct wyo_seat *seat;
	struct wl_list popups;
	struct wl_list link; // wyo_xdg_shell.popup_grabs


		struct wl_listener seat_destroy;
	};

enum wyo_xdg_surface_role {
	WYO_XDG_SURFACE_ROLE_NONE,
	WYO_XDG_SURFACE_ROLE_TOPLEVEL,
	WYO_XDG_SURFACE_ROLE_POPUP,
};

struct wyo_xdg_toplevel_state {
	bool maximized, fullscreen, resizing, activated, suspended;
	uint32_t tiled; // enum wlr_edges
	uint32_t constrained; // enum wlr_edges
	int32_t width, height;
	int32_t max_width, max_height;
	int32_t min_width, min_height;
};

enum wyo_xdg_toplevel_wm_capabilities {
	WYO_XDG_TOPLEVEL_WM_CAPABILITIES_WINDOW_MENU = 1 << 0,
	WYO_XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE = 1 << 1,
	WYO_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN = 1 << 2,
	WYO_XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE = 1 << 3,
};

enum wyo_xdg_toplevel_configure_field {
	WYO_XDG_TOPLEVEL_CONFIGURE_BOUNDS = 1 << 0,
	WYO_XDG_TOPLEVEL_CONFIGURE_WM_CAPABILITIES = 1 << 1,
};

/**
 * State set in an toplevel configure sequence.
 */
struct wyo_xdg_toplevel_configure {
	// Bitmask of optional fields which are set
	uint32_t fields; // enum wyo_xdg_toplevel_configure_field

	// The following fields must always be set to reflect the current state
	bool maximized, fullscreen, resizing, activated, suspended;
	uint32_t tiled; // enum wlr_edges
	uint32_t constrained; // enum wlr_edges
	int32_t width, height;

	// Only for WYO_XDG_TOPLEVEL_CONFIGURE_BOUNDS
	struct {
		int32_t width, height;
	} bounds;
	// Only for WYO_XDG_TOPLEVEL_CONFIGURE_WM_CAPABILITIES
	uint32_t wm_capabilities; // enum wyo_xdg_toplevel_wm_capabilities
};

struct wyo_xdg_toplevel_requested {
	bool maximized, minimized, fullscreen;
	struct wyo_output *fullscreen_output;


		struct wl_listener fullscreen_output_destroy;
	};

struct wyo_xdg_toplevel {
	struct wl_resource *resource;
	struct wyo_xdg_surface *base;

	struct wyo_xdg_toplevel *parent;

	struct wyo_xdg_toplevel_state current, pending;

	// Properties to be sent to the client in the next configure event.
	struct wyo_xdg_toplevel_configure scheduled;

	// Properties that the client has requested. Intended to be checked
	// by the compositor on surface map and state change requests (such as
	// xdg_toplevel.set_fullscreen) and handled accordingly.
	struct wyo_xdg_toplevel_requested requested;

	char *title;
	char *app_id;
	char *tag;
	char *description;
	struct wlr_xdg_dialog_v1 *dialog;

	struct {
		struct wl_signal destroy;

		// Note: as per xdg-shell protocol, the compositor has to
		// handle state requests by sending a configure event,
		// even if it didn't actually change the state. Therefore,
		// every compositor implementing xdg-shell support *must*
		// listen to these signals and schedule a configure event
		// immediately or at some time in the future; not doing so
		// is a protocol violation.
		struct wl_signal request_maximize;
		struct wl_signal request_fullscreen;

		struct wl_signal request_minimize;
		struct wl_signal request_move;
		struct wl_signal request_resize;
		struct wl_signal request_show_window_menu;
		struct wl_signal set_parent;
		struct wl_signal set_title;
		struct wl_signal set_app_id;
		struct wl_signal set_tag;
		struct wl_signal set_description;
	} events;


		struct wyo_surface_synced synced;

		struct wl_listener parent_unmap;
	};

struct wyo_xdg_surface_configure {
	struct wyo_xdg_surface *surface;
	struct wl_list link; // wyo_xdg_surface.configure_list
	uint32_t serial;

	union {
		struct wyo_xdg_toplevel_configure *toplevel_configure;
		struct wyo_xdg_popup_configure *popup_configure;
	};
};

enum wyo_xdg_surface_state_field {
	WYO_XDG_SURFACE_STATE_WINDOW_GEOMETRY = 1 << 0,
};

struct wyo_xdg_surface_state {
	uint32_t committed; // enum wyo_xdg_surface_state_field

	struct wlr_box geometry;

	uint32_t configure_serial;
};

/**
 * An xdg-surface is a user interface element requiring management by the
 * compositor. An xdg-surface alone isn't useful, a role should be assigned to
 * it in order to map it.
 */
struct wyo_xdg_surface {
	struct wyo_xdg_client *client;
	struct wl_resource *resource;
	struct wyo_surface *surface;
	struct wl_list link; // wyo_xdg_client.surfaces

	/**
	 * The lifetime-bound role of the xdg_surface. WYO_XDG_SURFACE_ROLE_NONE
	 * if the role was never set.
	 */
	enum wyo_xdg_surface_role role;
	/**
	 * The role object representing the role. NULL if the object was destroyed.
	 */
	struct wl_resource *role_resource;

	// NULL if the role resource is inert
	union {
		struct wyo_xdg_toplevel *toplevel;
		struct wyo_xdg_popup *popup;
	};

	struct wl_list popups; // wyo_xdg_popup.link

	bool configured;
	struct wl_event_source *configure_idle;
	uint32_t scheduled_serial;
	struct wl_list configure_list;

	struct wyo_xdg_surface_state current, pending;

	// Whether the surface is ready to receive configure events
	bool initialized;
	// Whether the latest commit is an initial commit
	bool initial_commit;

	struct wlr_box geometry;

	struct {
		struct wl_signal destroy;
		struct wl_signal ping_timeout;
		struct wl_signal new_popup;

		// for protocol extensions
		struct wl_signal configure; // struct wyo_xdg_surface_configure
		struct wl_signal ack_configure; // struct wyo_xdg_surface_configure
	} events;

	void *data;


		struct wyo_surface_synced synced;

		struct wl_listener role_resource_destroy;
	};

struct wyo_xdg_toplevel_move_event {
	struct wyo_xdg_toplevel *toplevel;
	struct wyo_seat_client *seat;
	uint32_t serial;
};

struct wyo_xdg_toplevel_resize_event {
	struct wyo_xdg_toplevel *toplevel;
	struct wyo_seat_client *seat;
	uint32_t serial;
	uint32_t edges;
};

struct wyo_xdg_toplevel_show_window_menu_event {
	struct wyo_xdg_toplevel *toplevel;
	struct wyo_seat_client *seat;
	uint32_t serial;
	int32_t x, y;
};

/**
 * Create the xdg_wm_base global with the specified version.
 */
struct wyo_xdg_shell *wyo_xdg_shell_create(struct wl_display *display,
	uint32_t version);

/** Get the corresponding struct wyo_xdg_surface from a resource.
 *
 * Aborts if the resource doesn't have the correct type. Returns NULL if the
 * resource is inert.
 */
struct wyo_xdg_surface *wyo_xdg_surface_from_resource(
		struct wl_resource *resource);

/** Get the corresponding struct wyo_xdg_popup from a resource.
 *
 * Aborts if the resource doesn't have the correct type. Returns NULL if the
 * resource is inert.
 */
struct wyo_xdg_popup *wyo_xdg_popup_from_resource(
		struct wl_resource *resource);

/** Get the corresponding struct wyo_xdg_toplevel from a resource.
 *
 * Aborts if the resource doesn't have the correct type. Returns NULL if the
 * resource is inert.
 */
struct wyo_xdg_toplevel *wyo_xdg_toplevel_from_resource(
		struct wl_resource *resource);

/** Get the corresponding struct wyo_xdg_positioner from a resource.
 *
 * Aborts if the resource doesn't have the correct type.
 */
struct wyo_xdg_positioner *wyo_xdg_positioner_from_resource(
		struct wl_resource *resource);

/**
 * Send a ping to the surface. If the surface does not respond in a reasonable
 * amount of time, the ping_timeout event will be emitted.
 */
void wyo_xdg_surface_ping(struct wyo_xdg_surface *surface);

/**
 * Configure the toplevel. Returns the associated configure serial.
 */
uint32_t wyo_xdg_toplevel_configure(struct wyo_xdg_toplevel *toplevel,
		const struct wyo_xdg_toplevel_configure *configure);

/**
 * Request that this toplevel surface be the given size. Returns the associated
 * configure serial.
 */
uint32_t wyo_xdg_toplevel_set_size(struct wyo_xdg_toplevel *toplevel,
		int32_t width, int32_t height);

/**
 * Request that this toplevel show itself in an activated or deactivated
 * state. Returns the associated configure serial.
 */
uint32_t wyo_xdg_toplevel_set_activated(struct wyo_xdg_toplevel *toplevel,
		bool activated);

/**
 * Request that this toplevel consider itself maximized or not
 * maximized. Returns the associated configure serial.
 */
uint32_t wyo_xdg_toplevel_set_maximized(struct wyo_xdg_toplevel *toplevel,
		bool maximized);

/**
 * Request that this toplevel consider itself fullscreen or not
 * fullscreen. Returns the associated configure serial.
 */
uint32_t wyo_xdg_toplevel_set_fullscreen(struct wyo_xdg_toplevel *toplevel,
		bool fullscreen);

/**
 * Request that this toplevel consider itself to be resizing or not
 * resizing. Returns the associated configure serial.
 */
uint32_t wyo_xdg_toplevel_set_resizing(struct wyo_xdg_toplevel *toplevel,
		bool resizing);

/**
 * Request that this toplevel consider itself in a tiled layout and some
 * edges are adjacent to another part of the tiling grid. `tiled_edges` is a
 * bitfield of enum wlr_edges. Returns the associated configure serial.
 */
uint32_t wyo_xdg_toplevel_set_tiled(struct wyo_xdg_toplevel *toplevel,
		uint32_t tiled_edges);

/**
 * Configure the recommended bounds for the client's window geometry size.
 * Returns the associated configure serial.
 */
uint32_t wyo_xdg_toplevel_set_bounds(struct wyo_xdg_toplevel *toplevel,
		int32_t width, int32_t height);

/**
 * Configure the window manager capabilities for this toplevel. `caps` is a
 * bitfield of `enum wyo_xdg_toplevel_wm_capabilities`. Returns the associated
 * configure serial.
 */
uint32_t wyo_xdg_toplevel_set_wm_capabilities(struct wyo_xdg_toplevel *toplevel,
		uint32_t caps);

/**
 * Request that this toplevel consider itself suspended or not
 * suspended. Returns the associated configure serial.
 */
uint32_t wyo_xdg_toplevel_set_suspended(struct wyo_xdg_toplevel *toplevel,
		bool suspended);

/**
 * Request that this toplevel consider itself constrained and doesn't attempt to
 * resize from some edges. `constrained_edges` is a bitfield of enum wlr_edges.
 * Returns the associated configure serial.
 */
uint32_t wyo_xdg_toplevel_set_constrained(struct wyo_xdg_toplevel *toplevel,
		uint32_t constrained_edges);

/**
 * Request that this toplevel closes.
 */
void wyo_xdg_toplevel_send_close(struct wyo_xdg_toplevel *toplevel);

/**
 * Sets the parent of this toplevel. Parent can be NULL.
 *
 * Returns true on success, false if setting the parent would create a loop.
 */
bool wyo_xdg_toplevel_set_parent(struct wyo_xdg_toplevel *toplevel,
	struct wyo_xdg_toplevel *parent);

/**
 * Notify the client that the popup has been dismissed and destroy the
 * struct wyo_xdg_popup, rendering the resource inert.
 */
void wyo_xdg_popup_destroy(struct wyo_xdg_popup *popup);

/**
 * Get the position for this popup in the surface parent's coordinate system.
 */
void wyo_xdg_popup_get_position(struct wyo_xdg_popup *popup,
		double *popup_sx, double *popup_sy);

/**
 * Returns true if a positioner is complete.
 */
bool wyo_xdg_positioner_is_complete(struct wyo_xdg_positioner *positioner);

/**
 * Get the geometry based on positioner rules.
 */
void wyo_xdg_positioner_rules_get_geometry(
		const struct wyo_xdg_positioner_rules *rules, struct wlr_box *box);

/**
 * Unconstrain the box from the constraint area according to positioner rules.
 */
void wyo_xdg_positioner_rules_unconstrain_box(
		const struct wyo_xdg_positioner_rules *rules,
		const struct wlr_box *constraint, struct wlr_box *box);

/**
 * Convert the given coordinates in the popup coordinate system to the toplevel
 * surface coordinate system.
 */
void wyo_xdg_popup_get_toplevel_coords(struct wyo_xdg_popup *popup,
		int popup_sx, int popup_sy, int *toplevel_sx, int *toplevel_sy);

/**
 * Set the geometry of this popup to unconstrain it according to its
 * xdg-positioner rules. The box should be in the popup's root toplevel parent
 * surface coordinate system.
 */
void wyo_xdg_popup_unconstrain_from_box(struct wyo_xdg_popup *popup,
		const struct wlr_box *toplevel_space_box);

/**
 * Find a surface within this xdg-surface tree at the given surface-local
 * coordinates. Returns the surface and coordinates in the leaf surface
 * coordinate system or NULL if no surface is found at that location.
 */
struct wyo_surface *wyo_xdg_surface_surface_at(
		struct wyo_xdg_surface *surface, double sx, double sy,
		double *sub_x, double *sub_y);

/**
 * Find a surface within this xdg-surface's popup tree at the given
 * surface-local coordinates. Returns the surface and coordinates in the leaf
 * surface coordinate system or NULL if no surface is found at that location.
 */
struct wyo_surface *wyo_xdg_surface_popup_surface_at(
		struct wyo_xdg_surface *surface, double sx, double sy,
		double *sub_x, double *sub_y);

/**
 * Get a struct wyo_xdg_surface from a struct wyo_surface.
 *
 * Returns NULL if the surface doesn't have the xdg_surface role or
 * if the xdg_surface has been destroyed.
 */
struct wyo_xdg_surface *wyo_xdg_surface_try_from_wlr_surface(struct wyo_surface *surface);

/**
 * Get a struct wyo_xdg_toplevel from a struct wyo_surface.
 *
 * Returns NULL if the surface doesn't have the xdg_surface role, the
 * xdg_surface is not a toplevel, or the xdg_surface/xdg_toplevel objects have
 * been destroyed.
 */
struct wyo_xdg_toplevel *wyo_xdg_toplevel_try_from_wlr_surface(struct wyo_surface *surface);

/**
 * Get a struct wyo_xdg_popup from a struct wyo_surface.
 *
 * Returns NULL if the surface doesn't have the xdg_surface role, the
 * xdg_surface is not a popup, or the xdg_surface/xdg_popup objects have
 * been destroyed.
 */
struct wyo_xdg_popup *wyo_xdg_popup_try_from_wlr_surface(struct wyo_surface *surface);

/**
 * Call `iterator` on each mapped surface and popup in the xdg-surface tree
 * (whether or not this xdg-surface is mapped), with the surface's position
 * relative to the root xdg-surface. The function is called from root to leaves
 * (in rendering order).
 */
void wyo_xdg_surface_for_each_surface(struct wyo_xdg_surface *surface,
		wyo_surface_iterator_func_t iterator, void *user_data);

/**
 * Call `iterator` on each mapped popup's surface and popup's subsurface in the
 * xdg-surface tree (whether or not this xdg-surface is mapped), with the
 * surfaces's position relative to the root xdg-surface. The function is called
 * from root to leaves (in rendering order).
 */
void wyo_xdg_surface_for_each_popup_surface(struct wyo_xdg_surface *surface,
		wyo_surface_iterator_func_t iterator, void *user_data);

/**
 * Schedule a surface configuration. This should only be called by protocols
 * extending the shell.
 */
uint32_t wyo_xdg_surface_schedule_configure(struct wyo_xdg_surface *surface);



enum wyo_xdg_toplevel_decoration_mode {
	WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_NONE = 0,
	WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE = 1,
	WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE = 2,
};

struct wyo_xdg_decoration_manager {
	struct wl_global *global;
	struct wl_list decorations; // wyo_xdg_toplevel_decoration.link

	struct {
		struct wl_signal new_toplevel_decoration; // struct wyo_xdg_toplevel_decoration
		struct wl_signal destroy;
	} events;

	void *data;


		struct wl_listener display_destroy;
	};

struct wyo_xdg_toplevel_decoration_configure {
	struct wl_list link; // wyo_xdg_toplevel_decoration.configure_list
	struct wyo_xdg_surface_configure *surface_configure;
	enum wyo_xdg_toplevel_decoration_mode mode;
};

struct wyo_xdg_toplevel_decoration_state {
	enum wyo_xdg_toplevel_decoration_mode mode;
};

struct wyo_xdg_toplevel_decoration {
	struct wl_resource *resource;
	struct wyo_xdg_toplevel *toplevel;
	struct wyo_xdg_decoration_manager *manager;
	struct wl_list link; // wyo_xdg_decoration_manager.link

	struct wyo_xdg_toplevel_decoration_state current, pending;

	enum wyo_xdg_toplevel_decoration_mode scheduled_mode;
	enum wyo_xdg_toplevel_decoration_mode requested_mode;

	struct wl_list configure_list; // wyo_xdg_toplevel_decoration_configure.link

	struct {
		struct wl_signal destroy;
		struct wl_signal request_mode;
	} events;

	void *data;


		struct wl_listener toplevel_destroy;
		struct wl_listener surface_configure;
		struct wl_listener surface_ack_configure;

		struct wyo_surface_synced synced;
	};

struct wyo_xdg_decoration_manager *
	wyo_xdg_decoration_manager_create(struct wl_display *display);

uint32_t wyo_xdg_toplevel_decoration_set_mode(
	struct wyo_xdg_toplevel_decoration *decoration,
	enum wyo_xdg_toplevel_decoration_mode mode);


struct wyo_foreign_toplevel_manager_v1 {
	struct wl_event_loop *event_loop;
	struct wl_global *global;
	struct wl_list resources; // wl_resource_get_link()
	struct wl_list toplevels; // wyo_foreign_toplevel_handle_v1.link

	struct {
		struct wl_signal destroy;
	} events;

	void *data;


		struct wl_listener display_destroy;
	};

enum wyo_foreign_toplevel_handle_v1_state {
	WYO_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED = (1 << 0),
	WYO_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED = (1 << 1),
	WYO_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED = (1 << 2),
	WYO_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN = (1 << 3),
};

struct wyo_foreign_toplevel_handle_v1_output {
	struct wl_list link; // wyo_foreign_toplevel_handle_v1.outputs
	struct wyo_output *output;
	struct wyo_foreign_toplevel_handle_v1 *toplevel;


		struct wl_listener output_bind;
		struct wl_listener output_destroy;
	};

struct wyo_foreign_toplevel_handle_v1 {
	struct wyo_foreign_toplevel_manager_v1 *manager;
	struct wl_list resources;
	struct wl_list link;
	struct wl_event_source *idle_source;

	char *title;
	char *app_id;
	struct wyo_foreign_toplevel_handle_v1 *parent;
	struct wl_list outputs; // wyo_foreign_toplevel_v1_output.link
	uint32_t state; // enum wyo_foreign_toplevel_v1_state

	struct {
		// struct wyo_foreign_toplevel_handle_v1_maximized_event
		struct wl_signal request_maximize;
		// struct wyo_foreign_toplevel_handle_v1_minimized_event
		struct wl_signal request_minimize;
		// struct wyo_foreign_toplevel_handle_v1_activated_event
		struct wl_signal request_activate;
		// struct wyo_foreign_toplevel_handle_v1_fullscreen_event
		struct wl_signal request_fullscreen;
		struct wl_signal request_close;

		// struct wyo_foreign_toplevel_handle_v1_set_rectangle_event
		struct wl_signal set_rectangle;
		struct wl_signal destroy;
	} events;

	void *data;
};

struct wyo_foreign_toplevel_handle_v1_maximized_event {
	struct wyo_foreign_toplevel_handle_v1 *toplevel;
	bool maximized;
};

struct wyo_foreign_toplevel_handle_v1_minimized_event {
	struct wyo_foreign_toplevel_handle_v1 *toplevel;
	bool minimized;
};

struct wyo_foreign_toplevel_handle_v1_activated_event {
	struct wyo_foreign_toplevel_handle_v1 *toplevel;
	struct wyo_seat *seat;
};

struct wyo_foreign_toplevel_handle_v1_fullscreen_event {
	struct wyo_foreign_toplevel_handle_v1 *toplevel;
	bool fullscreen;
	struct wyo_output *output;
};

struct wyo_foreign_toplevel_handle_v1_set_rectangle_event {
	struct wyo_foreign_toplevel_handle_v1 *toplevel;
	struct wyo_surface *surface;
	int32_t x, y, width, height;
};

struct wyo_foreign_toplevel_manager_v1 *wyo_foreign_toplevel_manager_v1_create(
	struct wl_display *display);

struct wyo_foreign_toplevel_handle_v1 *wyo_foreign_toplevel_handle_v1_create(
	struct wyo_foreign_toplevel_manager_v1 *manager);
/**
 * Destroy the given toplevel handle, sending the closed event to any
 * client. Also, if the destroyed toplevel is set as a parent of any
 * other valid toplevel, clients still holding a handle to both are
 * sent a parent signal with NULL parent. If this is not desired, the
 * caller should ensure that any child toplevels are destroyed before
 * the parent.
 */
void wyo_foreign_toplevel_handle_v1_destroy(
	struct wyo_foreign_toplevel_handle_v1 *toplevel);

void wyo_foreign_toplevel_handle_v1_set_title(
	struct wyo_foreign_toplevel_handle_v1 *toplevel, const char *title);
void wyo_foreign_toplevel_handle_v1_set_app_id(
	struct wyo_foreign_toplevel_handle_v1 *toplevel, const char *app_id);

void wyo_foreign_toplevel_handle_v1_output_enter(
	struct wyo_foreign_toplevel_handle_v1 *toplevel, struct wyo_output *output);
void wyo_foreign_toplevel_handle_v1_output_leave(
	struct wyo_foreign_toplevel_handle_v1 *toplevel, struct wyo_output *output);

void wyo_foreign_toplevel_handle_v1_set_maximized(
	struct wyo_foreign_toplevel_handle_v1 *toplevel, bool maximized);
void wyo_foreign_toplevel_handle_v1_set_minimized(
	struct wyo_foreign_toplevel_handle_v1 *toplevel, bool minimized);
void wyo_foreign_toplevel_handle_v1_set_activated(
	struct wyo_foreign_toplevel_handle_v1 *toplevel, bool activated);
void wyo_foreign_toplevel_handle_v1_set_fullscreen(
	struct wyo_foreign_toplevel_handle_v1* toplevel, bool fullscreen);

/**
 * Set the parent of a toplevel. If the parent changed from its previous
 * value, also sends a parent event to all clients that hold handles to
 * both toplevel and parent (no message is sent to clients that have
 * previously destroyed their parent handle). NULL is allowed as the
 * parent, meaning no parent exists.
 */
void wyo_foreign_toplevel_handle_v1_set_parent(
	struct wyo_foreign_toplevel_handle_v1 *toplevel,
	struct wyo_foreign_toplevel_handle_v1 *parent);




struct wyo_surface;

struct wyo_fractional_scale_manager_v1 {
	struct wl_global *global;

	struct {
		struct wl_signal destroy;
	} events;


		struct wl_listener display_destroy;
	};

void wyo_fractional_scale_v1_notify_scale(
		struct wyo_surface *surface, double scale);

struct wyo_fractional_scale_manager_v1 *wyo_fractional_scale_manager_v1_create(
		struct wl_display *display, uint32_t version);


struct wyo_xdg_toplevel_icon_manager_v1 {
	struct wl_global *global;

	struct wl_list resources;

	int *sizes;
	size_t n_sizes;

	struct {
		struct wl_signal set_icon; // struct wyo_xdg_toplevel_icon_manager_v1_set_icon_event
		struct wl_signal destroy;
	} events;


		struct wl_listener display_destroy;
	};

struct wyo_xdg_toplevel_icon_manager_v1_set_icon_event {
	struct wyo_xdg_toplevel *toplevel;

	// Must be referenced to be used after the event is emitted
	struct wyo_xdg_toplevel_icon_v1 *icon; // May be NULL
};

struct wyo_xdg_toplevel_icon_v1_buffer {
	struct wlr_buffer *buffer;
	int scale;

	struct wl_list link; // wyo_xdg_toplevel_icon_v1.buffers
};

struct wyo_xdg_toplevel_icon_v1 {
	char *name; // May be NULL
	struct wl_list buffers; // wyo_xdg_toplevel_icon_v1_buffer.link


		int n_refs;
		bool immutable;
	};

struct wyo_xdg_toplevel_icon_manager_v1 *wyo_xdg_toplevel_icon_manager_v1_create(
		struct wl_display *display, uint32_t version);

/**
 * Set icon size preferences.
 *
 * The list may be empty.
 */
void wyo_xdg_toplevel_icon_manager_v1_set_sizes(struct wyo_xdg_toplevel_icon_manager_v1 *manager,
		int *sizes, size_t n_sizes);

/**
 * Reference an icon.
 */
struct wyo_xdg_toplevel_icon_v1 *wyo_xdg_toplevel_icon_v1_ref(
		struct wyo_xdg_toplevel_icon_v1 *icon);

/**
 * Unreference an icon. When the icon reference count reaches 0, it is destroyed.
 */
void wyo_xdg_toplevel_icon_v1_unref(struct wyo_xdg_toplevel_icon_v1 *icon);

#endif
