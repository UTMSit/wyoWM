#ifndef SERVER_H
#define SERVER_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>
#include <xcb/xcb.h>
#include <xcb/render.h>
#include <xcb/xfixes.h>

struct wyo_xwm_selection {
	struct wyo_xwm *xwm;

	xcb_atom_t atom;
	xcb_window_t window;
	xcb_window_t owner;
	xcb_timestamp_t timestamp;

	struct wl_list incoming;
	struct wl_list outgoing;
};
#include <wlr/backend.h>
#include <wlr/backend/session.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_management_v1.h>
#include "render.h"
#include <wlr/types/wlr_cursor.h>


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
    struct wl_event_loop *loop;
    struct wlr_backend *backend;
    struct wlr_session *session;
    struct wlr_renderer *renderer;
    struct wlr_allocator *allocator;
    struct wyo_compositor *compositor;
    struct wyo_subcompositor *subcompositor;
    struct wyo_data_device_manager *data_device_manager;
    struct wlr_output_layout *output_layout;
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
    struct wlr_cursor *cursor;
    struct WyoXCursorManager *xcursor_manager;
    struct wlr_keyboard *active_keyboard;
    struct xkb_context *xkb_context;
    struct xkb_keymap *xkb_keymap;
    struct wyo_xdg_activation_v1 *xdg_activation;
    struct WyoRelativePointerManager *relative_pointer_manager;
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
    struct wyo_xdg_decoration_manager *xdg_decoration_manager;
#if defined(WYO_HAS_XWAYLAND)
    struct wyo_xwayland *xwayland;
    struct wl_listener xwayland_ready;
    struct wl_listener xwayland_new_surface;
    struct wl_listener xwayland_destroy;
#endif
    struct wl_listener new_xdg_decoration;
    struct wl_listener request_set_selection;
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
	struct wlr_output *output;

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
		struct wlr_output *output);

/**
 * Notify the client that the surface has left an output.
 *
 * This is a no-op if the surface has already left the output.
 */
void wyo_surface_send_leave(struct wyo_surface *surface,
		struct wlr_output *output);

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
const pixman_region32_t *wlr_region_from_resource(struct wl_resource *resource);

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
 * Drops ownership of the buffer (see wlr_buffer_drop() for more details) and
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
 * Drops ownership of the buffer (see wlr_buffer_drop() for more details) and
 * takes a reference to the DMA-BUF (by dup'ing its file descriptors) if a
 * consumer still has the buffer locked.
 */
bool dmabuf_buffer_drop(struct wlr_dmabuf_buffer *buffer);

/**
 * Creates a struct wlr_client_buffer from a given struct wlr_buffer by creating
 * a texture from it, and copying its struct wl_resource.
 */
struct wlr_client_buffer *wlr_client_buffer_create(struct wlr_buffer *buffer,
	struct wlr_renderer *renderer);
/**
 * Try to update the buffer's content.
 *
 * Fails if there's more than one reference to the buffer or if the texture
 * isn't mutable.
 */
bool wlr_client_buffer_apply_damage(struct wlr_client_buffer *client_buffer,
	struct wlr_buffer *next, const pixman_region32_t *damage);

/**
 * Return the DRM format of the buffer. If this buffer isn't shared
 * memory or a DMA-BUF, returns DRM_FORMAT_INVALID.
 */
uint32_t buffer_get_drm_format(struct wlr_buffer *buffer);


#endif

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

	struct wlr_drag *drag;
	struct wyo_xwayland_surface *drag_focus;
	struct wyo_xwayland_surface *drop_focus;

	const xcb_query_extension_reply_t *xfixes;
	const xcb_query_extension_reply_t *xres;
	uint32_t xfixes_major_version;
#if HAVE_XCB_ERRORS
	xcb_errors_context_t *errors_context;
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



#define INCR_CHUNK_SIZE (64 * 1024)

#define XDND_VERSION 5

struct wlr_primary_selection_source;

struct wyo_xwm_selection;

struct wlr_drag;
struct wlr_data_source;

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
bool data_source_is_xwayland(struct wlr_data_source *wlr_source);
bool primary_selection_source_is_xwayland(
	struct wlr_primary_selection_source *wlr_source);

void xwm_seat_handle_start_drag(struct wyo_xwm *xwm, struct wlr_drag *drag);

void xwm_selection_init(struct wyo_xwm_selection *selection,
	struct wyo_xwm *xwm, xcb_atom_t atom);
void xwm_selection_finish(struct wyo_xwm_selection *selection);

#endif
