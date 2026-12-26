#ifndef SERVER_H
#define SERVER_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>
#include <xcb/xcb.h>
#include <xcb/render.h>
#include <xcb/xfixes.h>
#include <xcb/res.h>
#include <xcb/composite.h>
#include <wlr/backend.h>
#include <wlr/config.h>
#include <wlr/backend/interface.h>
#include <wlr/backend/drm.h>
#include <wlr/backend/libinput.h>
#include <wlr/backend/multi.h>
#include <wlr/backend/wayland.h>
#include "drm-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "linux-drm-syncobj-v1-client-protocol.h"
#include "pointer-gestures-unstable-v1-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "xdg-activation-v1-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "tablet-v2-client-protocol.h"
#include "viewporter-client-protocol.h"


#include <wlr/backend/headless.h>
#include <libdisplay-info/info.h>
#include <libdisplay-info/edid.h>
#include <libdisplay-info/cvt.h>
#include <drm_fourcc.h>
#include <libseat.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_switch.h>
#include <wlr/types/wlr_touch.h>
#include <wlr/types/wlr_tablet_pad.h>
#include <wlr/types/wlr_tablet_v2.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/interfaces/wlr_pointer.h>
#include <wlr/interfaces/wlr_switch.h>
#include <wlr/interfaces/wlr_touch.h>
#include <wlr/interfaces/wlr_tablet_pad.h>
#include <wlr/interfaces/wlr_tablet_tool.h>
#include <libudev.h>
#include <libinput.h>
#include <wlr/backend/session.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include "output.h"
#include "render.h"
#include "cursor-shape-v1-protocol.h"


#if __has_include(<wlr/xwayland.h>)
#include <wlr/xwayland.h>
#define WYO_HAS_XWAYLAND 1
#endif


#include "ipc.h"
#include "workspace.h"
#include "ext_workspace.h"
#include "config.h"
#include "xdg-activation-v1-protocol.h"
typedef struct View View;
typedef struct Output Output;
#include "output.h"
#include "layout.h"
#include "workspace.h"

struct Server;
struct View;
struct WyoXCursorManager;
struct wyo_pointer_constraints_v1;
struct WyoRelativePointerManager;
struct wyo_surface;
struct WyoLayerShell;
struct wlr_buffer;
struct wyo_drag;

struct View *output_fullscreen_view(struct Output *output);

typedef struct DragState {
    bool active;
    bool move;
    bool resize;
    bool resize_left;
    bool resize_right;
    bool resize_top;
    bool resize_bottom;
    bool restore_tiled;
    bool tiled_resize;
    struct View *view;
    struct Output *output;
    double grab_x;
    double grab_y;
    double last_x;
    double last_y;
    int orig_x;
    int orig_y;
    int orig_width;
    int orig_height;
    /* Sub-pixel leftovers so slow drags are not lost to truncation. */
    double resize_acc_x;
    double resize_acc_y;
} DragState;

typedef struct PopupSurface {
    struct wyo_surface *surface;
    struct wl_listener destroy;
    struct wl_list link;
} PopupSurface;

typedef struct Server {
    struct wl_display *display;
    char socket_name[64];
    struct wl_event_loop *loop;
    struct wlr_backend *backend;
    struct wlr_session *session;
    struct wlr_renderer *renderer;
    struct wlr_allocator *allocator;
    struct wyo_compositor *compositor;
    struct wyo_subcompositor *subcompositor;
    struct wyo_data_device_manager *data_device_manager;
    struct wyo_output_layout *output_layout;
    struct wyo_scene *scene;
    struct wyo_scene_tree *scene_tree;
    struct wyo_scene_tree *view_tree;
    struct wyo_scene_tree *tiled_tree;
    struct wyo_scene_tree *floating_tree;
    struct wyo_scene_tree *layer_tree;
    struct wyo_scene_tree *fullscreen_tree;
    struct wyo_scene_output_layout *scene_layout;
    struct wyo_scene_rect *background;
    struct wyo_xdg_shell *xdg_shell;
    struct wyo_seat *seat;
    struct wyo_cursor *cursor;
    struct WyoXCursorManager *xcursor_manager;
    struct wlr_keyboard *active_keyboard;
    struct xkb_context *xkb_context;
    struct xkb_keymap *xkb_keymap;
    struct wyo_xdg_activation_v1 *xdg_activation;
    struct WyoRelativePointerManager *relative_pointer_manager;
    struct wlr_tablet_manager_v2 *tablet_manager;
    struct wlr_virtual_keyboard_manager_v1 *virtual_keyboard_manager;
    struct wlr_virtual_pointer_manager_v1 *virtual_pointer_manager;
    struct wlr_ext_data_control_manager_v1 *ext_data_control_manager;
    struct wlr_output_power_manager_v1 *output_power_manager;
    struct wlr_session_lock_manager_v1 *session_lock_manager;
    struct wlr_session_lock_v1 *session_lock;
    struct wyo_scene_tree *lock_tree;
    struct wl_list lock_scene_surfaces;
    bool locked;
    View *prev_focused_view;
    struct wl_listener session_lock_new_lock;
    struct wl_listener session_lock_new_surface;
    struct wl_listener session_lock_unlock;
    struct wl_listener session_lock_destroy;
    struct wl_listener output_power_set_mode;
    struct wl_listener new_virtual_keyboard;
    struct wyo_pointer_constraints_v1 *pointer_constraints;
    struct wl_listener new_constraint;
    struct wl_listener xdg_activation_request_activate;
    struct wl_list outputs;
    struct wl_list views;
    struct wl_list workspaces;
    struct wl_list keyboards;
    struct wl_list layer_surfaces;
    struct wl_list popup_surfaces;
    View *focused_view;
    struct wyo_surface *focused_surface;
    struct wl_listener focused_surface_destroy;
    /*
     * Topmost mapped X11 popup menu view. While set, clicks are delivered
     * to it like an X pointer grab would, so it can dismiss itself.
     */
    View *x11_popup_view;
    Output *active_output;
    DragState drag;
    bool shutting_down;
    struct wl_listener new_output;
    struct wl_listener new_toplevel;
    struct wl_listener new_input;
    struct wl_listener new_layer_surface;
    struct wl_listener cursor_motion;
    struct wl_listener cursor_motion_absolute;
    struct wl_listener cursor_button;
    struct wl_listener cursor_axis;
    IPCServer ipc;
    struct WyoLayerShell *layer_shell;
    struct wyo_xdg_output_manager_v1 *xdg_output_manager;
    struct wyo_foreign_toplevel_manager_v1 *foreign_toplevel_manager;
    struct wlr_ext_foreign_toplevel_list_v1 *ext_foreign_toplevel_list;
    struct wyo_xdg_decoration_manager *xdg_decoration_manager;
#if defined(WYO_HAS_XWAYLAND)
    struct wyo_xwayland *xwayland;
    struct wl_listener xwayland_ready;
    struct wl_listener xwayland_new_surface;
    struct wl_listener xwayland_destroy;
#endif
    struct wl_listener new_xdg_decoration;
    struct wl_listener request_set_selection;
    struct wl_listener request_set_primary_selection;
    struct wl_listener request_set_cursor;
    struct wl_listener request_start_drag;
    struct wl_listener start_drag;
    struct wl_listener drag_focus;
    struct wl_listener drag_motion;
    struct wl_listener drag_drop;
    struct wl_listener drag_destroy;
    struct wyo_scene_tree *drag_icon_tree;
    bool dnd_active;
    bool cursor_hidden;
    bool cursor_restore_pending;
    bool client_cursor_hidden;
    int64_t client_cursor_hidden_time;
    struct wyo_pointer_constraint_v1 *active_constraint;
    struct wlr_cursor_shape_manager_v1 *cursor_shape_manager;
    struct wl_listener request_set_cursor_shape;
    struct wl_listener constraint_destroy;
    struct wyo_drag *dnd_drag;
    struct wlr_ext_workspace_manager_v1 *ext_workspace_manager;
    struct wlr_ext_workspace_group_handle_v1 *ext_workspace_group;
    struct wl_listener ext_workspace_commit;
    struct wl_listener ext_workspace_destroy_listener;
    struct wyo_output_manager_v1 *output_manager;
    struct wl_listener output_manager_apply;
    struct wl_listener output_manager_test;
    struct wl_listener output_manager_destroy;
    Config config;
    int reload_fd;
    struct wl_event_source *reload_source;
    struct wl_event_source *trim_timer;
    uint64_t last_heap_trim_ms;
    struct wlr_buffer *wallpaper_buffer;
    int wallpaper_width;
    int wallpaper_height;
} Server;

bool server_init(Server *server);
void server_run(Server *server);
void server_destroy(Server *server);
void server_view_mapped(Server *server, View *view);
void server_view_unmapped(Server *server, View *view);
void server_view_destroyed(Server *server, View *view);
void server_focus_view(struct Server *server, View *view);
void server_focus_surface(struct Server *server, struct wyo_surface *surface);
void server_arrange(struct Server *server);
void server_reload_config(struct Server *server);
void server_xwayland_update_cursor(struct Server *server);
void server_update_output_manager_config(struct Server *server);
void server_apply_output_rules(struct Server *server);


struct wyo_xdg_activation_token_v1 {
	struct wyo_xdg_activation_v1 *activation;
	// The source surface that created the token.
	struct wyo_surface *surface; // can be NULL
	struct wyo_seat *seat; // can be NULL
	// The serial for the input event that created the token.
	uint32_t serial; // invalid if seat is NULL
	// The application ID to be activated. This is just a hint.
	char *app_id; // can be NULL
	struct wl_list link; // wyo_xdg_activation_v1.tokens

	void *data;

	struct {
		struct wl_signal destroy;
	} events;


		char *token;
		struct wl_resource *resource; // can be NULL
		struct wl_event_source *timeout; // can be NULL

		struct wl_listener seat_destroy;
		struct wl_listener surface_destroy;
	};

struct wyo_xdg_activation_v1 {
	struct wl_global *global;
	uint32_t token_timeout_msec; // token timeout in milliseconds (0 to disable)

	struct wl_list tokens; // wyo_xdg_activation_token_v1.link

	struct {
		struct wl_signal destroy;
		struct wl_signal request_activate; // struct wyo_xdg_activation_v1_request_activate_event
		struct wl_signal new_token; // struct wyo_xdg_activation_token_v1
	} events;


		struct wl_display *display;

		struct wl_listener display_destroy;
	};

struct wyo_xdg_activation_v1_request_activate_event {
	struct wyo_xdg_activation_v1 *activation;
	// The token used to request activation.
	struct wyo_xdg_activation_token_v1 *token;
	// The surface requesting for activation.
	struct wyo_surface *surface;
};

struct wyo_xdg_activation_v1 *wyo_xdg_activation_v1_create(
	struct wl_display *display);

struct wyo_xdg_activation_token_v1 *wyo_xdg_activation_token_v1_create(
		struct wyo_xdg_activation_v1 *activation);

void wyo_xdg_activation_token_v1_destroy(
		struct wyo_xdg_activation_token_v1 *token);

struct wyo_xdg_activation_token_v1 *wyo_xdg_activation_v1_find_token(
		struct wyo_xdg_activation_v1 *activation, const char *token_str);

// Get a string suitable for exporting to launched clients
const char *wyo_xdg_activation_token_v1_get_name(
		struct wyo_xdg_activation_token_v1 *token);

// Add a token to the pool of known tokens
struct wyo_xdg_activation_token_v1 *wyo_xdg_activation_v1_add_token(
		struct wyo_xdg_activation_v1 *activation, const char *token_str);


struct wyo_surface;

enum wyo_surface_state_field {
	WYO_SURFACE_STATE_BUFFER = 1 << 0,
	WYO_SURFACE_STATE_SURFACE_DAMAGE = 1 << 1,
	WYO_SURFACE_STATE_BUFFER_DAMAGE = 1 << 2,
	WYO_SURFACE_STATE_OPAQUE_REGION = 1 << 3,
	WYO_SURFACE_STATE_INPUT_REGION = 1 << 4,
	WYO_SURFACE_STATE_TRANSFORM = 1 << 5,
	WYO_SURFACE_STATE_SCALE = 1 << 6,
	WYO_SURFACE_STATE_FRAME_CALLBACK_LIST = 1 << 7,
	WYO_SURFACE_STATE_VIEWPORT = 1 << 8,
	WYO_SURFACE_STATE_OFFSET = 1 << 9,
};

struct wyo_surface_state {
	uint32_t committed; // enum wyo_surface_state_field
	// Sequence number of the surface state. Incremented on each commit, may
	// overflow.
	uint32_t seq;

	struct wlr_buffer *buffer;
	int32_t dx, dy; // relative to previous position
	pixman_region32_t surface_damage, buffer_damage; // clipped to bounds
	pixman_region32_t opaque, input;
	enum wl_output_transform transform;
	int32_t scale;
	struct wl_list frame_callback_list; // wl_resource

	int width, height; // in surface-local coordinates
	int buffer_width, buffer_height;

	struct wl_list subsurfaces_below;
	struct wl_list subsurfaces_above;

	/**
	 * The viewport is applied after the surface transform and scale.
	 *
	 * If has_src is true, the surface content is cropped to the provided
	 * rectangle. If has_dst is true, the surface content is scaled to the
	 * provided rectangle.
	 */
	struct {
		bool has_src, has_dst;
		// In coordinates after scale/transform are applied, but before the
		// destination rectangle is applied
		struct wlr_fbox src;
		int dst_width, dst_height; // in surface-local coordinates
	} viewport;

	// Number of locks that prevent this surface state from being committed.
	size_t cached_state_locks;
	struct wl_list cached_state_link; // wyo_surface.cached

	// Sync'ed object states, one per struct wyo_surface_synced
	struct wl_array synced; // void *
};

struct wyo_surface_role {
	const char *name;
	/**
	 * If true, the role isn't represented by any object.
	 * For example, this applies to cursor surfaces.
	 */
	bool no_object;
	/**
	 * Called when the client sends the wl_surface.commit request. May be NULL.
	 * Typically used to check that the pending state is valid, and send
	 * protocol errors if not.
	 *
	 * If the role is represented by an object, this is only called if
	 * such object exists.
	 */
	void (*client_commit)(struct wyo_surface *surface);
	/**
	 * Called when a new surface state is committed. May be NULL.
	 *
	 * If the role is represented by an object, this is only called if
	 * such object exists.
	 */
	void (*commit)(struct wyo_surface *surface);
	/**
	 * Called when the surface is mapped. May be NULL.
	 *
	 * If the role is represented by an object, this is only called if
	 * such object exists.
	 */
	void (*map)(struct wyo_surface *surface);
	/**
	 * Called when the surface is unmapped. May be NULL.
	 *
	 * If the role is represented by an object, this is only called if
	 * such object exists.
	 */
	void (*unmap)(struct wyo_surface *surface);
	/**
	 * Called when the object representing the role is destroyed. May be NULL.
	 */
	void (*destroy)(struct wyo_surface *surface);
};

struct wyo_surface_output {
	struct wyo_surface *surface;
	struct wyo_output *output;

	struct wl_list link; // wyo_surface.current_outputs


		struct wl_listener bind;
		struct wl_listener destroy;

		bool suspended;
	};

struct wyo_surface {
	struct wl_resource *resource;
	struct wyo_compositor *compositor;
	/**
	 * The surface's buffer, if any. A surface has an attached buffer when it
	 * commits with a non-null buffer in its pending state. A surface will not
	 * have a buffer if it has never committed one, has committed a null buffer,
	 * or something went wrong with uploading the buffer.
	 */
	struct wlr_client_buffer *buffer;
	/**
	 * The last commit's buffer damage, in buffer-local coordinates. This
	 * contains both the damage accumulated by the client via
	 * `wyo_surface_state.surface_damage` and `wyo_surface_state.buffer_damage`.
	 * If the buffer has been resized, the whole buffer is damaged.
	 *
	 * This region needs to be scaled and transformed into output coordinates,
	 * just like the buffer's texture. In addition, if the buffer has shrunk the
	 * old size needs to be damaged and if the buffer has moved the old and new
	 * positions need to be damaged.
	 */
	pixman_region32_t buffer_damage;
	/**
	 * The current opaque region, in surface-local coordinates. It is clipped to
	 * the surface bounds. If the surface's buffer is using a fully opaque
	 * format, this is set to the whole surface.
	 */
	pixman_region32_t opaque_region;
	/* ext-background-effect blur region (surface-local, double-buffered).
	 * bg_blur_counted tracks the process-wide counter in server.c that
	 * gates the blur path when no config blur rules exist. */
	pixman_region32_t bg_blur_current;
	pixman_region32_t bg_blur_pending;
	bool bg_blur_has_pending;
	bool bg_blur_counted;
	void *bg_effect;
	/**
	 * The current input region, in surface-local coordinates. It is clipped to
	 * the surface bounds.
	 *
	 * If the protocol states that the input region is ignored, this is empty.
	 */
	pixman_region32_t input_region;
	/**
	 * `current` contains the current, committed surface state. `pending`
	 * accumulates state changes from the client between commits and shouldn't
	 * be accessed by the compositor directly.
	 */
	struct wyo_surface_state current, pending;

	struct wl_list cached; // wyo_surface_state.cached_link

	/**
	 * Whether the surface is ready to be displayed.
	 */
	bool mapped;

	/**
	 * The lifetime-bound role of the surface. NULL if the role was never set.
	 */
	const struct wyo_surface_role *role;

	/**
	 * The role object representing the role. NULL if the role isn't
	 * represented by any object or the object was destroyed.
	 */
	struct wl_resource *role_resource;

	struct {
		/**
		 * Signals that the client has sent a wl_surface.commit request.
		 *
		 * The state to be committed can be accessed in wyo_surface.pending.
		 *
		 * The commit may not be applied immediately, in which case it's marked
		 * as "cached" and put into a queue. See wyo_surface_lock_pending().
		 */
		struct wl_signal client_commit;
		/**
		 * Signals that a commit has been applied.
		 *
		 * The new state can be accessed in wyo_surface.current.
		 */
		struct wl_signal commit;

		/**
		 * Signals that the surface has a non-null buffer committed and is
		 * ready to be displayed.
		 */
		struct wl_signal map;
		/**
		 * Signals that the surface shouldn't be displayed anymore. This can
		 * happen when a null buffer is committed, the associated role object
		 * is destroyed, or when the role-specific conditions for the surface
		 * to be mapped no longer apply.
		 */
		struct wl_signal unmap;

		/**
		 * Signals that a new child sub-surface has been added.
		 *
		 * Note: unlike other new_* signals, new_subsurface is emitted when
		 * the subsurface is added to the parent surface's current state,
		 * not when the object is created.
		 */
		struct wl_signal new_subsurface; // struct wyo_subsurface

		/**
		 * Signals that the surface is being destroyed.
		 */
		struct wl_signal destroy;
	} events;

	struct wl_list current_outputs; // wyo_surface_output.link

	struct wlr_addon_set addons;
	void *data;


		struct wl_listener role_resource_destroy;

		struct {
			int32_t scale;
			enum wl_output_transform transform;
			int width, height;
			int buffer_width, buffer_height;
		} previous;

		bool unmap_commit;

		bool opaque;

		bool handling_commit;
		bool pending_rejected;

		int32_t preferred_buffer_scale;
		bool preferred_buffer_transform_sent;
		enum wl_output_transform preferred_buffer_transform;

		struct wl_list synced; // wyo_surface_synced.link
		size_t synced_len;

		struct wl_resource *pending_buffer_resource;
		struct wl_listener pending_buffer_resource_destroy;
	};

struct wlr_renderer;

struct wyo_compositor {
	struct wl_global *global;
	struct wlr_renderer *renderer; // may be NULL

	struct {
		struct wl_signal new_surface;
		struct wl_signal destroy;
	} events;


		struct wl_listener display_destroy;
		struct wl_listener renderer_destroy;
	};

typedef void (*wyo_surface_iterator_func_t)(struct wyo_surface *surface,
	int sx, int sy, void *data);

/**
 * Set the lifetime role for this surface.
 *
 * If the surface already has a different role and/or has a role object set,
 * the function fails and sends an error to the client.
 *
 * Returns true on success, false otherwise.
 */
bool wyo_bg_blur_any(void);
void wyo_background_effect_create(struct wl_display *display);

bool wyo_surface_set_role(struct wyo_surface *surface, const struct wyo_surface_role *role,
	struct wl_resource *error_resource, uint32_t error_code);

/**
 * Set the role object for this surface. The surface must have a role and
 * no already set role object.
 *
 * When the resource is destroyed, the surface is unmapped,
 * wyo_surface_role.destroy is called and the role object is unset.
 */
void wyo_surface_set_role_object(struct wyo_surface *surface, struct wl_resource *role_resource);

/**
 * Map the surface. If the surface is already mapped, this is no-op.
 *
 * This function must only be used by surface role implementations.
 */
void wyo_surface_map(struct wyo_surface *surface);

/**
 * Unmap the surface. If the surface is already unmapped, this is no-op.
 *
 * This function must only be used by surface role implementations.
 */
void wyo_surface_unmap(struct wyo_surface *surface);

/**
 * Mark the pending state of a surface as rejected due to a protocol violation,
 * preventing it from being cached or committed.
 *
 * This function must only be used while processing a commit request.
 */
void wyo_surface_reject_pending(struct wyo_surface *surface, struct wl_resource *resource,
	uint32_t code, const char *msg, ...);

/**
 * Whether or not this surface currently has an attached buffer. A surface has
 * an attached buffer when it commits with a non-null buffer in its pending
 * state. A surface will not have a buffer if it has never committed one or has
 * committed a null buffer.
 */
bool wyo_surface_has_buffer(struct wyo_surface *surface);

/**
 * Check whether this surface state has an attached buffer.
 *
 * A surface has an attached buffer when the client commits with a non-null
 * buffer. A surface will not have a buffer if the client never committed one,
 * or committed a null buffer.
 *
 * Note that wyo_surface_state.buffer may be NULL even if this function returns
 * true: the buffer field is reset after commit, to allow the buffer to be
 * released to the client. Additionally, the buffer import or upload may fail.
 */
bool wyo_surface_state_has_buffer(const struct wyo_surface_state *state);

/**
 * Get the texture of the buffer currently attached to this surface. Returns
 * NULL if no buffer is currently attached or if something went wrong with
 * uploading the buffer.
 */
struct wlr_texture *wyo_surface_get_texture(struct wyo_surface *surface);

/**
 * Get the root of the subsurface tree for this surface.
 * May return the same surface passed if that surface is the root.
 * Never returns NULL.
 */
struct wyo_surface *wyo_surface_get_root_surface(struct wyo_surface *surface);

/**
 * Check if the surface accepts input events at the given surface-local
 * coordinates. Does not check the surface's subsurfaces.
 */
bool wyo_surface_point_accepts_input(struct wyo_surface *surface,
		double sx, double sy);

/**
 * Find a surface in this surface's tree that accepts input events and has all
 * parents mapped (except this surface, which can be unmapped) at the given
 * surface-local coordinates. Returns the surface and coordinates in the leaf
 * surface coordinate system or NULL if no surface is found at that location.
 */
struct wyo_surface *wyo_surface_surface_at(struct wyo_surface *surface,
		double sx, double sy, double *sub_x, double *sub_y);

/**
 * Notify the client that the surface has entered an output.
 *
 * This is a no-op if the surface has already entered the output.
 */
void wyo_surface_send_enter(struct wyo_surface *surface,
		struct wyo_output *output);

/**
 * Notify the client that the surface has left an output.
 *
 * This is a no-op if the surface has already left the output.
 */
void wyo_surface_send_leave(struct wyo_surface *surface,
		struct wyo_output *output);

/**
 * Complete the queued frame callbacks for this surface.
 *
 * This will send an event to the client indicating that now is a good time to
 * draw its next frame.
 */
void wyo_surface_send_frame_done(struct wyo_surface *surface,
		const struct timespec *when);

/**
 * Get the bounding box that contains the surface and all subsurfaces in
 * surface coordinates.
 * X and y may be negative, if there are subsurfaces with negative position.
 */
void wyo_surface_get_extents(struct wyo_surface *surface, struct wlr_box *box);

/**
 * Get the struct wyo_surface corresponding to a wl_surface resource.
 *
 * This asserts that the resource is a valid wl_surface resource created by
 * wlroots and will never return NULL.
 */
struct wyo_surface *wyo_surface_from_resource(struct wl_resource *resource);

/**
 * Call `iterator` on each mapped surface in the surface tree (whether or not
 * this surface is mapped), with the surface's position relative to the root
 * surface. The function is called from root to leaves (in rendering order).
 */
void wyo_surface_for_each_surface(struct wyo_surface *surface,
	wyo_surface_iterator_func_t iterator, void *user_data);

/**
 * Get the effective surface damage in surface-local coordinate space.
 */
void wyo_surface_get_effective_damage(struct wyo_surface *surface,
	pixman_region32_t *damage);

/**
 * Get the source rectangle describing the region of the buffer that needs to
 * be sampled to render this surface's current state. The box is in
 * buffer-local coordinates.
 *
 * If the viewport's source rectangle is unset, the position is zero and the
 * size is the buffer's.
 */
void wyo_surface_get_buffer_source_box(struct wyo_surface *surface,
	struct wlr_fbox *box);

/**
 * Acquire a lock for the pending surface state.
 *
 * The state won't be committed before the caller releases the lock. Instead,
 * the state becomes cached. The caller needs to use wyo_surface_unlock_cached()
 * to release the lock.
 *
 * Returns a surface commit sequence number for the cached state.
 */
uint32_t wyo_surface_lock_pending(struct wyo_surface *surface);

/**
 * Release a lock for a cached state.
 *
 * Callers should not assume that the cached state will immediately be
 * committed. Another caller may still have an active lock.
 */
void wyo_surface_unlock_cached(struct wyo_surface *surface, uint32_t seq);

/**
 * Set the preferred buffer scale for the surface.
 *
 * This sends an event to the client indicating the preferred scale to use for
 * buffers attached to this surface.
 */
void wyo_surface_set_preferred_buffer_scale(struct wyo_surface *surface,
	int32_t scale);

/**
 * Set the preferred buffer transform for the surface.
 *
 * This sends an event to the client indicating the preferred transform to use
 * for buffers attached to this surface.
 */
void wyo_surface_set_preferred_buffer_transform(struct wyo_surface *surface,
	enum wl_output_transform transform);

struct wyo_surface_synced;

/**
 * Implementation for struct wyo_surface_synced.
 *
 * struct wyo_surface takes care of allocating the sync'ed object state.
 *
 * The only mandatory field is state_size.
 */
struct wyo_surface_synced_impl {
	// Size in bytes of the state struct.
	size_t state_size;
	// Initialize a state. If NULL, this is a no-op.
	void (*init_state)(void *state);
	// Finish a state. If NULL, this is a no-op.
	void (*finish_state)(void *state);
	// Move a state. If NULL, memcpy() is used.
	void (*move_state)(void *dst, void *src);

	// Called when the state is committed. If NULL, this is a no-op.
	// If an object is a surface role object which has state synchronized with
	// the surface state, the role commit hook should be preferred over this.
	void (*commit)(struct wyo_surface_synced *synced);
};

/**
 * An object synchronized with a surface.
 *
 * This is typically used by surface add-ons which integrate with the surface
 * commit mechanism.
 *
 * A sync'ed object maintains state whose lifecycle is managed by
 * struct wyo_surface_synced_impl. Clients make requests to mutate the pending
 * state, then clients commit the pending state via wl_surface.commit. The
 * pending state may become cached, then becomes current when it's applied.
 */
struct wyo_surface_synced {
	struct wyo_surface *surface;
	const struct wyo_surface_synced_impl *impl;
	struct wl_list link; // wyo_surface.synced
	size_t index;
};

/**
 * Initialize a sync'ed object.
 *
 * pending and current must be pointers to the sync'ed object's state. This
 * function will initialize them.
 */
bool wyo_surface_synced_init(struct wyo_surface_synced *synced,
	struct wyo_surface *surface, const struct wyo_surface_synced_impl *impl,
	void *pending, void *current);
/**
 * Finish a sync'ed object.
 *
 * This must be called before the struct wyo_surface is destroyed.
 */
void wyo_surface_synced_finish(struct wyo_surface_synced *synced);
/**
 * Obtain a sync'ed object state.
 */
void *wyo_surface_synced_get_state(struct wyo_surface_synced *synced,
	const struct wyo_surface_state *state);

/**
 * Get a Pixman region from a wl_region resource.
 */
const pixman_region32_t *wyo_region_from_resource(struct wl_resource *resource);

/**
 * Create the wl_compositor global, which can be used by clients to create
 * surfaces and regions.
 *
 * If a renderer is supplied, the compositor will create struct wlr_texture
 * objects from client buffers on surface commit.
 */
struct wyo_compositor *wyo_compositor_create(struct wl_display *display,
	uint32_t version, struct wlr_renderer *renderer);

/**
 * Set the renderer used for creating struct wlr_texture objects from client
 * buffers on surface commit.
 *
 * The renderer may be NULL, in which case no textures are created.
 *
 * Calling this function does not update existing textures, it only affects
 * future surface commits.
 */
void wyo_compositor_set_renderer(struct wyo_compositor *compositor,
	struct wlr_renderer *renderer);


/**
 * The sub-surface state describing the sub-surface's relationship with its
 * parent. Contrary to other states, this one is not applied on surface commit.
 * Instead, it's applied on parent surface commit.
 */
struct wyo_subsurface_parent_state {
	int32_t x, y;
	struct wl_list link;


		struct wyo_surface_synced *synced;
	};

struct wyo_subsurface {
	struct wl_resource *resource;
	struct wyo_surface *surface;
	struct wyo_surface *parent;

	struct wyo_subsurface_parent_state current, pending;

	uint32_t cached_seq;
	bool has_cache;

	bool synchronized;
	bool added;

	struct {
		struct wl_signal destroy;
	} events;

	void *data;


		struct wyo_surface_synced parent_synced;

		struct wl_listener surface_client_commit;
		struct wl_listener parent_destroy;
	};

struct wyo_subcompositor {
	struct wl_global *global;

	struct {
		struct wl_signal destroy;
	} events;


		struct wl_listener display_destroy;
	};

/**
 * Get a struct wyo_subsurface from a struct wyo_surface.
 *
 * Returns NULL if the surface doesn't have the subsurface role or if
 * the subsurface has been destroyed.
 */
struct wyo_subsurface *wyo_subsurface_try_from_wlr_surface(
	struct wyo_surface *surface);

struct wyo_subcompositor *wyo_subcompositor_create(struct wl_display *display);



/**
 * A read-only buffer that holds a data pointer.
 *
 * This is suitable for passing raw pixel data to a function that accepts a
 * wlr_buffer.
 */
struct wlr_readonly_data_buffer {
	struct wlr_buffer base;

	const void *data;
	uint32_t format;
	size_t stride;

	void *saved_data;
};

/**
 * Wraps a read-only data pointer into a wlr_buffer. The data pointer may be
 * accessed until readonly_data_buffer_drop() is called.
 */
struct wlr_readonly_data_buffer *readonly_data_buffer_create(uint32_t format,
		size_t stride, uint32_t width, uint32_t height, const void *data);
/**
 * Drops ownership of the buffer (see wyo_buffer_drop() for more details) and
 * perform a copy of the data pointer if a consumer still has the buffer locked.
 */
bool readonly_data_buffer_drop(struct wlr_readonly_data_buffer *buffer);

struct wlr_dmabuf_buffer {
	struct wlr_buffer base;
	struct wlr_dmabuf_attributes dmabuf;
	bool saved;
};

/**
 * Wraps a DMA-BUF into a wlr_buffer. The DMA-BUF may be accessed until
 * dmabuf_buffer_drop() is called.
 */
struct wlr_dmabuf_buffer *dmabuf_buffer_create(
	struct wlr_dmabuf_attributes *dmabuf);
/**
 * Drops ownership of the buffer (see wyo_buffer_drop() for more details) and
 * takes a reference to the DMA-BUF (by dup'ing its file descriptors) if a
 * consumer still has the buffer locked.
 */
bool dmabuf_buffer_drop(struct wlr_dmabuf_buffer *buffer);

/**
 * Creates a struct wlr_client_buffer from a given struct wlr_buffer by creating
 * a texture from it, and copying its struct wl_resource.
 */
struct wlr_client_buffer *wyo_client_buffer_create(struct wlr_buffer *buffer,
	struct wlr_renderer *renderer);
/**
 * Try to update the buffer's content.
 *
 * Fails if there's more than one reference to the buffer or if the texture
 * isn't mutable.
 */
bool wyo_client_buffer_apply_damage(struct wlr_client_buffer *client_buffer,
	struct wlr_buffer *next, const pixman_region32_t *damage);

/**
 * Return the DRM format of the buffer. If this buffer isn't shared
 * memory or a DMA-BUF, returns DRM_FORMAT_INVALID.
 */
uint32_t buffer_get_drm_format(struct wlr_buffer *buffer);



#define INCR_CHUNK_SIZE (64 * 1024)

#define XDND_VERSION 5

struct wyo_primary_selection_source;

struct wyo_xwm_selection;

struct wyo_drag;
struct wyo_data_source;

struct wyo_xwm_selection_transfer {
	struct wyo_xwm_selection *selection;

	bool incr;
	bool flush_property_on_delete;
	bool property_set;
	struct wl_array source_data;
	int wl_client_fd;
	struct wl_event_source *event_source;
	struct wl_list link;

	// when sending to x11
	xcb_selection_request_event_t request;

	// when receiving from x11
	int property_start;
	xcb_get_property_reply_t *property_reply;
	xcb_window_t incoming_window;
};

struct wyo_xwm_selection {
	struct wyo_xwm *xwm;

	xcb_atom_t atom;
	xcb_window_t window;
	xcb_window_t owner;
	xcb_timestamp_t timestamp;

	struct wl_list incoming;
	struct wl_list outgoing;
};

struct wyo_xwm_selection_transfer *
xwm_selection_find_incoming_transfer_by_window(
	struct wyo_xwm_selection *selection, xcb_window_t window);

void xwm_selection_transfer_remove_event_source(
	struct wyo_xwm_selection_transfer *transfer);
void xwm_selection_transfer_close_wl_client_fd(
	struct wyo_xwm_selection_transfer *transfer);
void xwm_selection_transfer_destroy_property_reply(
	struct wyo_xwm_selection_transfer *transfer);
void xwm_selection_transfer_init(struct wyo_xwm_selection_transfer *transfer,
	struct wyo_xwm_selection *selection);
void xwm_selection_transfer_destroy(
	struct wyo_xwm_selection_transfer *transfer);

void xwm_selection_transfer_destroy_outgoing(
	struct wyo_xwm_selection_transfer *transfer);

xcb_atom_t xwm_mime_type_to_atom(struct wyo_xwm *xwm, char *mime_type);
char *xwm_mime_type_from_atom(struct wyo_xwm *xwm, xcb_atom_t atom);
struct wyo_xwm_selection *xwm_get_selection(struct wyo_xwm *xwm,
	xcb_atom_t selection_atom);

void xwm_send_incr_chunk(struct wyo_xwm_selection_transfer *transfer);
void xwm_handle_selection_request(struct wyo_xwm *xwm,
	xcb_selection_request_event_t *req);
void xwm_handle_selection_destroy_notify(struct wyo_xwm *xwm,
		xcb_destroy_notify_event_t *event);

void xwm_get_incr_chunk(struct wyo_xwm_selection_transfer *transfer);
void xwm_handle_selection_notify(struct wyo_xwm *xwm,
	xcb_selection_notify_event_t *event);
int xwm_handle_xfixes_selection_notify(struct wyo_xwm *xwm,
	xcb_xfixes_selection_notify_event_t *event);
bool data_source_is_xwayland(struct wyo_data_source *wlr_source);
bool primary_selection_source_is_xwayland(
	struct wyo_primary_selection_source *wlr_source);

void xwm_seat_handle_start_drag(struct wyo_xwm *xwm, struct wyo_drag *drag);

void xwm_selection_init(struct wyo_xwm_selection *selection,
	struct wyo_xwm *xwm, xcb_atom_t atom);
void xwm_selection_finish(struct wyo_xwm_selection *selection);


/* This is in xcb/xcb_event.h, but pulling xcb-util just for a constant
 * others redefine anyway is meh
 */
#define XCB_EVENT_RESPONSE_TYPE_MASK (0x7f)

enum atom_name {
	WL_SURFACE_ID,
	WL_SURFACE_SERIAL,
	WM_DELETE_WINDOW,
	WM_PROTOCOLS,
	WM_HINTS,
	WM_NORMAL_HINTS,
	WM_SIZE_HINTS,
	WM_WINDOW_ROLE,
	MOTIF_WM_HINTS,
	UTF8_STRING,
	WM_S0,
	NET_SUPPORTED,
	NET_WM_CM_S0,
	NET_WM_PID,
	NET_WM_NAME,
	NET_WM_STATE,
	NET_WM_STRUT_PARTIAL,
	NET_WM_WINDOW_TYPE,
	NET_WM_ICON,
	WM_TAKE_FOCUS,
	WINDOW,
	NET_ACTIVE_WINDOW,
	NET_CLOSE_WINDOW,
	NET_WM_MOVERESIZE,
	NET_SUPPORTING_WM_CHECK,
	NET_WM_STATE_FOCUSED,
	NET_WM_STATE_MODAL,
	NET_WM_STATE_FULLSCREEN,
	NET_WM_STATE_MAXIMIZED_VERT,
	NET_WM_STATE_MAXIMIZED_HORZ,
	NET_WM_STATE_HIDDEN,
	NET_WM_STATE_STICKY,
	NET_WM_STATE_SHADED,
	NET_WM_STATE_SKIP_TASKBAR,
	NET_WM_STATE_SKIP_PAGER,
	NET_WM_STATE_ABOVE,
	NET_WM_STATE_BELOW,
	NET_WM_STATE_DEMANDS_ATTENTION,
	NET_WM_PING,
	WM_CHANGE_STATE,
	WM_STATE,
	CLIPBOARD,
	PRIMARY,
	WL_SELECTION,
	TARGETS,
	CLIPBOARD_MANAGER,
	INCR,
	TEXT,
	TIMESTAMP,
	DELETE,
	NET_STARTUP_ID,
	NET_STARTUP_INFO,
	NET_STARTUP_INFO_BEGIN,
	NET_WM_WINDOW_OPACITY,
	NET_WM_WINDOW_TYPE_NORMAL,
	NET_WM_WINDOW_TYPE_UTILITY,
	NET_WM_WINDOW_TYPE_TOOLTIP,
	NET_WM_WINDOW_TYPE_DND,
	NET_WM_WINDOW_TYPE_DROPDOWN_MENU,
	NET_WM_WINDOW_TYPE_POPUP_MENU,
	NET_WM_WINDOW_TYPE_COMBO,
	NET_WM_WINDOW_TYPE_MENU,
	NET_WM_WINDOW_TYPE_NOTIFICATION,
	NET_WM_WINDOW_TYPE_SPLASH,
	NET_WM_WINDOW_TYPE_DESKTOP,
	NET_WM_WINDOW_TYPE_DOCK,
	NET_WM_WINDOW_TYPE_TOOLBAR,
	NET_WM_WINDOW_TYPE_DIALOG,
	DND_SELECTION,
	DND_AWARE,
	DND_STATUS,
	DND_POSITION,
	DND_ENTER,
	DND_LEAVE,
	DND_DROP,
	DND_FINISHED,
	DND_PROXY,
	DND_TYPE_LIST,
	DND_ACTION_MOVE,
	DND_ACTION_COPY,
	DND_ACTION_ASK,
	DND_ACTION_PRIVATE,
	NET_CLIENT_LIST,
	NET_CLIENT_LIST_STACKING,
	NET_WORKAREA,
	ATOM_LAST // keep last
};

struct wyo_xwm {
	struct wyo_xwayland *xwayland;
	struct wl_event_source *event_source;
	struct wlr_seat *seat;
	uint32_t ping_timeout;

	xcb_atom_t atoms[ATOM_LAST];
	xcb_connection_t *xcb_conn;
	xcb_screen_t *screen;
	xcb_window_t window;
	xcb_window_t no_focus_window;
	xcb_visualid_t visual_id;
	xcb_colormap_t colormap;
	xcb_render_pictformat_t render_format_id;
	xcb_cursor_t cursor;

	struct wyo_xwm_selection clipboard_selection;
	struct wyo_xwm_selection primary_selection;
	struct wyo_xwm_selection dnd_selection;

	struct wyo_xwayland_surface *focus_surface;
	struct wyo_xwayland_surface *offered_focus;

	// Surfaces in creation order
	struct wl_list surfaces; // wyo_xwayland_surface.link
	// Surfaces in bottom-to-top stacking order, for _NET_CLIENT_LIST_STACKING
	struct wl_list surfaces_in_stack_order; // wyo_xwayland_surface.stack_link
	struct wl_list unpaired_surfaces; // wyo_xwayland_surface.unpaired_link
	struct wl_list pending_startup_ids; // pending_startup_id

	struct wyo_drag *drag;
	struct wyo_xwayland_surface *drag_focus;
	struct wyo_xwayland_surface *drop_focus;

	const xcb_query_extension_reply_t *xfixes;
	const xcb_query_extension_reply_t *xres;
	uint32_t xfixes_major_version;
#if HAVE_XCB_ERRORS
	xcb_errors_context_t *errors_context;
#endif
	unsigned int last_focus_seq;

	struct wl_listener compositor_new_surface;
	struct wl_listener compositor_destroy;
	struct wl_listener shell_v1_new_surface;
	struct wl_listener shell_v1_destroy;
	struct wl_listener seat_set_selection;
	struct wl_listener seat_set_primary_selection;
	struct wl_listener seat_start_drag;
	struct wl_listener seat_drag_focus;
	struct wl_listener seat_drag_motion;
	struct wl_listener seat_drag_drop;
	struct wl_listener seat_drag_destroy;
	struct wl_listener seat_drag_source_destroy;
	struct wl_listener drag_focus_destroy;
	struct wl_listener drop_focus_destroy;
};

// xwm_create takes ownership of wm_fd and will close it under all circumstances.
struct wyo_xwm *xwm_create(struct wyo_xwayland *wyo_xwayland, int wm_fd);

void xwm_destroy(struct wyo_xwm *xwm);

void xwm_set_cursor(struct wyo_xwm *xwm, struct wlr_buffer *buffer,
	int32_t hotspot_x, int32_t hotspot_y);

int xwm_handle_selection_event(struct wyo_xwm *xwm, xcb_generic_event_t *event);
int xwm_handle_selection_client_message(struct wyo_xwm *xwm,
	xcb_client_message_event_t *ev);
void xwm_seat_unlink_drag_handlers(struct wyo_xwm *xwm);

void xwm_set_seat(struct wyo_xwm *xwm, struct wlr_seat *seat);

char *xwm_get_atom_name(struct wyo_xwm *xwm, xcb_atom_t atom);
bool xwm_atoms_contains(struct wyo_xwm *xwm, xcb_atom_t *atoms,
	size_t num_atoms, enum atom_name needle);

xcb_void_cookie_t xwm_send_event_with_size(xcb_connection_t *c,
	uint8_t propagate, xcb_window_t destination,
	uint32_t event_mask, const void *event, uint32_t length);

void xwm_schedule_flush(struct wyo_xwm *xwm);



struct wlr_box;
struct wlr_buffer;
struct wyo_xwm;
struct wyo_data_source;
struct wyo_drag;

/**
 * Xwayland integration.
 *
 * This includes a utility to start and monitor the Xwayland process (see
 * struct wyo_xwayland_server), an implementation of the xwayland_shell_v1
 * Wayland protocol, and a X11 window manager.
 *
 * Compositors are expected to set DISPLAY (see display_name) and listen to the
 * new_surface event.
 *
 * Compositors may want to only expose the xwayland_shell_v1 Wayland global to
 * the Xwayland client. To do so, they can set up a global filter via
 * wl_display_set_global_filter() to ensure the global stored in
 * shell_v1.global is only exposed to the client stored in server.client.
 */
struct wyo_xwayland {
	struct wyo_xwayland_server *server;
	bool own_server;
	struct wyo_xwm *xwm;
	struct wyo_xwayland_shell_v1 *shell_v1;

	// Value the DISPLAY environment variable should be set to by the compositor
	const char *display_name;

	struct wl_display *wl_display;
	struct wyo_compositor *compositor;
	struct wlr_seat *seat;

	struct {
		struct wl_signal destroy;
		struct wl_signal ready;
		struct wl_signal new_surface; // struct wyo_xwayland_surface
		struct wl_signal remove_startup_info; // struct wyo_xwayland_remove_startup_info_event
	} events;

	/**
	 * Add a custom event handler to xwayland. Return true if the event was
	 * handled or false to use the default wlr-xwayland handler. wlr-xwayland will
	 * free the event.
	 */
	bool (*user_event_handler)(struct wyo_xwayland *wyo_xwayland, xcb_generic_event_t *event);

	void *data;


		struct wlr_buffer *cursor_buffer;
		struct {
			int32_t x, y;
		} cursor_hotspot;

		struct wl_listener server_start;
		struct wl_listener server_ready;
		struct wl_listener server_destroy;
		struct wl_listener seat_destroy;
		struct wl_listener shell_destroy;
	};

enum wyo_xwayland_surface_decorations {
	WYO_XWAYLAND_SURFACE_DECORATIONS_ALL = 0,
	WYO_XWAYLAND_SURFACE_DECORATIONS_NO_BORDER = 1,
	WYO_XWAYLAND_SURFACE_DECORATIONS_NO_TITLE = 2,
};

/**
 * This represents the input focus described as follows:
 *
 * https://www.x.org/releases/X11R7.6/doc/xorg-docs/specs/ICCCM/icccm.html#input_focus
 */
enum wyo_xwayland_icccm_input_model {
	WYO_ICCCM_INPUT_MODEL_NONE = 0,
	WYO_ICCCM_INPUT_MODEL_PASSIVE = 1,
	WYO_ICCCM_INPUT_MODEL_LOCAL = 2,
	WYO_ICCCM_INPUT_MODEL_GLOBAL = 3,
};

/**
 * The type of window (_NET_WM_WINDOW_TYPE). See:
 * https://specifications.freedesktop.org/wm-spec/latest/
 */
enum wyo_xwayland_net_wm_window_type {
	WYO_XWAYLAND_NET_WM_WINDOW_TYPE_DESKTOP = 0,
	WYO_XWAYLAND_NET_WM_WINDOW_TYPE_DOCK,
	WYO_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLBAR,
	WYO_XWAYLAND_NET_WM_WINDOW_TYPE_MENU,
	WYO_XWAYLAND_NET_WM_WINDOW_TYPE_UTILITY,
	WYO_XWAYLAND_NET_WM_WINDOW_TYPE_SPLASH,
	WYO_XWAYLAND_NET_WM_WINDOW_TYPE_DIALOG,
	WYO_XWAYLAND_NET_WM_WINDOW_TYPE_DROPDOWN_MENU,
	WYO_XWAYLAND_NET_WM_WINDOW_TYPE_POPUP_MENU,
	WYO_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLTIP,
	WYO_XWAYLAND_NET_WM_WINDOW_TYPE_NOTIFICATION,
	WYO_XWAYLAND_NET_WM_WINDOW_TYPE_COMBO,
	WYO_XWAYLAND_NET_WM_WINDOW_TYPE_DND,
	WYO_XWAYLAND_NET_WM_WINDOW_TYPE_NORMAL,
};

/**
 * An Xwayland user interface component. It has an absolute position in
 * layout-local coordinates.
 *
 * The inner struct wyo_surface is valid once the associate event is emitted.
 * Compositors can set up e.g. map and unmap listeners at this point. The
 * struct wyo_surface becomes invalid when the dissociate event is emitted.
 */
struct wyo_xwayland_surface {
	xcb_window_t window_id;
	struct wyo_xwm *xwm;
	uint32_t surface_id;
	uint64_t serial;

	struct wl_list link;
	struct wl_list stack_link;
	struct wl_list unpaired_link;

	struct wyo_surface *surface;
	struct wlr_addon surface_addon;

	int16_t x, y;
	uint16_t width, height;
	bool override_redirect;
	float opacity;

	char *title;
	char *class;
	char *instance;
	char *role;
	char *startup_id;
	pid_t pid;

	struct wl_list children; // wyo_xwayland_surface.parent_link
	struct wyo_xwayland_surface *parent;
	struct wl_list parent_link; // wyo_xwayland_surface.children

	xcb_atom_t *window_type;
	size_t window_type_len;

	xcb_atom_t *protocols;
	size_t protocols_len;

	uint32_t decorations;
	xcb_icccm_wm_hints_t *hints;
	xcb_size_hints_t *size_hints;
	/*
	 * _NET_WM_STRUT_PARTIAL (used by e.g. XWayland panels).
	 * Note that right/bottom values are offsets from the lower
	 * right corner of the X11 screen, and the exact relation
	 * between X11 screen coordinates and the wyo_output_layout
	 * depends on the XWayland implementation.
	 */
	xcb_ewmh_wm_strut_partial_t *strut_partial;

	bool pinging;
	struct wl_event_source *ping_timer;

	// _NET_WM_STATE
	bool modal;
	bool fullscreen;
	bool maximized_vert, maximized_horz;
	bool minimized;
	bool withdrawn;
	bool sticky;
	bool shaded;
	bool skip_taskbar;
	bool skip_pager;
	bool above;
	bool below;
	bool demands_attention;

	bool has_alpha;

	struct {
		struct wl_signal destroy;
		struct wl_signal request_configure; // struct wyo_xwayland_surface_configure_event
		struct wl_signal request_move;
		struct wl_signal request_resize; // struct wyo_xwayland_resize_event
		struct wl_signal request_minimize; // struct wyo_xwayland_minimize_event
		struct wl_signal request_maximize;
		struct wl_signal request_fullscreen;
		struct wl_signal request_activate;
		struct wl_signal request_close;
		struct wl_signal request_sticky;
		struct wl_signal request_shaded;
		struct wl_signal request_skip_taskbar;
		struct wl_signal request_skip_pager;
		struct wl_signal request_above;
		struct wl_signal request_below;
		struct wl_signal request_demands_attention;

		struct wl_signal associate;
		struct wl_signal dissociate;

		struct wl_signal set_title;
		struct wl_signal set_class;
		struct wl_signal set_role;
		struct wl_signal set_parent;
		struct wl_signal set_startup_id;
		struct wl_signal set_window_type;
		struct wl_signal set_hints;
		struct wl_signal set_size_hints;
		struct wl_signal set_decorations;
		struct wl_signal set_strut_partial;
		struct wl_signal set_override_redirect;
		struct wl_signal set_geometry;
		struct wl_signal set_opacity;
		struct wl_signal set_icon;
		struct wl_signal focus_in;
		struct wl_signal grab_focus;
		/* can be used to set initial maximized/fullscreen geometry */
		struct wl_signal map_request;
		struct wl_signal ping_timeout;
	} events;

	void *data;


		char *wm_name, *net_wm_name;

		struct wl_listener surface_commit;
		struct wl_listener surface_map;
		struct wl_listener surface_unmap;
	};

struct wyo_xwayland_surface_configure_event {
	struct wyo_xwayland_surface *surface;
	int16_t x, y;
	uint16_t width, height;
	uint16_t mask; // xcb_config_window_t
};

struct wyo_xwayland_remove_startup_info_event  {
	const char *id;
	xcb_window_t window;
};

struct wyo_xwayland_resize_event {
	struct wyo_xwayland_surface *surface;
	uint32_t edges;
};

struct wyo_xwayland_minimize_event {
	struct wyo_xwayland_surface *surface;
	bool minimize;
};

/** Create an Xwayland server and XWM.
 *
 * The server supports a lazy mode in which Xwayland is only started when a
 * client tries to connect.
 */
struct wyo_xwayland *wyo_xwayland_create(struct wl_display *wl_display,
	struct wyo_compositor *compositor, bool lazy);

/**
 * Create an XWM from an existing Xwayland server.
 */
struct wyo_xwayland *wyo_xwayland_create_with_server(struct wl_display *display,
	struct wyo_compositor *compositor, struct wyo_xwayland_server *server);

void wyo_xwayland_destroy(struct wyo_xwayland *wyo_xwayland);

void wyo_xwayland_set_cursor(struct wyo_xwayland *wyo_xwayland,
	struct wlr_buffer *buffer, int32_t hotspot_x, int32_t hotspot_y);

void wyo_xwayland_surface_activate(struct wyo_xwayland_surface *surface,
	bool activated);

/**
 * Restack surface relative to sibling.
 * If sibling is NULL, then the surface is moved to the top or the bottom
 * of the stack (depending on the mode).
 */
void wyo_xwayland_surface_restack(struct wyo_xwayland_surface *surface,
	struct wyo_xwayland_surface *sibling, enum xcb_stack_mode_t mode);

void wyo_xwayland_surface_configure(struct wyo_xwayland_surface *surface,
	int16_t x, int16_t y, uint16_t width, uint16_t height);

void wyo_xwayland_surface_close(struct wyo_xwayland_surface *surface);

void wyo_xwayland_surface_set_withdrawn(struct wyo_xwayland_surface *surface,
	bool withdrawn);

void wyo_xwayland_surface_set_minimized(struct wyo_xwayland_surface *surface,
	bool minimized);

void wyo_xwayland_surface_set_maximized(struct wyo_xwayland_surface *surface,
	bool maximized_horz, bool maximized_vert);

void wyo_xwayland_surface_set_fullscreen(struct wyo_xwayland_surface *surface,
	bool fullscreen);

void wyo_xwayland_surface_set_sticky(
	struct wyo_xwayland_surface *surface, bool sticky);

void wyo_xwayland_surface_set_shaded(
	struct wyo_xwayland_surface *surface, bool shaded);

void wyo_xwayland_surface_set_skip_taskbar(
	struct wyo_xwayland_surface *surface, bool skip_taskbar);

void wyo_xwayland_surface_set_skip_pager(
	struct wyo_xwayland_surface *surface, bool skip_pager);

void wyo_xwayland_surface_set_above(
	struct wyo_xwayland_surface *surface, bool above);

void wyo_xwayland_surface_set_below(
	struct wyo_xwayland_surface *surface, bool below);

void wyo_xwayland_surface_set_demands_attention(
	struct wyo_xwayland_surface *surface, bool demands_attention);

void wyo_xwayland_set_seat(struct wyo_xwayland *xwayland,
	struct wlr_seat *seat);

/**
 * Get a struct wyo_xwayland_surface from a struct wyo_surface.
 *
 * If the surface hasn't been created by Xwayland or has no X11 window
 * associated, NULL is returned.
 */
struct wyo_xwayland_surface *wyo_xwayland_surface_try_from_surface(
	struct wyo_surface *surface);

/**
 * Offer focus by sending WM_TAKE_FOCUS to a client window supporting it.
 * The client may accept or ignore the offer. If it accepts, the surface will
 * emit the focus_in signal notifying the compositor that it has received focus.
 *
 * This is a more compatible method of giving focus to windows using the
 * Globally Active input model (see wyo_xwayland_icccm_input_model()) than
 * calling wyo_xwayland_surface_activate() unconditionally, since there is no
 * reliable way to know in advance whether these windows want to be focused.
 */
void wyo_xwayland_surface_offer_focus(struct wyo_xwayland_surface *xsurface);

void wyo_xwayland_surface_ping(struct wyo_xwayland_surface *surface);

/**
 * Returns true if the surface has the given window type.
 * Note: a surface may have multiple window types set.
 */
bool wyo_xwayland_surface_has_window_type(
	const struct wyo_xwayland_surface *xsurface,
	enum wyo_xwayland_net_wm_window_type window_type);

/** Metric to guess if an OR window should "receive" focus
 *
 * In the pure X setups, window managers usually straight up ignore override
 * redirect windows, and never touch them. (we have to handle them for mapping)
 *
 * When such a window wants to receive keyboard input (e.g. rofi/dzen) it will
 * use mechanics we don't support (sniffing/grabbing input).
 * [Sadly this is unrelated to xwayland-keyboard-grab]
 *
 * To still support these windows, while keeping general OR semantics as is, we
 * need to hand a subset of windows focus.
 * The dirty truth is, we need to hand focus to any Xwayland window, though
 * pretending this window has focus makes it easier to handle unmap.
 *
 * This function provides a handy metric based on the window type to guess if
 * the OR window wants focus.
 * It's probably not perfect, nor exactly intended but works in practice.
 *
 * Returns: true if the window should receive focus
 *          false if it should be ignored
 */
bool wyo_xwayland_surface_override_redirect_wants_focus(
	const struct wyo_xwayland_surface *xsurface);

enum wyo_xwayland_icccm_input_model wyo_xwayland_surface_icccm_input_model(
	const struct wyo_xwayland_surface *xsurface);

/**
 * Sets the _NET_WORKAREA root window property. The compositor should set
 * one workarea per virtual desktop. This indicates the usable geometry
 * (relative to the virtual desktop viewport) that is not covered by
 * panels, docks, etc. Unfortunately, it is not possible to specify
 * per-output workareas.
 */
void wyo_xwayland_set_workareas(struct wyo_xwayland *wyo_xwayland,
	const struct wlr_box *workareas, size_t num_workareas);

/**
 * Fetches the icon set via the _NET_WM_ICON property.
 *
 * Returns true on success. The caller is responsible for freeing the reply
 * using xcb_ewmh_get_wm_icon_reply_wipe().
 */
bool wyo_xwayland_surface_fetch_icon(
	const struct wyo_xwayland_surface *xsurface,
	xcb_ewmh_get_wm_icon_reply_t *icon_reply);

/**
 * Get the XCB connection of the XWM.
 *
 * The connection is only valid after wyo_xwayland.events.ready, and becomes
 * invalid on wyo_xwayland_server.events.destroy. In that case, NULL is
 * returned.
 */
xcb_connection_t *wyo_xwayland_get_xwm_connection(
	struct wyo_xwayland *wyo_xwayland);



struct wyo_xwayland_server_options {
	bool lazy;
	bool enable_wm;
	bool no_touch_pointer_emulation;
	bool force_xrandr_emulation;
	int terminate_delay; // in seconds, 0 to terminate immediately
};

struct wyo_xwayland_server {
	pid_t pid;
	struct wl_client *client;
	struct wl_event_source *pipe_source;
	int wm_fd[2], wl_fd[2];
	bool ready;

	time_t server_start;

	/* Anything above display is reset on Xwayland restart, rest is conserved */

	int display;
	char display_name[16];
	int x_fd[2];
	struct wl_event_source *x_fd_read_event[2];
	struct wyo_xwayland_server_options options;

	struct wl_display *wl_display;
	struct wl_event_source *idle_source;

	struct {
		struct wl_signal start;
		struct wl_signal ready;
		struct wl_signal destroy;
	} events;

	void *data;


		struct wl_listener client_destroy;
		struct wl_listener display_destroy;
	};

struct wyo_xwayland_server_ready_event {
	struct wyo_xwayland_server *server;
	int wm_fd;
};

struct wyo_xwayland_server *wyo_xwayland_server_create(
	struct wl_display *display, struct wyo_xwayland_server_options *options);
void wyo_xwayland_server_destroy(struct wyo_xwayland_server *server);



/**
 * The Xwayland shell.
 *
 * This is a shell only exposed to Xwayland.
 */
struct wyo_xwayland_shell_v1 {
	struct wl_global *global;

	struct {
		struct wl_signal destroy;
		struct wl_signal new_surface; // struct wyo_xwayland_surface_v1
	} events;


		struct wl_client *client;
		struct wl_list surfaces; // wyo_xwayland_surface_v1.link

		struct wl_listener display_destroy;
		struct wl_listener client_destroy;
	};

/**
 * An Xwayland shell surface.
 */
struct wyo_xwayland_surface_v1 {
	struct wyo_surface *surface;
	uint64_t serial;


		struct wl_resource *resource;
		struct wl_list link;
		struct wyo_xwayland_shell_v1 *shell;
		bool added;
	};

/**
 * Create the xwayland_shell_v1 global.
 *
 * Compositors should add a global filter (see wl_display_set_global_filter())
 * to only expose this global to Xwayland clients.
 */
struct wyo_xwayland_shell_v1 *wyo_xwayland_shell_v1_create(
	struct wl_display *display, uint32_t version);

/**
 * Destroy the xwayland_shell_v1 global.
 */
void wyo_xwayland_shell_v1_destroy(struct wyo_xwayland_shell_v1 *shell);

/**
 * Allow a client to bind to the xwayland_shell_v1 global.
 */
void wyo_xwayland_shell_v1_set_client(struct wyo_xwayland_shell_v1 *shell,
	struct wl_client *client);

/**
 * Get a Wayland surface from an xwayland_shell_v1 serial.
 *
 * Returns NULL if the serial hasn't been associated with any surface.
 */
struct wyo_surface *wyo_xwayland_shell_v1_surface_from_serial(
	struct wyo_xwayland_shell_v1 *shell, uint64_t serial);



struct wlr_surface;

struct wlr_dmabuf_v1_buffer {
	struct wlr_buffer base;

	struct wl_resource *resource; // can be NULL if the client destroyed it
	struct wlr_dmabuf_attributes attributes;


		struct wl_listener release;
	};

/**
 * Returns the struct wlr_dmabuf_buffer if the given resource was created
 * via the linux-dmabuf buffer protocol or NULL otherwise.
 */
struct wlr_dmabuf_v1_buffer *wlr_dmabuf_v1_buffer_try_from_buffer_resource(
	struct wl_resource *buffer_resource);

struct wyo_linux_dmabuf_feedback_v1 {
	dev_t main_device;
	struct wl_array tranches; // struct wyo_linux_dmabuf_feedback_v1_tranche
};

struct wyo_linux_dmabuf_feedback_v1_tranche {
	dev_t target_device;
	uint32_t flags; // bitfield of enum zwp_linux_dmabuf_feedback_v1_tranche_flags
	struct wlr_drm_format_set formats;
};

/* the protocol interface */

/* Backend and headless backend types, ported in-tree from wlroots 0.20.2 (MIT). */
#define HEADLESS_DEFAULT_REFRESH (60 * 1000)
struct wyo_headless_backend {
	struct wlr_backend backend;
	struct wl_event_loop *event_loop;
	struct wl_list outputs;
	struct wl_listener event_loop_destroy;
	bool started;
};

struct wyo_headless_output {
	struct wyo_output wlr_output;

	struct wyo_headless_backend *backend;
	struct wl_list link;

	struct wl_event_source *frame_timer;
	int frame_delay; // ms
};

struct wyo_headless_backend *headless_backend_from_backend(
	struct wlr_backend *wlr_backend);


struct wlr_backend *wyo_backend_autocreate(struct wl_event_loop *loop, struct wlr_session **session);
bool wyo_backend_start(struct wlr_backend *backend);
bool wyo_backend_test(struct wlr_backend *backend, const struct wlr_backend_output_state *states, size_t states_len);
bool wyo_backend_commit(struct wlr_backend *backend, const struct wlr_backend_output_state *states, size_t states_len);
int wyo_backend_get_drm_fd(struct wlr_backend *backend);
void wyo_backend_init(struct wlr_backend *backend, const struct wlr_backend_impl *impl);
void wyo_backend_finish(struct wlr_backend *backend);
struct wlr_backend *wyo_headless_backend_create(struct wl_event_loop *loop);
struct wyo_output *wyo_headless_add_output(struct wlr_backend *backend, unsigned int width, unsigned int height);
struct wyo_headless_backend *headless_backend_from_backend(struct wlr_backend *backend);
bool wlr_backend_is_headless(struct wlr_backend *backend);
bool wyo_output_is_headless(struct wyo_output *output);

/* Libinput backend types, ported in-tree from wlroots 0.20.2 (MIT). */
struct wyo_libinput_backend {
	struct wlr_backend backend;

	struct wlr_session *session;

	struct libinput *libinput_context;
	struct wl_event_source *input_event;

	struct wl_listener session_destroy;
	struct wl_listener session_signal;

	struct wl_list devices; // wyo_libinput_device.link
};

struct wyo_libinput_input_device {
	struct libinput_device *handle;

	struct wlr_keyboard keyboard;
	struct wlr_pointer pointer;
	struct wlr_switch switch_device;
	struct wlr_touch touch;
	struct wlr_tablet tablet;
	struct wl_list tablet_tools; // see backend/libinput/tablet_tool.c
	struct wlr_tablet_pad tablet_pad;

	struct wl_list link;
};

uint32_t usec_to_msec(uint64_t usec);

void handle_libinput_event_libin(struct wyo_libinput_backend *state,
		struct libinput_event *event);

void destroy_libinput_input_device(struct wyo_libinput_input_device *dev);
const char *get_libinput_device_name(struct libinput_device *device);

extern const struct wlr_keyboard_impl libinput_keyboard_impl;
extern const struct wlr_pointer_impl libinput_pointer_impl;
extern const struct wlr_switch_impl libinput_switch_impl;
extern const struct wlr_tablet_impl libinput_tablet_impl;
extern const struct wlr_tablet_pad_impl libinput_tablet_pad_impl;
extern const struct wlr_touch_impl libinput_touch_impl;

void init_device_keyboard(struct wyo_libinput_input_device *dev);
struct wyo_libinput_input_device *device_from_keyboard_libin(struct wlr_keyboard *kb);
void handle_keyboard_key_libin(struct libinput_event *event, struct wlr_keyboard *kb);

void init_device_pointer(struct wyo_libinput_input_device *dev);
struct wyo_libinput_input_device *device_from_pointer_libin(struct wlr_pointer *kb);
void handle_pointer_motion_libin(struct libinput_event *event,
	struct wlr_pointer *pointer);
void handle_pointer_motion_abs_libin(struct libinput_event *event,
	struct wlr_pointer *pointer);
void handle_pointer_button_libin(struct libinput_event *event,
	struct wlr_pointer *pointer);
void handle_pointer_axis_libin(struct libinput_event *event,
	struct wlr_pointer *pointer);
void handle_pointer_axis_value120_libin(struct libinput_event *event,
	struct wlr_pointer *pointer, enum wl_pointer_axis_source source);
void handle_pointer_swipe_begin_libin(struct libinput_event *event,
	struct wlr_pointer *pointer);
void handle_pointer_swipe_update_libin(struct libinput_event *event,
	struct wlr_pointer *pointer);
void handle_pointer_swipe_end_libin(struct libinput_event *event,
	struct wlr_pointer *pointer);
void handle_pointer_pinch_begin_libin(struct libinput_event *event,
	struct wlr_pointer *pointer);
void handle_pointer_pinch_update_libin(struct libinput_event *event,
	struct wlr_pointer *pointer);
void handle_pointer_pinch_end_libin(struct libinput_event *event,
	struct wlr_pointer *pointer);
void handle_pointer_hold_begin_libin(struct libinput_event *event,
	struct wlr_pointer *pointer);
void handle_pointer_hold_end_libin(struct libinput_event *event,
	struct wlr_pointer *pointer);

void init_device_switch(struct wyo_libinput_input_device *dev);
struct wyo_libinput_input_device *device_from_switch_libin(
	struct wlr_switch *switch_device);
void handle_switch_toggle_libin(struct libinput_event *event,
	struct wlr_switch *switch_device);

void init_device_touch(struct wyo_libinput_input_device *dev);
struct wyo_libinput_input_device *device_from_touch_libin(
	struct wlr_touch *touch);
void handle_touch_down_libin(struct libinput_event *event,
	struct wlr_touch *touch);
void handle_touch_up_libin(struct libinput_event *event,
	struct wlr_touch *touch);
void handle_touch_motion_libin(struct libinput_event *event,
	struct wlr_touch *touch);
void handle_touch_cancel_libin(struct libinput_event *event,
	struct wlr_touch *touch);
void handle_touch_frame_libin(struct libinput_event *event,
	struct wlr_touch *touch);

void init_device_tablet_libin(struct wyo_libinput_input_device *dev);
void finish_device_tablet_libin(struct wyo_libinput_input_device *dev);
struct wyo_libinput_input_device *device_from_tablet_libin(
	struct wlr_tablet *tablet);
void handle_tablet_tool_axis_libin(struct libinput_event *event,
	struct wlr_tablet *tablet);
void handle_tablet_tool_proximity_libin(struct libinput_event *event,
	struct wlr_tablet *tablet);
void handle_tablet_tool_tip_libin(struct libinput_event *event,
	struct wlr_tablet *tablet);
void handle_tablet_tool_button_libin(struct libinput_event *event,
	struct wlr_tablet *tablet);

void init_device_tablet_pad_libin(struct wyo_libinput_input_device *dev);
void finish_device_tablet_pad_libin(struct wyo_libinput_input_device *dev);
struct wyo_libinput_input_device *device_from_tablet_pad_libin(
	struct wlr_tablet_pad *tablet_pad);
void handle_tablet_pad_button_libin(struct libinput_event *event,
	struct wlr_tablet_pad *tablet_pad);
void handle_tablet_pad_ring_libin(struct libinput_event *event,
	struct wlr_tablet_pad *tablet_pad);
void handle_tablet_pad_strip_libin(struct libinput_event *event,
	struct wlr_tablet_pad *tablet_pad);

bool button_state_from_libinput(enum libinput_button_state state, enum wlr_button_state *out);
struct wlr_session *wyo_session_create(struct wl_event_loop *event_loop);
void wyo_session_destroy(struct wlr_session *session);
ssize_t wyo_session_find_gpus(struct wlr_session *session, size_t num_fds, struct wlr_device **fds);
struct wlr_backend *wyo_multi_backend_create(struct wl_event_loop *loop);
bool wyo_multi_backend_add(struct wlr_backend *backend, struct wlr_backend *subbackend);
struct wlr_backend *wyo_libinput_backend_create(struct wlr_session *session);
void wyo_session_close_file(struct wlr_session *session, struct wlr_device *device);

/* Multi backend, ported in-tree from wlroots 0.20.2 (MIT). */
struct wlr_multi_backend {
	struct wlr_backend backend;
	struct wl_list backends;
	struct wl_listener event_loop_destroy;
	struct {
		struct wl_signal backend_add;
		struct wl_signal backend_remove;
	} events;
};
bool wyo_session_change_vt(struct wlr_session *session, unsigned vt);
#define HAVE_LIBINPUT_SWITCH_KEYPAD_SLIDE 1

/* DRM backend types, ported in-tree from wlroots 0.20.2 (MIT). */
#ifndef BACKEND_DRM_UTIL_H


struct wlr_drm_connector;

// Calculates a more accurate refresh rate (mHz) than what mode itself provides
int32_t calculate_refresh_rate(const drmModeModeInfo *mode);
enum wlr_output_mode_aspect_ratio get_picture_aspect_ratio(const drmModeModeInfo *mode);
// Returns manufacturer based on pnp id
const char *get_pnp_manufacturer(const char code[static 3]);
// Populates the make/model/phys_{width,height} of output from the edid data
void parse_edid(struct wlr_drm_connector *conn, size_t len, const uint8_t *data);
const char *drm_connector_status_str(drmModeConnection status);
void generate_cvt_mode(drmModeModeInfo *mode, int hdisplay, int vdisplay,
	float vrefresh);

// Part of match_connectors_with_crtcs


void match_connectors_with_crtcs(size_t num_conns,
	const uint32_t conns[static restrict num_conns],
	size_t num_crtcs, const uint32_t prev_crtcs[static restrict num_crtcs],
	uint32_t new_crtcs[static restrict num_crtcs]);

#endif
#ifndef BACKEND_DRM_PROPERTIES_H




struct wlr_drm_connector_props {
	uint32_t edid;
	uint32_t dpms;
	uint32_t link_status; // not guaranteed to exist
	uint32_t path;
	uint32_t vrr_capable; // not guaranteed to exist
	uint32_t subconnector; // not guaranteed to exist
	uint32_t non_desktop;
	uint32_t panel_orientation; // not guaranteed to exist
	uint32_t content_type; // not guaranteed to exist
	uint32_t max_bpc; // not guaranteed to exist

	// atomic-modesetting only

	uint32_t crtc_id;
	uint32_t colorspace;
	uint32_t hdr_output_metadata;
};

struct wlr_drm_crtc_props {
	// Neither of these are guaranteed to exist
	uint32_t vrr_enabled;
	uint32_t gamma_lut;
	uint32_t gamma_lut_size;

	// atomic-modesetting only

	uint32_t active;
	uint32_t mode_id;
	uint32_t out_fence_ptr;
};

struct wlr_drm_plane_props {
	uint32_t type;
	uint32_t rotation; // Not guaranteed to exist
	uint32_t in_formats; // Not guaranteed to exist
	uint32_t size_hints; // Not guaranteed to exist

	// atomic-modesetting only

	uint32_t src_x;
	uint32_t src_y;
	uint32_t src_w;
	uint32_t src_h;
	uint32_t crtc_x;
	uint32_t crtc_y;
	uint32_t crtc_w;
	uint32_t crtc_h;
	uint32_t fb_id;
	uint32_t crtc_id;
	uint32_t fb_damage_clips;
	uint32_t hotspot_x;
	uint32_t hotspot_y;
	uint32_t in_fence_fd;
};

bool get_drm_connector_props(int fd, uint32_t id,
	struct wlr_drm_connector_props *out);
bool get_drm_crtc_props(int fd, uint32_t id, struct wlr_drm_crtc_props *out);
bool get_drm_plane_props(int fd, uint32_t id, struct wlr_drm_plane_props *out);

bool get_drm_prop(int fd, uint32_t obj, uint32_t prop, uint64_t *ret);
void *get_drm_prop_blob(int fd, uint32_t obj, uint32_t prop, size_t *ret_len);
char *get_drm_prop_enum(int fd, uint32_t obj, uint32_t prop);

bool introspect_drm_prop_range(int fd, uint32_t prop_id,
	uint64_t *min, uint64_t *max);

#endif
#ifndef BACKEND_DRM_FB_H


struct wlr_drm_format_set;

struct wlr_drm_fb {
	struct wlr_buffer *wlr_buf;
	struct wlr_addon addon;
	struct wlr_drm_backend *backend;
	struct wl_list link; // wlr_drm_backend.fbs

	uint32_t id;
};

bool drm_fb_import(struct wlr_drm_fb **fb, struct wlr_drm_backend *drm,
		struct wlr_buffer *buf, const struct wlr_drm_format_set *formats);
void drm_fb_destroy(struct wlr_drm_fb *fb);

void drm_fb_clear(struct wlr_drm_fb **fb);
void drm_fb_copy(struct wlr_drm_fb **new, struct wlr_drm_fb *old);
void drm_fb_move(struct wlr_drm_fb **new, struct wlr_drm_fb **old);
struct wlr_drm_fb *drm_fb_lock(struct wlr_drm_fb *fb);

#endif
#ifndef BACKEND_DRM_IFACE_H


struct wlr_drm_backend;
struct wlr_drm_connector;
struct wlr_drm_crtc;
struct wlr_drm_device_state;
struct wlr_drm_connector_state;
struct wlr_drm_fb;
struct wlr_drm_page_flip;

// Used to provide atomic or legacy DRM functions
struct wlr_drm_interface {
	bool (*init)(struct wlr_drm_backend *drm);
	void (*finish)(struct wlr_drm_backend *drm);
	bool (*commit)(struct wlr_drm_backend *drm,
		const struct wlr_drm_device_state *state,
		struct wlr_drm_page_flip *page_flip, uint32_t flags, bool test_only);
};

extern const struct wlr_drm_interface atomic_iface;
extern const struct wlr_drm_interface legacy_iface;
extern const struct wlr_drm_interface liftoff_iface;

bool drm_legacy_crtc_set_gamma(struct wlr_drm_backend *drm,
	struct wlr_drm_crtc *crtc, size_t size, uint16_t *lut);

bool create_fb_damage_clips_blob(struct wlr_drm_backend *drm,
	int width, int height, const pixman_region32_t *damage, uint32_t *blob_id);
bool drm_atomic_reset(struct wlr_drm_backend *drm);

bool drm_atomic_connector_prepare(struct wlr_drm_connector_state *state,
	bool modeset);
void drm_atomic_connector_apply_commit(struct wlr_drm_connector_state *state);
void drm_atomic_connector_rollback_commit(struct wlr_drm_connector_state *state);

#endif
#ifndef BACKEND_DRM_RENDERER_H


struct wlr_drm_backend;
struct wlr_drm_format;
struct wlr_drm_plane;
struct wlr_buffer;

struct wlr_drm_renderer {
	struct wlr_renderer *wlr_rend;
	struct wlr_allocator *allocator;
};

struct wlr_drm_surface {
	struct wlr_drm_renderer *renderer;
	struct wlr_swapchain *swapchain;

	struct wlr_drm_syncobj_timeline *timeline;
	uint64_t point;
};

bool init_drm_renderer(struct wlr_drm_backend *drm,
	struct wlr_drm_renderer *renderer);
void finish_drm_renderer(struct wlr_drm_renderer *renderer);

bool init_drm_surface(struct wlr_drm_surface *surf,
	struct wlr_drm_renderer *renderer, int width, int height,
	const struct wlr_drm_format *drm_format);
void finish_drm_surface(struct wlr_drm_surface *surf);

struct wlr_buffer *drm_surface_blit(struct wlr_drm_surface *surf,
	struct wlr_buffer *buffer,
	struct wlr_drm_syncobj_timeline *wait_timeline, uint64_t wait_point);

bool drm_plane_pick_render_format(struct wlr_drm_plane *plane,
	struct wlr_drm_format *fmt, struct wlr_drm_renderer *renderer);

#endif
#ifndef BACKEND_DRM_MONITOR_H



struct wyo_drm_backend_monitor {
	struct wlr_backend *multi;
	struct wlr_backend *primary_drm;
	struct wlr_session *session;

	struct wl_listener multi_destroy;
	struct wl_listener primary_drm_destroy;
	struct wl_listener session_destroy;
	struct wl_listener session_add_drm_card;
};

struct wyo_drm_backend_monitor *drm_backend_monitor_create(
	struct wlr_backend *multi, struct wlr_backend *primary_drm,
	struct wlr_session *session);

#endif
#ifndef BACKEND_DRM_DRM_H


struct wlr_drm_viewport {
	struct wlr_fbox src_box;
	struct wlr_box dst_box;
};

struct wlr_drm_plane {
	uint32_t type;
	uint32_t id;

	
	struct wlr_drm_surface mgpu_surf;

	
	struct wlr_drm_fb *queued_fb;
	struct wlr_drm_syncobj_timeline *queued_release_timeline;
	uint64_t queued_release_point;
	
	struct wlr_drm_fb *current_fb;
	struct wlr_drm_syncobj_timeline *current_release_timeline;
	uint64_t current_release_point;
	
	struct wlr_drm_viewport viewport;

	struct wlr_drm_format_set formats;

	struct wyo_output_cursor_size *cursor_sizes;
	size_t cursor_sizes_len;

	struct wlr_drm_plane_props props;

	uint32_t initial_crtc_id;
	struct liftoff_plane *liftoff;
	struct liftoff_layer *liftoff_layer;
};

struct wlr_drm_layer {
	struct wyo_output_layer *wlr;
	struct liftoff_layer *liftoff;
	struct wlr_addon addon; // wlr_output_layer.addons
	struct wl_list link; // wlr_drm_crtc.layers

	
	struct wlr_drm_fb *pending_fb;
	
	struct wlr_drm_fb *queued_fb;
	
	struct wlr_drm_fb *current_fb;

	// One entry per wlr_drm_backend.planes
	bool *candidate_planes;
};

struct wlr_drm_crtc {
	uint32_t id;
	struct wlr_drm_lease *lease;
	struct liftoff_output *liftoff;
	struct liftoff_layer *liftoff_composition_layer;
	struct wl_list layers; // wlr_drm_layer.link

	// Atomic modesetting only
	bool own_mode_id;
	uint32_t mode_id;
	uint32_t gamma_lut;

	// Legacy only
	int legacy_gamma_size;

	struct wlr_drm_plane *primary;
	struct wlr_drm_plane *cursor;

	struct wlr_drm_crtc_props props;
};

struct wlr_drm_backend {
	struct wlr_backend backend;

	struct wlr_drm_backend *parent;
	const struct wlr_drm_interface *iface;
	bool addfb2_modifiers;

	int fd;
	char *name;
	struct wlr_device *dev;
	struct liftoff_device *liftoff;

	size_t num_crtcs;
	struct wlr_drm_crtc *crtcs;

	size_t num_planes;
	struct wlr_drm_plane *planes;

	struct wl_event_source *drm_event;

	struct wl_listener session_destroy;
	struct wl_listener session_active;
	struct wl_listener parent_destroy;
	struct wl_listener dev_change;
	struct wl_listener dev_remove;

	struct wl_list fbs; // wlr_drm_fb.link
	struct wl_list connectors; // wlr_drm_connector.link

	struct wl_list page_flips; // wlr_drm_page_flip.link

	
	struct wlr_drm_renderer mgpu_renderer;

	struct wlr_session *session;

	uint64_t cursor_width, cursor_height;

	struct wlr_drm_format_set mgpu_formats;

	bool supports_tearing_page_flips;
};

struct wlr_drm_mode {
	struct wyo_output_mode wlr_mode;
	drmModeModeInfo drm_mode;
};

struct wlr_drm_device_state {
	bool modeset;
	bool nonblock;

	struct wlr_drm_connector_state *connectors;
	size_t connectors_len;
};

struct wlr_drm_connector_state {
	struct wlr_drm_connector *connector;
	const struct wyo_output_state *base;
	bool active;
	drmModeModeInfo mode;
	struct wlr_drm_fb *primary_fb;
	struct wlr_drm_viewport primary_viewport;
	struct wlr_drm_fb *cursor_fb;

	struct wlr_drm_syncobj_timeline *wait_timeline;
	uint64_t wait_point;

	// used by atomic
	uint32_t mode_id;
	uint32_t gamma_lut;
	uint32_t fb_damage_clips;
	int primary_in_fence_fd;
	bool vrr_enabled;
	uint32_t colorspace;
	uint32_t hdr_output_metadata;
};


struct wlr_drm_page_flip {
	struct wl_list link; // wlr_drm_connector.page_flips
	struct wlr_drm_page_flip_connector *connectors;
	size_t connectors_len;
	// True if DRM_MODE_PAGE_FLIP_ASYNC was set
	bool async;
};

struct wlr_drm_page_flip_connector {
	uint32_t crtc_id;
	struct wlr_drm_connector *connector; // may be NULL
};

struct wlr_drm_connector {
	struct wyo_output output; // only valid if status != DISCONNECTED

	struct wlr_drm_backend *backend;
	char name[24];
	drmModeConnection status;
	uint32_t id;
	uint64_t max_bpc_bounds[2];
	struct wlr_drm_lease *lease;

	struct wlr_drm_crtc *crtc;
	uint32_t possible_crtcs;

	struct wlr_drm_connector_props props;

	bool cursor_enabled;
	int cursor_x, cursor_y;
	int cursor_width, cursor_height;
	int cursor_hotspot_x, cursor_hotspot_y;
	
	struct wlr_drm_fb *cursor_pending_fb;

	struct wl_list link; // wlr_drm_backend.connectors

	// Last committed page-flip
	struct wlr_drm_page_flip *pending_page_flip;

	// Atomic modesetting only
	uint32_t colorspace;
	uint32_t hdr_output_metadata;

	int32_t refresh;
};

struct wlr_drm_backend *get_drm_backend_from_backend(
	struct wlr_backend *wlr_backend);
bool check_drm_features(struct wlr_drm_backend *drm);
bool init_drm_resources(struct wlr_drm_backend *drm);
void finish_drm_resources(struct wlr_drm_backend *drm);
void scan_drm_connectors(struct wlr_drm_backend *state,
	struct wlr_device_hotplug_event *event);
void scan_drm_leases(struct wlr_drm_backend *drm);
bool commit_drm_device(struct wlr_drm_backend *drm,
	const struct wlr_backend_output_state *states, size_t states_len, bool test_only);
int handle_drm_event(int fd, uint32_t mask, void *data);
void destroy_drm_connector(struct wlr_drm_connector *conn);
bool drm_connector_is_cursor_visible(struct wlr_drm_connector *conn);
size_t drm_crtc_get_gamma_lut_size(struct wlr_drm_backend *drm,
	struct wlr_drm_crtc *crtc);
void drm_lease_destroy(struct wlr_drm_lease *lease);
void drm_page_flip_destroy(struct wlr_drm_page_flip *page_flip);

struct wlr_drm_layer *get_drm_layer(struct wlr_drm_backend *drm,
	struct wyo_output_layer *layer);



#endif
#define UNMATCHED ((uint32_t)-1)
#define wlr_drm_conn_log(conn, verb, fmt, ...) \
	do { if ((verb) == WLR_ERROR || (verb) == WLR_INFO) fprintf(stderr, "[%s] " fmt "\n", conn->name, ##__VA_ARGS__); } while (0)
#define wlr_drm_conn_log_errno(conn, verb, fmt, ...) \
	do { if ((verb) == WLR_ERROR || (verb) == WLR_INFO) fprintf(stderr, "[%s] " fmt ": %s\n", conn->name, ##__VA_ARGS__, strerror(errno)); } while (0)
struct wlr_backend *wyo_drm_backend_create(struct wlr_session *session, struct wlr_device *dev, struct wlr_backend *parent);
bool wyo_backend_is_drm(struct wlr_backend *backend);
bool wyo_output_is_drm(struct wyo_output *output);
struct wlr_backend *wyo_drm_backend_get_parent(struct wlr_backend *backend);
int wyo_drm_backend_get_non_master_fd(struct wlr_backend *backend);
void wyo_allocator_destroy(struct wlr_allocator *alloc);
struct wlr_cursor_shape_manager_v1 *wyo_cursor_shape_manager_v1_create(struct wl_display *display, uint32_t version);
const char *wyo_cursor_shape_v1_name(enum wp_cursor_shape_device_v1_shape shape);

/* Wayland backend types, ported in-tree from wlroots 0.20.2 (MIT). */
struct wlr_wl_backend {
	struct wlr_backend backend;

	
	bool started;
	struct wl_event_loop *event_loop;
	struct wl_event_queue *busy_loop_queue;
	struct wl_list outputs;
	int drm_fd;
	struct wl_list buffers; // wlr_wl_buffer.link
	size_t requested_outputs;
	struct wl_listener event_loop_destroy;
	char *activation_token;

	
	struct wl_display *remote_display;
	bool own_remote_display;
	struct wl_event_source *remote_display_src;
	struct wl_registry *registry;
	struct wl_compositor *compositor;
	struct xdg_wm_base *xdg_wm_base;
	struct zxdg_decoration_manager_v1 *zxdg_decoration_manager_v1;
	struct zwp_pointer_gestures_v1 *zwp_pointer_gestures_v1;
	struct wp_presentation *presentation;
	struct wl_shm *shm;
	struct zwp_linux_dmabuf_v1 *zwp_linux_dmabuf_v1;
	struct wp_linux_drm_syncobj_manager_v1 *drm_syncobj_manager_v1;
	struct wl_list drm_syncobj_timelines; // wlr_wl_drm_syncobj_timeline.link
	struct zwp_relative_pointer_manager_v1 *zwp_relative_pointer_manager_v1;
	struct wl_list seats; // wlr_wl_seat.link
	struct zwp_tablet_manager_v2 *tablet_manager;
	struct wlr_drm_format_set shm_formats;
	struct wlr_drm_format_set linux_dmabuf_v1_formats;
	struct wl_drm *legacy_drm;
	struct xdg_activation_v1 *activation_v1;
	struct wl_subcompositor *subcompositor;
	struct wp_viewporter *viewporter;
	char *drm_render_name;
};

struct wlr_wl_buffer {
	struct wlr_buffer *buffer;
	struct wl_buffer *wl_buffer;
	bool released;
	struct wl_list link; // wlr_wl_backend.buffers
	struct wl_listener buffer_destroy;

	bool has_drm_syncobj_waiter;
	struct wlr_drm_syncobj_timeline_waiter drm_syncobj_waiter;

	struct wlr_drm_syncobj_timeline *fallback_signal_timeline;
	uint64_t fallback_signal_point;
};

struct wlr_wl_drm_syncobj_timeline {
	struct wlr_drm_syncobj_timeline *base;
	struct wlr_addon addon;
	struct wl_list link; // wlr_wl_backend.drm_syncobj_timelines
	struct wp_linux_drm_syncobj_timeline_v1 *wl;
};

struct wlr_wl_presentation_feedback {
	struct wlr_wl_output *output;
	struct wl_list link;
	struct wp_presentation_feedback *feedback;
	uint32_t commit_seq;
};

struct wyo_wl_output_layer {
	struct wlr_addon addon;

	struct wl_surface *surface;
	struct wl_subsurface *subsurface;
	struct wp_viewport *viewport;
	bool mapped;
};

struct wlr_wl_output {
	struct wyo_output wlr_output;

	struct wlr_wl_backend *backend;
	struct wl_list link;

	struct wl_surface *surface;
	bool own_surface;
	struct wl_callback *frame_callback;
	struct xdg_surface *xdg_surface;
	struct xdg_toplevel *xdg_toplevel;
	struct zxdg_toplevel_decoration_v1 *zxdg_toplevel_decoration_v1;
	struct wp_linux_drm_syncobj_surface_v1 *drm_syncobj_surface_v1;
	struct wl_list presentation_feedbacks;

	char *title;
	char *app_id;

	// 0 if not requested
	int32_t requested_width, requested_height;

	uint32_t configure_serial;
	bool has_configure_serial;
	bool configured;

	bool initialized;

	// If not NULL, the host compositor hasn't acknowledged the unmapping yet;
	// ignore all configure events
	struct wl_callback *unmap_callback;

	uint32_t enter_serial;

	struct {
		struct wlr_wl_pointer *pointer;
		struct wl_surface *surface;
		int32_t hotspot_x, hotspot_y;
	} cursor;
};

struct wlr_wl_pointer {
	struct wlr_pointer wlr_pointer;

	struct wlr_wl_seat *seat;
	struct wlr_wl_output *output;

	enum wl_pointer_axis_source axis_source;
	int32_t axis_discrete;
	uint32_t fingers; // trackpad gesture
	enum wl_pointer_axis_relative_direction axis_relative_direction;

	struct wl_listener output_destroy;

	struct wl_list link;
};

struct wlr_wl_touch_points {
	int32_t ids[64];
	size_t len;
};

struct wlr_wl_seat {
	char *name;
	struct wl_seat *wl_seat;
	uint32_t global_name;

	struct wlr_wl_backend *backend;

	struct wl_keyboard *wl_keyboard;
	struct wlr_keyboard wlr_keyboard;

	struct wl_pointer *wl_pointer;
	struct wlr_wl_pointer *active_pointer;
	struct wl_list pointers; // wlr_wl_pointer.link

	struct zwp_pointer_gesture_swipe_v1 *gesture_swipe;
	struct zwp_pointer_gesture_pinch_v1 *gesture_pinch;
	struct zwp_pointer_gesture_hold_v1 *gesture_hold;
	struct zwp_relative_pointer_v1 *relative_pointer;

	struct wl_touch *wl_touch;
	struct wlr_touch wlr_touch;
	struct wlr_wl_touch_points touch_points;

	struct zwp_tablet_seat_v2 *zwp_tablet_seat_v2;
	struct zwp_tablet_v2 *zwp_tablet_v2;
	struct wlr_tablet wlr_tablet;
	struct zwp_tablet_tool_v2 *zwp_tablet_tool_v2;
	struct wlr_tablet_tool wlr_tablet_tool;
	struct zwp_tablet_pad_v2 *zwp_tablet_pad_v2;
	struct wlr_tablet_pad wlr_tablet_pad;

	struct wl_list link; // wlr_wl_backend.seats
};

struct wlr_wl_backend *get_wl_backend_from_backend(struct wlr_backend *backend);
struct wlr_wl_output *get_wl_output_from_surface(struct wlr_wl_backend *wl,
	struct wl_surface *surface);
void update_wl_output_cursor(struct wlr_wl_output *output);

void init_seat_keyboard(struct wlr_wl_seat *seat);

void init_seat_pointer(struct wlr_wl_seat *seat);
void finish_seat_pointer(struct wlr_wl_seat *seat);
void create_pointer(struct wlr_wl_seat *seat, struct wlr_wl_output *output);

void init_seat_touch(struct wlr_wl_seat *seat);

void init_seat_tablet(struct wlr_wl_seat *seat);
void finish_seat_tablet(struct wlr_wl_seat *seat);

bool create_wl_seat(struct wl_seat *wl_seat, struct wlr_wl_backend *wl,
	uint32_t global_name);
void destroy_wl_seat(struct wlr_wl_seat *seat);
void destroy_wl_buffer(struct wlr_wl_buffer *buffer);
void destroy_wl_drm_syncobj_timeline(struct wlr_wl_drm_syncobj_timeline *timeline);

extern const struct wlr_pointer_impl wl_pointer_impl;
extern const struct wlr_tablet_pad_impl wl_tablet_pad_impl;
extern const struct wlr_tablet_impl wl_tablet_impl;
struct wlr_backend *wyo_wl_backend_create(struct wl_event_loop *loop, struct wl_display *display);
struct wyo_output *wyo_wl_output_create(struct wlr_backend *backend);
bool wyo_output_is_wl(struct wyo_output *output);
struct wlr_alpha_modifier_v1 *wyo_alpha_modifier_v1_create(struct wl_display *display);
struct wlr_color_representation_manager_v1 *wyo_color_representation_manager_v1_create_with_renderer(struct wl_display *display, uint32_t version, struct wlr_renderer *renderer);
struct wlr_color_manager_v1 *wyo_color_manager_v1_create(struct wl_display *display,
	uint32_t version, const struct wlr_color_manager_v1_options *options);
void wyo_color_manager_v1_set_surface_preferred_image_description(
	struct wlr_color_manager_v1 *manager, struct wyo_surface *surface,
	const struct wlr_image_description_v1_data *data);
enum wp_color_manager_v1_transfer_function wyo_color_manager_v1_transfer_function_from_wlr(enum wlr_color_transfer_function tf);
enum wp_color_manager_v1_primaries wyo_color_manager_v1_primaries_from_wlr(enum wlr_color_named_primaries primaries);
enum wp_color_manager_v1_transfer_function *wyo_color_manager_v1_transfer_function_list_from_renderer(struct wlr_renderer *renderer, size_t *len);
enum wp_color_manager_v1_primaries *wyo_color_manager_v1_primaries_list_from_renderer(struct wlr_renderer *renderer, size_t *len);
struct wlr_linux_drm_syncobj_manager_v1 *wyo_linux_drm_syncobj_manager_v1_create(struct wl_display *display, uint32_t version, int drm_fd);
#endif
