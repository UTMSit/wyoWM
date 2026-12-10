#ifndef SERVER_H
#define SERVER_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server.h>
#include <wlr/backend.h>
#include <wlr/backend/session.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_management_v1.h>
#include "render.h"
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_cursor.h>

#if __has_include(<wlr/types/wlr_xdg_output_v1.h>)
#include <wlr/types/wlr_xdg_output_v1.h>
#elif __has_include(<wlr/types/wlr_xdg_output_manager_v1.h>)
#include <wlr/types/wlr_xdg_output_manager_v1.h>
#endif

#if __has_include(<wlr/xwayland.h>)
#include <wlr/xwayland.h>
#define WYO_HAS_XWAYLAND 1
#endif


#include "ipc.h"
#include "workspace.h"
#include "ext_workspace.h"
#include "config.h"
#include "xdg-activation-v1-protocol.h"
#include "view.h"
#include "output.h"
#include "layout.h"
#include "workspace.h"

struct Server;
struct View;
struct WyoXCursorManager;
struct wyo_pointer_constraints_v1;
struct WyoRelativePointerManager;
struct wlr_surface;
struct WyoLayerShell;
struct wlr_buffer;
struct wlr_drag;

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
    struct wlr_surface *surface;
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
    struct wlr_compositor *compositor;
    struct wlr_subcompositor *subcompositor;
    struct wlr_data_device_manager *data_device_manager;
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
    struct wlr_seat *seat;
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
    struct wlr_surface *focused_surface;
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
    void *xdg_output_manager;
#if defined(WYO_HAS_FOREIGN_TOPLEVEL)
    struct wyo_foreign_toplevel_manager_v1 *foreign_toplevel_manager;
#endif
    struct wyo_xdg_decoration_manager *xdg_decoration_manager;
#if defined(WYO_HAS_XWAYLAND)
    struct wlr_xwayland *xwayland;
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
    struct wlr_drag *dnd_drag;
    struct wlr_ext_workspace_manager_v1 *ext_workspace_manager;
    struct wlr_ext_workspace_group_handle_v1 *ext_workspace_group;
    struct wl_listener ext_workspace_commit;
    struct wl_listener ext_workspace_destroy_listener;
    struct wlr_output_manager_v1 *output_manager;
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
void server_focus_surface(struct Server *server, struct wlr_surface *surface);
void server_arrange(struct Server *server);
void server_reload_config(struct Server *server);
void server_xwayland_update_cursor(struct Server *server);
void server_update_output_manager_config(struct Server *server);
void server_apply_output_rules(struct Server *server);


struct wyo_xdg_activation_token_v1 {
	struct wyo_xdg_activation_v1 *activation;
	// The source surface that created the token.
	struct wlr_surface *surface; // can be NULL
	struct wlr_seat *seat; // can be NULL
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
	struct wlr_surface *surface;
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

#endif
