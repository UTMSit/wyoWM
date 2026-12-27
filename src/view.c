#include "view.h"
#include "server.h"
#include "viewporter-protocol.h"
#include "ext-foreign-toplevel-list-v1-protocol.h"
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include "tearing-control-v1-protocol.h"
#include "listener.h"
#include <stdlib.h>
#include <stdio.h>
#include <dlfcn.h>
#include <math.h>
#include <wlr/util/box.h>
#include <wlr/util/edges.h>
#include <ctype.h>
#include <string.h>
#include <assert.h>
#include <wlr/util/transform.h>
#if defined(WYO_HAS_XWAYLAND)
#include <xcb/xcb_icccm.h>
#endif

static void handle_map(struct wl_listener *listener, void *data);
static void handle_unmap(struct wl_listener *listener, void *data);
static void view_play_open_animation(View *view);
static void view_play_close_animation(View *view);
static void handle_destroy(struct wl_listener *listener, void *data);
static void handle_commit(struct wl_listener *listener, void *data);
static void handle_toplevel_destroy(struct wl_listener *listener, void *data);
static void handle_request_fullscreen(struct wl_listener *listener, void *data);
static void handle_request_move(struct wl_listener *listener, void *data);
static void handle_request_resize(struct wl_listener *listener, void *data);
static void handle_new_popup(struct wl_listener *listener, void *data);

const char *view_app_id(View *view) {
    if (!view) return "?";
    if (view->type == VIEW_TYPE_XDG && view->xdg.toplevel) {
        return view->xdg.toplevel->app_id ? view->xdg.toplevel->app_id : "?";
    }
#if defined(WYO_HAS_XWAYLAND)
    if (view->type == VIEW_TYPE_XWAYLAND && view->xwayland.xsurface) {
        return view->xwayland.xsurface->class ? view->xwayland.xsurface->class : "?";
    }
#endif
    return "?";
}
static void handle_scene_node_destroy(struct wl_listener *listener, void *data);
static void check_sticky(View *view);
static void handle_surface_destroy(struct wl_listener *listener, void *data);

static void apply_corner_radius_buffer(struct wyo_scene_buffer *buffer, int x, int y, void *data) {
    (void)x;
    (void)y;

    float radius = *(const float *)data;
    wyo_scene_buffer_set_corner_radius(buffer, radius);
}

static void view_apply_corner_radius(View *view, double radius) {
    if (!view || !view->scene_tree) return;
    if (radius < 0.0) radius = 0.0;

    // The border strips use the full config radius as their outer
    // inset, so the content arc must be concentric with the border
    // arc: content radius = outer radius - border width. Using the
    // same radius for both left a stepped notch at every corner.
    if (view->server) {
        radius -= view->server->config.border_width;
        if (radius < 0.0) radius = 0.0;
    }

    float r = (float)radius;
    wyo_scene_node_for_each_buffer(&view->scene_tree->node, apply_corner_radius_buffer, &r);
}

void view_set_minimized(View *view, bool minimized);
static void view_foreign_create(View *view);
static void view_foreign_destroy(View *view);
static void view_schedule_frame(View *view);

#if defined(WYO_HAS_FOREIGN_TOPLEVEL)
static void handle_foreign_activate(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, foreign_activate);
    (void)data;
    if (view->server && view->mapped) {
        if (view->minimized) view_set_minimized(view, false);
        server_focus_view(view->server, view);
    }
}
static void handle_foreign_close(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, foreign_close);
    (void)data;
    fprintf(stderr, "wyowm: foreign-toplevel close request for %s\n", view_app_id(view) ? view_app_id(view) : "?");
    view_close(view);
}
static void handle_foreign_set_fullscreen(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, foreign_set_fullscreen);
    struct wyo_foreign_toplevel_handle_v1_fullscreen_event *event = data;
    if (!view || !view->server || view->server->shutting_down) return;
    if (event->fullscreen != view->fullscreen) {
        view_toggle_fullscreen(view);
    }
    view_foreign_sync(view);
}
static void handle_foreign_set_maximized(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, foreign_set_maximized);
    struct wyo_foreign_toplevel_handle_v1_maximized_event *event = data;
    if (!view || !view->server || view->server->shutting_down) return;
    if (!view->mapped || !view->workspace || view->fullscreen) return;

    if (event->maximized && !view->tiled) {
        view->floating = false;
        dwindle_add_view(&view->workspace->layout, view);
        view->tiled = true;
    } else if (!event->maximized && view->tiled) {
        dwindle_remove_view(&view->workspace->layout, view);
        view->tiled = false;
        view->floating = true;
        view_center(view);
    }

    server_arrange(view->server);
    view_foreign_sync(view);
}
void view_set_minimized(View *view, bool minimized) {
    if (!view || !view->server || view->server->shutting_down) return;
    if (view->minimized == minimized) {
        view_foreign_sync(view);
        return;
    }
    view->minimized = minimized;
    if (minimized) {
        if (view->server->focused_view == view && view->root_tree) {
            View *cand = NULL, *fallback = NULL, *v;
            wl_list_for_each(v, &view->server->views, link) {
                if (v == view || v->minimized || !v->mapped || !v->output) continue;
                if (v->workspace == view->workspace) { cand = v; break; }
                if (!fallback) fallback = v;
            }
            server_focus_view(view->server, cand ? cand : fallback);
        }
        if (view->root_tree) {
            wyo_scene_node_set_enabled(&view->root_tree->node, false);
        }
    } else {
        if (view->mapped && view->output && !view->degenerate_hidden && view->root_tree) {
            wyo_scene_node_set_enabled(&view->root_tree->node, true);
        }
        view_schedule_frame(view);
    }
    view_foreign_sync(view);
}

static void handle_foreign_set_minimized(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, foreign_set_minimized);
    struct wyo_foreign_toplevel_handle_v1_minimized_event *event = data;
    if (!view || !event) return;
    view_set_minimized(view, event->minimized);
}

static void handle_xdg_request_show_window_menu(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xdg.request_show_window_menu);
    (void)data;
    /* wyo has no window-menu UI; the useful response to a
     * show-window-menu request is to activate the window. */
    if (!view || !view->server || view->server->shutting_down) return;
    if (!view->mapped) return;
    if (view->minimized) view_set_minimized(view, false);
    server_focus_view(view->server, view);
}

static void handle_xdg_request_minimize(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xdg.request_minimize);
    (void)data;
    if (!view || !view->mapped) return;
    view_set_minimized(view, true);
}

#if defined(WYO_HAS_XWAYLAND)
static void handle_xwayland_request_minimize(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xwayland.request_minimize);
    struct wyo_xwayland_minimize_event *event = data;
    if (!view || !event) return;
    view_set_minimized(view, event->minimize);
}
#endif

#if defined(WYO_HAS_XWAYLAND)
static void handle_xwayland_request_sticky(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xwayland.request_sticky);
    (void)data;
    if (!view || !view->server || view->server->shutting_down) return;
    if (!view->xwayland.xsurface) return;
    bool want = view->xwayland.xsurface->sticky;
    if (want && !view->sticky) {
        view->sticky = true;
        view->floating = true;
        if (view->tiled && view->workspace) {
            dwindle_remove_view(&view->workspace->layout, view);
            view->tiled = false;
        }
        if (view->workspace) {
            workspace_remove_view(view->workspace, view);
            view->workspace = NULL;
        }
        view_update_scene_parent(view);
    } else if (!want && view->sticky) {
        view->sticky = false;
        Output *out = view->output ? view->output : view->server->active_output;
        if (out && out->active_workspace) {
            workspace_add_view(out->active_workspace, view);
            view->floating = true;
            view_update_scene_parent(view);
            server_arrange(view->server);
        }
    }
}

static void handle_xwayland_request_above(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xwayland.request_above);
    (void)data;
    if (!view || !view->xwayland.xsurface || !view->root_tree) return;
    if (view->xwayland.xsurface->above) {
        wyo_scene_node_raise_to_top(&view->root_tree->node);
    }
}

static void handle_xwayland_request_below(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xwayland.request_below);
    (void)data;
    if (!view || !view->xwayland.xsurface || !view->root_tree) return;
    if (view->xwayland.xsurface->below) {
        wyo_scene_node_lower_to_bottom(&view->root_tree->node);
    }
}

static void handle_xwayland_request_skip(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xwayland.request_skip_taskbar);
    (void)data;
    if (!view || !view->xwayland.xsurface) return;
    if (view->xwayland.xsurface->skip_taskbar ||
        view->xwayland.xsurface->skip_pager) {
        view_foreign_destroy(view);
    } else {
        view_foreign_create(view);
        view_foreign_sync(view);
    }
}

static void handle_xwayland_request_skip_pager(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xwayland.request_skip_pager);
    (void)data;
    if (!view || !view->xwayland.xsurface) return;
    if (view->xwayland.xsurface->skip_taskbar ||
        view->xwayland.xsurface->skip_pager) {
        view_foreign_destroy(view);
    } else {
        view_foreign_create(view);
        view_foreign_sync(view);
    }
}
#endif

void view_set_demands_attention(View *view, bool want) {
    if (!view || !view->server || view->server->shutting_down) return;
    /* A focused window is already being looked at: pulsing its own
     * border red (e.g. terminal bell on Tab completion) only
     * confuses. */
    if (want && view->server->focused_view == view) {
        want = false;
    }
    view->demands_attention = want;
    if (want) {
        animation_set_target(&view->border_blend,
            view->border_blend.current > 0.5 ? 0.0 : 1.0,
            350, EASING_LINEAR, NULL);
        view_schedule_frame(view);
    } else {
        view_refresh_decorations(view);
    }
}

static void handle_xwayland_request_demands_attention(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xwayland.request_demands_attention);
    (void)data;
    if (!view || !view->xwayland.xsurface) return;
    view_set_demands_attention(view, view->xwayland.xsurface->demands_attention);
}

static void handle_foreign_destroy(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, foreign_destroy);
    (void)data;
    view->foreign_handle = NULL;
    view->foreign_output = NULL;
    listener_remove(&view->foreign_activate);
    listener_remove(&view->foreign_close);
    listener_remove(&view->foreign_set_fullscreen);
    listener_remove(&view->foreign_set_maximized);
    listener_remove(&view->foreign_destroy);
}
/* Defined with the ext-foreign-toplevel-list impl further below. */
static void wlr_ext_foreign_toplevel_handle_v1_set_identifier(
	struct wlr_ext_foreign_toplevel_handle_v1 *handle, const char *identifier);

static void view_foreign_sync_meta(View *view) {
	if (!view || (!view->foreign_handle && !view->extlist_handle)) return;

	const char *title = NULL;
	const char *app_id = NULL;

	if (view->type == VIEW_TYPE_XDG && view->xdg.toplevel) {
		title = view->xdg.toplevel->title;
		app_id = view->xdg.toplevel->app_id;
	}
#if defined(WYO_HAS_XWAYLAND)
	else if (view->type == VIEW_TYPE_XWAYLAND && view->xwayland.xsurface) {
		title = view->xwayland.xsurface->title;
		app_id = view->xwayland.xsurface->class;
	}
#endif

	char safe_title[2048];
	char safe_app_id[2048];

	snprintf(safe_title, sizeof(safe_title), "%s", title ? title : "");
	snprintf(safe_app_id, sizeof(safe_app_id), "%s", app_id ? app_id : "");

	if (view->foreign_handle) {
		wyo_foreign_toplevel_handle_v1_set_title(view->foreign_handle, safe_title);
		wyo_foreign_toplevel_handle_v1_set_app_id(view->foreign_handle, safe_app_id);
	}
	if (view->extlist_handle) {
		struct wlr_ext_foreign_toplevel_handle_v1_state state = {
			.title = safe_title,
			.app_id = safe_app_id,
		};
		wlr_ext_foreign_toplevel_handle_v1_update_state(view->extlist_handle, &state);
	}
}
static void view_foreign_create(View *view) {
    Server *server = view->server;
    if (!server) return;
#if defined(WYO_HAS_XWAYLAND)
    bool skip_extlist = view->type == VIEW_TYPE_XWAYLAND && view->xwayland.xsurface &&
        (view->xwayland.xsurface->skip_taskbar ||
         view->xwayland.xsurface->skip_pager);
#else
    bool skip_extlist = false;
#endif
    if (!skip_extlist && !view->extlist_handle &&
        server->ext_foreign_toplevel_list) {
        struct wlr_ext_foreign_toplevel_handle_v1_state empty = {0};
        view->extlist_handle = wlr_ext_foreign_toplevel_handle_v1_create(
            server->ext_foreign_toplevel_list, &empty);
        if (view->extlist_handle) {
            char identifier[32];
            snprintf(identifier, sizeof(identifier), "%p", (void *)view);
            wlr_ext_foreign_toplevel_handle_v1_set_identifier(
                view->extlist_handle, identifier);
        }
    }
    if (view->foreign_handle) return;
    if (!server->foreign_toplevel_manager) {
        view_foreign_sync_meta(view);
        return;
    }
#if defined(WYO_HAS_XWAYLAND)
    if (view->type == VIEW_TYPE_XWAYLAND && view->xwayland.xsurface &&
        (view->xwayland.xsurface->skip_taskbar ||
         view->xwayland.xsurface->skip_pager)) {
        return;
    }
#endif
    struct wyo_foreign_toplevel_handle_v1 *handle =
        wyo_foreign_toplevel_handle_v1_create(server->foreign_toplevel_manager);
    if (!handle) return;
    view->foreign_handle = handle;
    view->foreign_output = NULL;
    view->foreign_activated = false;
    view->foreign_maximized = false;
    view->foreign_fullscreen = false;
    view->foreign_minimized = false;
    wl_list_init(&view->foreign_activate.link);
    wl_list_init(&view->foreign_close.link);
    wl_list_init(&view->foreign_set_fullscreen.link);
    wl_list_init(&view->foreign_set_maximized.link);
    wl_list_init(&view->foreign_set_minimized.link);
    wl_list_init(&view->foreign_destroy.link);
    view->foreign_activate.notify = handle_foreign_activate;
    wl_signal_add(&handle->events.request_activate, &view->foreign_activate);
    view->foreign_close.notify = handle_foreign_close;
    wl_signal_add(&handle->events.request_close, &view->foreign_close);
    view->foreign_set_fullscreen.notify = handle_foreign_set_fullscreen;
    wl_signal_add(&handle->events.request_fullscreen, &view->foreign_set_fullscreen);
    view->foreign_set_maximized.notify = handle_foreign_set_maximized;
    wl_signal_add(&handle->events.request_maximize, &view->foreign_set_maximized);
    view->foreign_set_minimized.notify = handle_foreign_set_minimized;
    wl_signal_add(&handle->events.request_minimize, &view->foreign_set_minimized);
    view->foreign_destroy.notify = handle_foreign_destroy;
    wl_signal_add(&handle->events.destroy, &view->foreign_destroy);
    view_foreign_sync_meta(view);
}
static void view_foreign_destroy(View *view) {
    if (view->extlist_handle) {
        wlr_ext_foreign_toplevel_handle_v1_destroy(view->extlist_handle);
        view->extlist_handle = NULL;
    }
    if (!view->foreign_handle) return;
    struct wyo_foreign_toplevel_handle_v1 *handle = view->foreign_handle;
    listener_remove(&view->foreign_activate);
    listener_remove(&view->foreign_close);
    listener_remove(&view->foreign_set_fullscreen);
    listener_remove(&view->foreign_set_maximized);
    listener_remove(&view->foreign_set_minimized);
    listener_remove(&view->foreign_destroy);
    view->foreign_handle = NULL;
    view->foreign_output = NULL;
    wyo_foreign_toplevel_handle_v1_destroy(handle);
}
#else
static void view_foreign_sync_meta(View *view) {
    (void)view;
}
static void view_foreign_create(View *view) {
    (void)view;
}
static void view_foreign_destroy(View *view) {
    (void)view;
}
#endif
void view_foreign_sync(View *view) {
#if defined(WYO_HAS_FOREIGN_TOPLEVEL)
if (!view || !view->foreign_handle) return;
struct wyo_output *out = view->output ? view->output->wyo_output : NULL;
if (out != view->foreign_output) {
    if (view->foreign_output) {
        wyo_foreign_toplevel_handle_v1_output_leave(view->foreign_handle, view->foreign_output);
    }
    if (out) {
        wyo_foreign_toplevel_handle_v1_output_enter(view->foreign_handle, out);
    }
    view->foreign_output = out;
}
bool activated = view->server && view->server->focused_view == view;
if (activated != view->foreign_activated) {
    wyo_foreign_toplevel_handle_v1_set_activated(view->foreign_handle, activated);
    view->foreign_activated = activated;
}
if (view->tiled != view->foreign_maximized) {
    wyo_foreign_toplevel_handle_v1_set_maximized(view->foreign_handle, view->tiled);
    view->foreign_maximized = view->tiled;
}
if (view->fullscreen != view->foreign_fullscreen) {
    wyo_foreign_toplevel_handle_v1_set_fullscreen(view->foreign_handle, view->fullscreen);
    view->foreign_fullscreen = view->fullscreen;
}
if (view->minimized != view->foreign_minimized) {
    wyo_foreign_toplevel_handle_v1_set_minimized(view->foreign_handle, view->minimized);
    view->foreign_minimized = view->minimized;
}
#else
    (void)view;
#endif
}
static void handle_set_title(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, set_title);
    (void)data;
    view_foreign_sync_meta(view);
}

static void handle_set_app_id(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, set_app_id);
    (void)data;
    view_foreign_sync_meta(view);
    check_sticky(view);
}

static void handle_scene_node_destroy(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, scene_node_destroy);
    (void)data;

    listener_remove(&view->scene_node_destroy);
    view->scene_tree = NULL;
}

static void handle_destroy(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xdg.destroy);
    (void)data;

    view_destroy(view);
}
static void handle_request_fullscreen(struct wl_listener *listener, void *data) {
	View *view = wl_container_of(listener, view, xdg.request_fullscreen);
	(void)data;

	if (!view || !view->server || view->server->shutting_down) {
		return;
	}

	if (!view->mapped || !view->xdg.toplevel || !view->xdg.xdg_surface || !view->xdg.xdg_surface->initialized) {
		return;
	}

	bool requested = view->xdg.toplevel->requested.fullscreen;

	if (requested && !view->fullscreen) {
		view_toggle_fullscreen(view);
	} else if (!requested && view->fullscreen) {
		view_toggle_fullscreen(view);
	}
}

static void handle_request_move(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xdg.request_move);
    (void)data;

    if (!view || !view->server || view->server->shutting_down) return;
}

static void handle_request_resize(struct wl_listener *listener, void *data) {
View *view = wl_container_of(listener, view, xdg.request_resize);
(void)data;
if (!view || !view->server || view->server->shutting_down) return;
}

typedef struct PopupConstrain {
    View *view;
    struct wyo_xdg_popup *popup;
    struct wl_listener commit;
    struct wl_listener destroy;
} PopupConstrain;
static void popup_constrain_finish(PopupConstrain *pc) {
    listener_remove(&pc->commit);
    listener_remove(&pc->destroy);
    free(pc);
}
static void popup_constrain_destroy(struct wl_listener *listener, void *data) {
    PopupConstrain *pc = wl_container_of(listener, pc, destroy);
    (void)data;
    popup_constrain_finish(pc);
}
static void popup_constrain_commit(struct wl_listener *listener, void *data) {
    PopupConstrain *pc = wl_container_of(listener, pc, commit);
    (void)data;

    struct wyo_xdg_popup *popup = pc->popup;
    if (!popup->base || !popup->base->initialized) return;

    View *view = pc->view;
    Output *out = view ? view->output : NULL;
    if (!out) {
        popup_constrain_finish(pc);
        return;
    }

    if (!popup->parent ||
        !view->xdg.xdg_surface ||
        popup->parent != view->xdg.xdg_surface->surface) {
        popup_constrain_finish(pc);
        return;
    }

    int origin_x = view->x;
    int origin_y = view->y;

    if (view->root_tree) {
        origin_x = view->root_tree->node.x;
        origin_y = view->root_tree->node.y;
    }

    if (view->scene_tree) {
        origin_x += view->scene_tree->node.x;
        origin_y += view->scene_tree->node.y;
    }

    struct wlr_box box;
    box.x = out->x + out->usable_x - origin_x;
    box.y = out->y + out->usable_y - origin_y;
    box.width = out->usable_width;
    box.height = out->usable_height;

    wyo_xdg_popup_unconstrain_from_box(popup, &box);

    if (popup->base->data) {
        struct wyo_scene_tree *tree = popup->base->data;
        wyo_scene_node_raise_to_top(&tree->node);
    }

    popup_constrain_finish(pc);
}

static void popup_surface_destroy_notify(struct wl_listener *listener, void *data) {
    PopupSurface *popup_surface = wl_container_of(listener, popup_surface, destroy);
    (void)data;

    if (!wl_list_empty(&popup_surface->destroy.link)) {
        wl_list_remove(&popup_surface->destroy.link);
        wl_list_init(&popup_surface->destroy.link);
    }

    if (!wl_list_empty(&popup_surface->link)) {
        wl_list_remove(&popup_surface->link);
        wl_list_init(&popup_surface->link);
    }

    free(popup_surface);
}

static void handle_new_popup(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xdg.new_popup);
    struct wyo_xdg_popup *popup = data;

    if (!view || !popup || !popup->base || popup->base->data) return;

    struct wyo_scene_tree *parent = view->scene_tree ? view->scene_tree : view->root_tree;
    if (!parent) return;

    if (popup->parent &&
        view->xdg.xdg_surface &&
        popup->parent != view->xdg.xdg_surface->surface &&
        popup->parent->data) {
        parent = popup->parent->data;
    }

    struct wyo_scene_tree *popup_tree = wyo_scene_xdg_surface_create(parent, popup->base);
    if (!popup_tree) return;

    popup->base->data = popup_tree;

    if (popup->base->surface) {
        popup->base->surface->data = popup_tree;
    }

    if (view->server) {
        PopupSurface *popup_surface = calloc(1, sizeof(PopupSurface));

        if (popup_surface) {
            popup_surface->surface = popup->base->surface;

            wl_list_init(&popup_surface->link);
            wl_list_init(&popup_surface->destroy.link);

            popup_surface->destroy.notify = popup_surface_destroy_notify;
            wl_signal_add(&popup->base->surface->events.destroy, &popup_surface->destroy);

            wl_list_insert(&view->server->popup_surfaces, &popup_surface->link);
        }
    }

    wyo_scene_node_set_enabled(&popup_tree->node, true);
    wyo_scene_node_raise_to_top(&popup_tree->node);

    PopupConstrain *pc = calloc(1, sizeof(PopupConstrain));
    if (!pc) return;

    pc->view = view;
    pc->popup = popup;

    wl_list_init(&pc->commit.link);
    wl_list_init(&pc->destroy.link);

    pc->commit.notify = popup_constrain_commit;
    wl_signal_add(&popup->base->surface->events.commit, &pc->commit);

    pc->destroy.notify = popup_constrain_destroy;
    wl_signal_add(&popup->base->events.destroy, &pc->destroy);
}

static void apply_buffer_opacity(struct wyo_scene_buffer *buffer, int x, int y, void *data) {
    (void)x;
    (void)y;
    float opacity = *(const float *)data;
    if (opacity < 0.0f) opacity = 0.0f;
    if (opacity > 1.0f) opacity = 1.0f;
    wyo_scene_buffer_set_opacity(buffer, opacity);
}

void view_apply_opacity(View *view) {
    if (!view || !view->scene_tree) return;

    float opacity = (float)view->opacity.current;
    wyo_scene_node_for_each_buffer(&view->scene_tree->node, apply_buffer_opacity, &opacity);
}

static void view_schedule_frame(View *view) {
    if (!view || !view->server || view->server->shutting_down) return;

    Output *out = view->output ? view->output : view->server->active_output;
    if (out && out->wyo_output && out->wyo_output->enabled) {
        wyo_output_schedule_frame(out->wyo_output);
    }
}

static const float fallback_border_focused[4] = { 0.4f, 0.6f, 1.0f, 1.0f };
static const float fallback_border_unfocused[4] = { 0.3f, 0.3f, 0.35f, 1.0f };

static struct wyo_scene_buffer *view_find_surface_buffer(View *view) {
	if (!view || !view->scene_tree) return NULL;

	struct wyo_surface *root = NULL;
	if (view->type == VIEW_TYPE_XDG && view->xdg.xdg_surface) {
		root = view->xdg.xdg_surface->surface;
	}
#if defined(WYO_HAS_XWAYLAND)
	else if (view->type == VIEW_TYPE_XWAYLAND && view->xwayland.xsurface) {
		root = (struct wyo_surface *)view->xwayland.xsurface->surface;
	}
#endif
	if (!root) return NULL;

	struct wyo_scene_node *child;
	wl_list_for_each(child, &view->scene_tree->children, link) {
		if (child->type != WYO_SCENE_NODE_BUFFER) continue;
		struct wyo_scene_buffer *sb = wyo_scene_buffer_from_node(child);
		struct wyo_scene_surface *ss = wyo_scene_surface_try_from_buffer(sb);
		if (ss && ss->surface == root) return sb;
	}

	return NULL;
}

static void view_cache_buffer(View *view) {
    if (!view) return;
    struct wyo_scene_buffer *sb = view_find_surface_buffer(view);
    if (!sb || !sb->buffer) return;
    if (view->close_buffer == sb->buffer) return;
    struct wlr_buffer *old = view->close_buffer;
    view->close_buffer = sb->buffer;
    wyo_buffer_lock(sb->buffer);
    if (old) {
        wyo_buffer_unlock(old);
    }
}

static void view_visual_size(View *view, int *w_out, int *h_out) {
	double s = view->anim_scale.current;
	if (s < 0.01) s = 0.01;
	double bw = view->anim_w.current;
	double bh = view->anim_h.current;
	if (bw <= 0.0) bw = (double)view->width;
	if (bh <= 0.0) bh = (double)view->height;
	*w_out = (int)lround(bw * s);
	*h_out = (int)lround(bh * s);
	if (*w_out < 1) *w_out = 1;
	if (*h_out < 1) *h_out = 1;
}

static void view_apply_geometry(View *view) {
	if (!view || !view->root_tree) return;

	int vw = 0;
	int vh = 0;
	view_visual_size(view, &vw, &vh);

	struct wyo_scene_buffer *sb = view_find_surface_buffer(view);

	/*
	 * While a resize is dragged, never scale the client's buffer to the
	 * new geometry: that stretches the old content until the client
	 * commits a matching buffer. Show the buffer at its natural size,
	 * anchored to the edge opposite the grab, so the grabbed edge follows
	 * the pointer and the other edge stays put.
	 */
	if (sb && sb->buffer && view->server && view->server->drag.active &&
	    view->server->drag.resize && view->server->drag.view == view) {
		DragState *drag = &view->server->drag;
		struct wyo_scene_surface *ss = wyo_scene_surface_try_from_buffer(sb);
		int nw = ss && ss->surface ? ss->surface->current.width : sb->buffer->width;
		int nh = ss && ss->surface ? ss->surface->current.height : sb->buffer->height;
		if (nw <= 0) nw = sb->buffer->width;
		if (nh <= 0) nh = sb->buffer->height;

		int x = view->x;
		int y = view->y;
		if (drag->resize_left) x += view->width - nw;
		if (drag->resize_top) y += view->height - nh;

		wyo_scene_node_set_position(&view->root_tree->node, x, y);
		wyo_scene_buffer_set_dest_size(sb, nw, nh);
		return;
	}

	int cx = (int)lround(view->anim_x.current);
	int cy = (int)lround(view->anim_y.current);

	int x = cx - (int)lround((double)vw * 0.5);
	int y = cy - (int)lround((double)vh * 0.5);

	int old_x = view->root_tree->node.x;
	int old_y = view->root_tree->node.y;

	if (x != old_x || y != old_y) {
		wyo_scene_node_set_position(&view->root_tree->node, x, y);
	}

	if (sb && sb->buffer) {
		wyo_scene_buffer_set_dest_size(sb, vw, vh);
	}
}

static void view_update_xdg_tiled_state(View *view) {
	if (!view || view->type != VIEW_TYPE_XDG || !view->xdg.toplevel) return;
	if (!view->mapped) return;
	if (!view->xdg.xdg_surface || !view->xdg.xdg_surface->initialized) return;
	uint32_t edges = WLR_EDGE_NONE;
	if (view->tiled && !view->fullscreen) {
		edges = WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT;
	}
	/*
	 * wyo_xdg_toplevel_set_tiled() always schedules a configure, even when
	 * the state is unchanged. view_update_border() runs on every surface
	 * commit, so calling it unconditionally causes a configure/ack/commit
	 * feedback loop with the client.
	 */
	if (view->xdg.toplevel->scheduled.tiled == edges) {
		return;
	}
	wyo_xdg_toplevel_set_tiled(view->xdg.toplevel, edges);
}

static bool xwayland_surface_is_popup(struct wyo_xwayland_surface *xsurface);

static void view_update_border(View *view) {
	if (!view) return;
	if (view->mapped) {
		view_update_xdg_tiled_state(view);
	}
	int border_width = 2;
	const float *focused_color = fallback_border_focused;
	const float *unfocused_color = fallback_border_unfocused;
	if (view->server) {
		border_width = view->server->config.border_width;
		focused_color = view->server->config.border_color_focused;
		unfocused_color = view->server->config.border_color_unfocused;
	}
 bool enabled = border_width > 0 &&
                   (view->mapped || view->closing) &&
                   !view->fullscreen &&
                   view->width > 0 &&
                   view->height > 0;
    /* X11 popup menus are not windows: no border/highlight ring. */
#if defined(WYO_HAS_XWAYLAND)
    if (enabled && view->type == VIEW_TYPE_XWAYLAND && view->xwayland.xsurface &&
        xwayland_surface_is_popup(view->xwayland.xsurface)) {
        enabled = false;
    }
#endif
	bool enabled_changed = false;
	for (int i = 0; i < 4; i++) {
		if (view->border[i] && view->border[i]->node.enabled != enabled) {
			wyo_scene_node_set_enabled(&view->border[i]->node, enabled);
			enabled_changed = true;
		}
	}
	if (view->border_backdrop && view->border_backdrop->node.enabled != enabled) {
		wyo_scene_node_set_enabled(&view->border_backdrop->node, enabled);
		enabled_changed = true;
	}
	if (!enabled) return;
	int w = 0;
	int h = 0;
	view_visual_size(view, &w, &h);
	int radius = 0;
	if (view->server) {
		radius = (int)lround(view->server->config.corner_radius);
	}
	if (radius < 0) radius = 0;
	if (radius > w / 2) radius = w / 2;
	if (radius > h / 2) radius = h / 2;
	int horizontal_width = w + border_width * 2 - radius * 2;
	int vertical_height = h - radius * 2;
	if (horizontal_width < 0) horizontal_width = 0;
	if (vertical_height < 0) vertical_height = 0;
	if (view->border[0]) {
		wyo_scene_rect_set_size(view->border[0], horizontal_width, border_width);
		wyo_scene_node_set_position(&view->border[0]->node, -border_width + radius, -border_width);
	}
	if (view->border[1]) {
		wyo_scene_rect_set_size(view->border[1], horizontal_width, border_width);
		wyo_scene_node_set_position(&view->border[1]->node, -border_width + radius, h);
	}
	if (view->border[2]) {
		wyo_scene_rect_set_size(view->border[2], border_width, vertical_height);
		wyo_scene_node_set_position(&view->border[2]->node, -border_width, radius);
	}
	if (view->border[3]) {
		wyo_scene_rect_set_size(view->border[3], border_width, vertical_height);
		wyo_scene_node_set_position(&view->border[3]->node, w, radius);
	}
	// Rounded backdrop behind the content: sized to the full
	// window+border box with the outer corner radius (concentric
	// with the content arc). Only the ring outside the content
	// arc is visible, bounded by a true arc on both sides - no
	// square patch corners at the tips.
	if (view->border_backdrop) {
		wyo_scene_rect_set_size(view->border_backdrop,
			w + border_width * 2, h + border_width * 2);
		wyo_scene_node_set_position(&view->border_backdrop->node,
			-border_width, -border_width);
		wyo_scene_rect_set_corner_radius(view->border_backdrop, (float)radius);
		// Ring, not a solid rect: transparent clients must not
		// see the backdrop color through the whole window.
		int inner_radius = radius - border_width;
		if (inner_radius < 0) inner_radius = 0;
		wyo_scene_rect_set_inner(view->border_backdrop,
			(float)border_width, (float)inner_radius);
	}
	float t = (float)clamp01(view->border_blend.current);
	float color[4];
	for (int c = 0; c < 4; c++) {
		color[c] = unfocused_color[c] + (focused_color[c] - unfocused_color[c]) * t;
	}
	/* Demands-attention has no hardcoded colour: the pulse toggles
	 * border_blend between the configured unfocused/focused border
	 * colours (see view_set_demands_attention). Border appearance
	 * comes from config only. */
	for (int i = 0; i < 4; i++) {
		if (view->border[i]) {
			wyo_scene_rect_set_color(view->border[i], color);
		}
	}
	if (view->border_backdrop) {
		wyo_scene_rect_set_color(view->border_backdrop, color);
	}
	if (enabled_changed) {
		view_schedule_frame(view);
	}
}

void view_refresh_decorations(View *view) {
    if (!view) return;

    bool focused = view->server && view->server->focused_view == view;
    double target = focused ? 1.0 : 0.0;
    if (view->border_blend.target != target && !view->border_blend.active) {
        animation_set_target(&view->border_blend, target, 0, EASING_LINEAR, NULL);
    }

    view_update_border(view);
    view_apply_corner_radius(view, view->server ? view->server->config.corner_radius : 0.0);
}

#if defined(WYO_HAS_XWAYLAND)
static void handle_xwayland_associate(struct wl_listener *listener, void *data);
static void handle_xwayland_dissociate(struct wl_listener *listener, void *data);
static void handle_xwayland_map(struct wl_listener *listener, void *data);
static void handle_xwayland_unmap(struct wl_listener *listener, void *data);
static void handle_xwayland_request_configure(struct wl_listener *listener, void *data);
static void handle_xwayland_request_activate(struct wl_listener *listener, void *data);
static void handle_xwayland_request_close(struct wl_listener *listener, void *data);
static void handle_xwayland_destroy(struct wl_listener *listener, void *data);
static void handle_xwayland_commit(struct wl_listener *listener, void *data);
static void x11_popup_forget(Server *server, View *view);
static void xwayland_reveal_degenerate(View *view);

static void handle_xwayland_associate(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xwayland.associate);
    (void)data;
    struct wyo_xwayland_surface *xsurface = view->xwayland.xsurface;
    if (!xsurface || !xsurface->surface) return;
    view->scene_tree = wyo_scene_subsurface_tree_create(view->root_tree, (struct wyo_surface *)xsurface->surface);
    if (view->scene_tree) {
        wl_list_init(&view->scene_node_destroy.link);
        view->scene_node_destroy.notify = handle_scene_node_destroy;
        wl_signal_add(&view->scene_tree->node.events.destroy, &view->scene_node_destroy);
    }
    wl_list_init(&view->xwayland.map.link);
    wl_list_init(&view->xwayland.unmap.link);
    view->xwayland.map.notify = handle_xwayland_map;
    struct wyo_surface *xsurf = (struct wyo_surface *)xsurface->surface;
    wl_signal_add(&xsurf->events.map, &view->xwayland.map);
    view->xwayland.unmap.notify = handle_xwayland_unmap;
    wl_signal_add(&xsurf->events.unmap, &view->xwayland.unmap);
    wl_list_init(&view->xwayland.commit.link);
    view->xwayland.commit.notify = handle_xwayland_commit;
    wl_signal_add(&xsurf->events.commit, &view->xwayland.commit);
}

static void handle_xwayland_commit(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xwayland.commit);
    (void)data;
    if (!view || !view->mapped) return;
    xwayland_reveal_degenerate(view);
    view_foreign_sync_meta(view);
    view_cache_buffer(view);
}

static void handle_xwayland_dissociate(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xwayland.dissociate);
    (void)data;
    listener_remove(&view->xwayland.map);
    listener_remove(&view->xwayland.unmap);
    listener_remove(&view->xwayland.commit);
    x11_popup_forget(view->server, view);
    view->closing = false;
    view->closing_output = NULL;
    view->closing_scene = NULL;
    if (view->close_buffer) {
        wyo_buffer_unlock(view->close_buffer);
        view->close_buffer = NULL;
    }
    if (view->scene_tree) {
        wyo_scene_node_destroy(&view->scene_tree->node);
        view->scene_tree = NULL;
    }
}

static void xwayland_reveal_degenerate(View *view) {
	if (!view || !view->degenerate_hidden) return;

	struct wyo_xwayland_surface *xsurface = view->xwayland.xsurface;
	if (!xsurface) return;

	int width = xsurface->width;
	int height = xsurface->height;
	if (xsurface->surface && (width <= 0 || height <= 0)) {
		width = ((struct wyo_surface *)xsurface->surface)->current.width;
		height = ((struct wyo_surface *)xsurface->surface)->current.height;
	}
	if (width < 8 || height < 8) return;

	view->degenerate_hidden = false;
	if (view->root_tree) {
		wyo_scene_node_set_enabled(&view->root_tree->node, true);
	}
	if (view->scene_tree) {
		wyo_scene_node_set_enabled(&view->scene_tree->node, true);
	}
	if (view->server && !view->server->shutting_down) {
		server_view_mapped(view->server, view);
		view_foreign_create(view);
		view_foreign_sync(view);
		view_play_open_animation(view);
	}
}

/*
 * X11 menu windows grab the pointer while open: under a real X server every
 * click is redirected to them so they can dismiss themselves. A Wayland
 * compositor must emulate that, otherwise the menu never learns the user
 * clicked elsewhere and stays on screen forever.
 */
static bool xwayland_surface_is_menu(struct wyo_xwayland_surface *xsurface) {
    if (!xsurface) return false;
    return wyo_xwayland_surface_has_window_type(xsurface, WYO_XWAYLAND_NET_WM_WINDOW_TYPE_MENU) ||
           wyo_xwayland_surface_has_window_type(xsurface, WYO_XWAYLAND_NET_WM_WINDOW_TYPE_POPUP_MENU) ||
           wyo_xwayland_surface_has_window_type(xsurface, WYO_XWAYLAND_NET_WM_WINDOW_TYPE_DROPDOWN_MENU) ||
           wyo_xwayland_surface_has_window_type(xsurface, WYO_XWAYLAND_NET_WM_WINDOW_TYPE_COMBO) ||
           wyo_xwayland_surface_has_window_type(xsurface, WYO_XWAYLAND_NET_WM_WINDOW_TYPE_DND);
}

static bool xwayland_surface_is_popup(struct wyo_xwayland_surface *xsurface) {
    if (!xsurface || !xsurface->override_redirect) return false;
    return xwayland_surface_is_menu(xsurface) || xsurface->parent != NULL;
}

static void x11_popup_forget(Server *server, View *view) {
    if (!server || server->x11_popup_view != view) return;
    server->x11_popup_view = NULL;
    /* A parent menu of the closed one may still be mapped. */
    View *v;
    wl_list_for_each(v, &server->views, link) {
        if (v == view || !v->mapped || v->type != VIEW_TYPE_XWAYLAND) continue;
        if (v->xwayland.xsurface && xwayland_surface_is_popup(v->xwayland.xsurface)) {
            server->x11_popup_view = v;
            break;
        }
    }
}

static void handle_xwayland_map(struct wl_listener *listener, void *data) {
	View *view = wl_container_of(listener, view, xwayland.map);
	(void)data;
	if (!view || !view->server || view->server->shutting_down) return;

	view->mapped = true;

	/*
	 * Some X11 clients map a 1x1 placeholder before their real window.
	 * Keep it hidden until it grows, otherwise it shows up as a tiny
	 * ungrabable window in the middle of the screen (e.g. Steam startup).
	 */
	struct wyo_xwayland_surface *xsurface = view->xwayland.xsurface;
	int width = xsurface ? xsurface->width : view->width;
	int height = xsurface ? xsurface->height : view->height;
	if (width > 0 && height > 0 && (width < 8 || height < 8)) {
		view->degenerate_hidden = true;
		if (view->root_tree) {
			wyo_scene_node_set_enabled(&view->root_tree->node, false);
		}
		return;
	}

	animation_set_target(&view->opacity, 0.0, 0, EASING_LINEAR, NULL);
	view_apply_opacity(view);

	if (view->scene_tree) {
		wyo_scene_node_set_enabled(&view->scene_tree->node, true);
	}

	server_view_mapped(view->server, view);
	if (xsurface && xsurface->fullscreen && !view->fullscreen) {
		view_toggle_fullscreen(view);
	}
	if (xsurface && xwayland_surface_is_popup(xsurface)) {
		view->server->x11_popup_view = view;
	}
	view_foreign_create(view);
	view_foreign_sync(view);
	view_play_open_animation(view);
}

static void handle_xwayland_unmap(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xwayland.unmap);
    (void)data;
    if (!view || !view->server) return;
    if (view->server->shutting_down) return;
    if (!view->mapped) return;
    view->mapped = false;
    view->degenerate_hidden = false;
    x11_popup_forget(view->server, view);
    struct wyo_scene_buffer *sb = view_find_surface_buffer(view);
    struct wlr_buffer *buf = sb ? sb->buffer : NULL;
    if (!buf) {
        buf = view->close_buffer;
    }
    bool animate_close = buf != NULL &&
                         view->root_tree &&
                         view->width > 0 &&
                         view->height > 0;
    if (animate_close) {
        if (buf != view->close_buffer) {
            struct wlr_buffer *old = view->close_buffer;
            view->close_buffer = buf;
            wyo_buffer_lock(buf);
            if (old) {
                wyo_buffer_unlock(old);
            }
        }
        view->closing_scene = wyo_scene_buffer_create(view->root_tree, buf);
        if (view->closing_scene) {
            wyo_scene_buffer_set_dest_size(view->closing_scene, view->width, view->height);
            view->closing = true;
            view->closing_output = view->output;
            view_play_close_animation(view);
        } else {
            view->closing = false;
        }
    }
    if (view->scene_tree) {
        wyo_scene_node_set_enabled(&view->scene_tree->node, false);
    }
    server_view_unmapped(view->server, view);
}

static void handle_xwayland_request_configure(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xwayland.request_configure);
    struct wyo_xwayland_surface_configure_event *event = data;
    if (!view || !view->xwayland.xsurface || !event) return;
    if (!view->xwayland.xsurface->surface) return;
    xwayland_reveal_degenerate(view);
    if (view->floating || !view->tiled) {
        wyo_xwayland_surface_configure(event->surface, event->x, event->y, event->width, event->height);
        int rel_x = event->x;
        int rel_y = event->y;
        if (view->output) {
            rel_x -= view->output->x;
            rel_y -= view->output->y;
        }
        view_set_geometry(view, rel_x, rel_y, event->width, event->height);
    } else {
        wyo_xwayland_surface_configure(event->surface, view->x, view->y, view->width, view->height);
    }
}

static void handle_xwayland_request_activate(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xwayland.request_activate);
    (void)data;
    if (view && view->mapped && view->server) {
        server_focus_view(view->server, view);
    }
}

static void handle_xwayland_request_close(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xwayland.request_close);
    (void)data;
    if (view) {
        view_close(view);
    }
}

static void handle_xwayland_destroy(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xwayland.destroy);
    (void)data;
    if (view) {
        view_destroy(view);
    }
}

static void handle_xwayland_request_fullscreen(struct wl_listener *listener, void *data) {
    (void)data;
    View *view = wl_container_of(listener, view, xwayland.request_fullscreen);
    if (!view || !view->server || view->server->shutting_down) return;
    if (!view->mapped || !view->xwayland.xsurface) return;
    bool requested = view->xwayland.xsurface->fullscreen;
    if (requested && !view->fullscreen) {
        view_toggle_fullscreen(view);
    } else if (!requested && view->fullscreen) {
        view_toggle_fullscreen(view);
    }
}

View *view_create_xwayland(Server *server, struct wyo_xwayland_surface *xsurface) {
    View *view = calloc(1, sizeof(View));
    if (!view) return NULL;
    view->server = server;
    view->type = VIEW_TYPE_XWAYLAND;
    view->xwayland.xsurface = xsurface;
    view->width = xsurface->width > 0 ? xsurface->width : 800;
    view->height = xsurface->height > 0 ? xsurface->height : 600;
    struct wyo_scene_tree *view_parent = server->tiled_tree;
    if (!view_parent) {
	view_parent = server->view_tree;
    }
    if (!view_parent) {
	view_parent = server->scene_tree;
    }
    view->root_tree = wyo_scene_tree_create(view_parent);
    if (!view->root_tree) { free(view); return NULL; }
    for (int i = 0; i < 4; i++) {
        view->border[i] = wyo_scene_rect_create(view->root_tree, 0, 0, server->config.border_color_unfocused);
        if (!view->border[i]) { wyo_scene_node_destroy(&view->root_tree->node); free(view); return NULL; }
        wyo_scene_node_set_enabled(&view->border[i]->node, false);
    }
    view->border_backdrop = wyo_scene_rect_create(view->root_tree, 0, 0, server->config.border_color_unfocused);
    if (!view->border_backdrop) { wyo_scene_node_destroy(&view->root_tree->node); free(view); return NULL; }
    wyo_scene_node_set_enabled(&view->border_backdrop->node, false);
    animation_init(&view->opacity, 0.0);
    animation_init(&view->anim_x, 0.0);
    animation_init(&view->anim_y, 0.0);
    animation_init(&view->anim_w, 0.0);
    animation_init(&view->anim_h, 0.0);
    animation_init(&view->anim_scale, 1.0);
    animation_init(&view->border_blend, 0.0);
    xsurface->data = view;
	wl_list_init(&view->link);
	wl_list_init(&view->scene_node_destroy.link);
	wl_list_init(&view->decoration_destroy.link);
	wl_list_init(&view->decoration_request_mode.link);
	wl_list_init(&view->set_title.link);
	wl_list_init(&view->set_app_id.link);
	wl_list_init(&view->xwayland.associate.link);
    wl_list_init(&view->xwayland.dissociate.link);
    wl_list_init(&view->xwayland.request_configure.link);
    wl_list_init(&view->xwayland.request_activate.link);
    wl_list_init(&view->xwayland.request_close.link);
    wl_list_init(&view->xwayland.request_fullscreen.link);
    wl_list_init(&view->xwayland.request_minimize.link);
    wl_list_init(&view->xwayland.request_sticky.link);
    wl_list_init(&view->xwayland.request_above.link);
    wl_list_init(&view->xwayland.request_below.link);
    wl_list_init(&view->xwayland.request_skip_taskbar.link);
    wl_list_init(&view->xwayland.request_skip_pager.link);
    wl_list_init(&view->xwayland.request_demands_attention.link);
    wl_list_init(&view->xwayland.destroy.link);
    wl_list_init(&view->xwayland.map.link);
    wl_list_init(&view->xwayland.unmap.link);
    wl_list_init(&view->xwayland.commit.link);

    view->xwayland.associate.notify = handle_xwayland_associate;
    wl_signal_add(&xsurface->events.associate, &view->xwayland.associate);

    view->xwayland.dissociate.notify = handle_xwayland_dissociate;
    wl_signal_add(&xsurface->events.dissociate, &view->xwayland.dissociate);

    view->xwayland.request_configure.notify = handle_xwayland_request_configure;
    wl_signal_add(&xsurface->events.request_configure, &view->xwayland.request_configure);

    view->xwayland.request_activate.notify = handle_xwayland_request_activate;
    wl_signal_add(&xsurface->events.request_activate, &view->xwayland.request_activate);

    view->xwayland.request_close.notify = handle_xwayland_request_close;
    wl_signal_add(&xsurface->events.request_close, &view->xwayland.request_close);

    view->xwayland.request_fullscreen.notify = handle_xwayland_request_fullscreen;
    wl_signal_add(&xsurface->events.request_fullscreen, &view->xwayland.request_fullscreen);
    view->xwayland.request_minimize.notify = handle_xwayland_request_minimize;
    wl_signal_add(&xsurface->events.request_minimize, &view->xwayland.request_minimize);
    view->xwayland.request_sticky.notify = handle_xwayland_request_sticky;
    wl_signal_add(&xsurface->events.request_sticky, &view->xwayland.request_sticky);
    view->xwayland.request_above.notify = handle_xwayland_request_above;
    wl_signal_add(&xsurface->events.request_above, &view->xwayland.request_above);
    view->xwayland.request_below.notify = handle_xwayland_request_below;
    wl_signal_add(&xsurface->events.request_below, &view->xwayland.request_below);
    view->xwayland.request_skip_taskbar.notify = handle_xwayland_request_skip;
    wl_signal_add(&xsurface->events.request_skip_taskbar, &view->xwayland.request_skip_taskbar);
    view->xwayland.request_skip_pager.notify = handle_xwayland_request_skip_pager;
    wl_signal_add(&xsurface->events.request_skip_pager, &view->xwayland.request_skip_pager);
    view->xwayland.request_demands_attention.notify = handle_xwayland_request_demands_attention;
    wl_signal_add(&xsurface->events.request_demands_attention, &view->xwayland.request_demands_attention);

    view->xwayland.destroy.notify = handle_xwayland_destroy;
    wl_signal_add(&xsurface->events.destroy, &view->xwayland.destroy);
    wl_list_insert(&server->views, &view->link);
    return view;
}

#endif

static void handle_surface_destroy(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xdg.surface_destroy);
    (void)data;
    listener_remove(&view->xdg.commit);
    listener_remove(&view->xdg.map);
    listener_remove(&view->xdg.unmap);
    listener_remove(&view->xdg.surface_destroy);
}

View *view_create_xdg(Server *server, struct wyo_xdg_surface *xdg_surface, struct wyo_xdg_toplevel *toplevel) {
    View *view = calloc(1, sizeof(View));
    if (!view) return NULL;

    view->server = server;
    view->type = VIEW_TYPE_XDG;
    view->xdg.xdg_surface = xdg_surface;
    view->xdg.toplevel = toplevel;
    view->xdg.listeners_initialized = false;

    struct wyo_scene_tree *view_parent = server->tiled_tree;
    if (!view_parent) {
	view_parent = server->view_tree;
    }
    if (!view_parent) {
	view_parent = server->scene_tree;
    }
    view->root_tree = wyo_scene_tree_create(view_parent);
    if (!view->root_tree) {
        free(view);
        return NULL;
    }

    for (int i = 0; i < 4; i++) {
        view->border[i] = wyo_scene_rect_create(view->root_tree, 0, 0, server->config.border_color_unfocused);
        if (!view->border[i]) {
            wyo_scene_node_destroy(&view->root_tree->node);
            free(view);
            return NULL;
        }

        wyo_scene_node_set_enabled(&view->border[i]->node, false);
    }
    view->border_backdrop = wyo_scene_rect_create(view->root_tree, 0, 0, server->config.border_color_unfocused);
    if (!view->border_backdrop) {
        wyo_scene_node_destroy(&view->root_tree->node);
        free(view);
        return NULL;
    }
    wyo_scene_node_set_enabled(&view->border_backdrop->node, false);

    view->scene_tree = wyo_scene_xdg_surface_create(view->root_tree, xdg_surface);
    if (!view->scene_tree) {
        wyo_scene_node_destroy(&view->root_tree->node);
        free(view);
        return NULL;
    }

    animation_init(&view->opacity, 0.0);
    animation_init(&view->anim_x, 0.0);
    animation_init(&view->anim_y, 0.0);
    animation_init(&view->anim_w, 0.0);
    animation_init(&view->anim_h, 0.0);
    animation_init(&view->anim_scale, 1.0);
    animation_init(&view->border_blend, 0.0);
    xdg_surface->data = view;
    wl_list_init(&view->link);
    wl_list_init(&view->scene_node_destroy.link);
    wl_list_init(&view->decoration_destroy.link);
    wl_list_init(&view->decoration_request_mode.link);
    wl_list_init(&view->xdg.map.link);
    wl_list_init(&view->xdg.unmap.link);
    wl_list_init(&view->xdg.destroy.link);
    wl_list_init(&view->xdg.commit.link);
    wl_list_init(&view->xdg.toplevel_destroy.link);
	wl_list_init(&view->xdg.request_fullscreen.link);
	wl_list_init(&view->xdg.request_minimize.link);
	wl_list_init(&view->xdg.request_show_window_menu.link);
	wl_list_init(&view->xdg.request_move.link);
    wl_list_init(&view->xdg.request_resize.link);
    wl_list_init(&view->xdg.new_popup.link);
    wl_list_init(&view->xdg.surface_destroy.link);
    view->xdg.surface_destroy.notify = handle_surface_destroy;
    wl_signal_add(&xdg_surface->surface->events.destroy, &view->xdg.surface_destroy);
    wl_list_init(&view->set_title.link);
    wl_list_init(&view->set_app_id.link);

    view->scene_node_destroy.notify = handle_scene_node_destroy;
    wl_signal_add(&view->scene_tree->node.events.destroy, &view->scene_node_destroy);

    view->xdg.map.notify = handle_map;
    wl_signal_add(&xdg_surface->surface->events.map, &view->xdg.map);

    view->xdg.unmap.notify = handle_unmap;
    wl_signal_add(&xdg_surface->surface->events.unmap, &view->xdg.unmap);

    view->xdg.destroy.notify = handle_destroy;
    wl_signal_add(&xdg_surface->events.destroy, &view->xdg.destroy);

    view->xdg.commit.notify = handle_commit;
    wl_signal_add(&xdg_surface->surface->events.commit, &view->xdg.commit);

    view->xdg.toplevel_destroy.notify = handle_toplevel_destroy;
	wl_signal_add(&toplevel->events.destroy, &view->xdg.toplevel_destroy);
	view->xdg.request_fullscreen.notify = handle_request_fullscreen;
	wl_signal_add(&toplevel->events.request_fullscreen, &view->xdg.request_fullscreen);
	view->xdg.request_minimize.notify = handle_xdg_request_minimize;
	wl_signal_add(&toplevel->events.request_minimize, &view->xdg.request_minimize);
	view->xdg.request_show_window_menu.notify = handle_xdg_request_show_window_menu;
	wl_signal_add(&toplevel->events.request_show_window_menu, &view->xdg.request_show_window_menu);
	view->xdg.request_move.notify = handle_request_move;
    wl_signal_add(&toplevel->events.request_move, &view->xdg.request_move);

    view->xdg.request_resize.notify = handle_request_resize;
    wl_signal_add(&toplevel->events.request_resize, &view->xdg.request_resize);
    view->xdg.new_popup.notify = handle_new_popup;
    wl_signal_add(&xdg_surface->events.new_popup, &view->xdg.new_popup);
    view->set_title.notify = handle_set_title;
    wl_signal_add(&toplevel->events.set_title, &view->set_title);
    view->set_app_id.notify = handle_set_app_id;
    wl_signal_add(&toplevel->events.set_app_id, &view->set_app_id);
    view->xdg.listeners_initialized = true;

    wl_list_insert(&server->views, &view->link);

   	bool transient = toplevel->parent != NULL;
    if (!transient && xdg_surface->initialized) {
        struct wlr_box geo = xdg_surface->current.geometry;
        if (geo.width <= 0 || geo.height <= 0) {
            wyo_xdg_toplevel_set_size(toplevel, 800, 600);
        }
    }
	return view;
}

void view_destroy(View *view) {
    if (!view) return;

    Server *server = view->server;

    if (server && server->drag.view == view) {
        server->drag.active = false;
        server->drag.move = false;
        server->drag.resize = false;
        server->drag.view = NULL;
    }

    x11_popup_forget(server, view);

    if (server && !server->shutting_down) {
        server_view_destroyed(server, view);
    }

    view->closing = false;
    view->closing_output = NULL;
    if (view->closing_scene) {
        wyo_scene_node_destroy(&view->closing_scene->node);
        view->closing_scene = NULL;
    }
    if (view->close_buffer) {
        wyo_buffer_unlock(view->close_buffer);
        view->close_buffer = NULL;
    }

    if (view->type == VIEW_TYPE_XDG && view->xdg.listeners_initialized) {
		listener_remove(&view->decoration_request_mode);
		listener_remove(&view->xdg.surface_destroy);
		listener_remove(&view->xdg.map);
		listener_remove(&view->xdg.unmap);
		listener_remove(&view->xdg.destroy);
		listener_remove(&view->xdg.commit);
		listener_remove(&view->xdg.toplevel_destroy);
		listener_remove(&view->xdg.request_fullscreen);
		listener_remove(&view->xdg.request_minimize);
		listener_remove(&view->xdg.request_show_window_menu);
		listener_remove(&view->xdg.request_move);
		listener_remove(&view->xdg.request_resize);
		listener_remove(&view->xdg.new_popup);
		listener_remove(&view->set_title);
		listener_remove(&view->set_app_id);
		view->xdg.listeners_initialized = false;
	}
   #if defined(WYO_HAS_XWAYLAND)
	if (view->type == VIEW_TYPE_XWAYLAND) {
		listener_remove(&view->xwayland.associate);
		listener_remove(&view->xwayland.dissociate);
		listener_remove(&view->xwayland.request_configure);
		listener_remove(&view->xwayland.request_activate);
		listener_remove(&view->xwayland.request_close);
		listener_remove(&view->xwayland.request_fullscreen);
		listener_remove(&view->xwayland.request_minimize);
		listener_remove(&view->xwayland.request_sticky);
		listener_remove(&view->xwayland.request_above);
		listener_remove(&view->xwayland.request_below);
		listener_remove(&view->xwayland.request_skip_taskbar);
		listener_remove(&view->xwayland.request_skip_pager);
		listener_remove(&view->xwayland.request_demands_attention);
		listener_remove(&view->xwayland.destroy);
		listener_remove(&view->xwayland.map);
		listener_remove(&view->xwayland.unmap);
		listener_remove(&view->xwayland.commit);
	}
   #endif
    view_foreign_destroy(view);

    if (view->scene_tree) {
        listener_remove(&view->scene_node_destroy);
        view->scene_tree = NULL;
    } else {
        listener_remove(&view->scene_node_destroy);
    }

    listener_remove(&view->decoration_destroy);
    view->decoration = NULL;
    view->decoration_mode_set = false;

    if (view->root_tree) {
        wyo_scene_node_destroy(&view->root_tree->node);
        view->root_tree = NULL;

        for (int i = 0; i < 4; i++) {
            view->border[i] = NULL;
        }
        view->border_backdrop = NULL;
    }

    if (view->type == VIEW_TYPE_XDG && view->xdg.xdg_surface) {
        view->xdg.xdg_surface->data = NULL;
        view->xdg.xdg_surface = NULL;
    }

    if (view->type == VIEW_TYPE_XDG) {
        view->xdg.toplevel = NULL;
    }

    if (!wl_list_empty(&view->link)) {
        wl_list_remove(&view->link);
        wl_list_init(&view->link);
    }

    free(view);
}

void view_cleanup_for_shutdown(View *view) {
    if (!view) return;

    Server *server = view->server;

    if (server && server->drag.view == view) {
        server->drag.active = false;
        server->drag.move = false;
        server->drag.resize = false;
        server->drag.view = NULL;
    }

   	if (view->type == VIEW_TYPE_XDG && view->xdg.listeners_initialized) {
		listener_remove(&view->decoration_request_mode);
		listener_remove(&view->xdg.surface_destroy);
		listener_remove(&view->xdg.map);
		listener_remove(&view->xdg.unmap);
		listener_remove(&view->xdg.destroy);
		listener_remove(&view->xdg.commit);
		listener_remove(&view->xdg.toplevel_destroy);
		listener_remove(&view->xdg.request_fullscreen);
		listener_remove(&view->xdg.request_minimize);
		listener_remove(&view->xdg.request_show_window_menu);
		listener_remove(&view->xdg.request_move);
		listener_remove(&view->xdg.request_resize);
		listener_remove(&view->xdg.new_popup);
		listener_remove(&view->set_title);
		listener_remove(&view->set_app_id);
		view->xdg.listeners_initialized = false;
	}
   #if defined(WYO_HAS_XWAYLAND)
	if (view->type == VIEW_TYPE_XWAYLAND) {
		listener_remove(&view->xwayland.associate);
		listener_remove(&view->xwayland.dissociate);
		listener_remove(&view->xwayland.request_configure);
		listener_remove(&view->xwayland.request_activate);
		listener_remove(&view->xwayland.request_close);
		listener_remove(&view->xwayland.request_fullscreen);
		listener_remove(&view->xwayland.request_minimize);
		listener_remove(&view->xwayland.request_sticky);
		listener_remove(&view->xwayland.request_above);
		listener_remove(&view->xwayland.request_below);
		listener_remove(&view->xwayland.request_skip_taskbar);
		listener_remove(&view->xwayland.request_skip_pager);
		listener_remove(&view->xwayland.request_demands_attention);
		listener_remove(&view->xwayland.destroy);
		listener_remove(&view->xwayland.map);
		listener_remove(&view->xwayland.unmap);
		listener_remove(&view->xwayland.commit);
	}
   #endif
    view_foreign_destroy(view);

    if (view->scene_tree) {
        listener_remove(&view->scene_node_destroy);
        view->scene_tree = NULL;
    } else {
        listener_remove(&view->scene_node_destroy);
    }

    listener_remove(&view->decoration_destroy);
    view->decoration = NULL;
    view->decoration_mode_set = false;

    if (view->root_tree) {
        wyo_scene_node_destroy(&view->root_tree->node);
        view->root_tree = NULL;

        for (int i = 0; i < 4; i++) {
            view->border[i] = NULL;
        }
        view->border_backdrop = NULL;
    }

    if (view->type == VIEW_TYPE_XDG && view->xdg.xdg_surface) {
        view->xdg.xdg_surface->data = NULL;
    }

    if (!wl_list_empty(&view->link)) {
        wl_list_remove(&view->link);
        wl_list_init(&view->link);
    }

    free(view);
}

void view_update_scene_parent(View *view) {
	if (!view || !view->root_tree || !view->server) return;

	struct wyo_scene_tree *desired = NULL;

	if (view->fullscreen) {
		desired = view->server->fullscreen_tree;
	} else if (view->floating) {
		desired = view->server->floating_tree;
	} else {
		desired = view->server->tiled_tree;
	}

	if (!desired) {
		desired = view->server->view_tree;
	}

	if (!desired) {
		desired = view->server->scene_tree;
	}

	if (!desired) return;

	if (view->root_tree->node.parent != desired) {
		wyo_scene_node_reparent(&view->root_tree->node, desired);
	}
}

/*
 * Cache the client's min/max size hints. Fixed-size windows (min == max)
 * are dialogs/utility windows that must float instead of being tiled and
 * stretched, and floating resizes are clamped to these limits.
 */
void view_update_size_hints(View *view) {
    if (!view) return;

    int min_w = 0, min_h = 0, max_w = 0, max_h = 0;

    if (view->type == VIEW_TYPE_XDG && view->xdg.toplevel) {
        struct wyo_xdg_toplevel_state *state = &view->xdg.toplevel->current;
        min_w = (int)state->min_width;
        min_h = (int)state->min_height;
        max_w = (int)state->max_width;
        max_h = (int)state->max_height;
    }
#if defined(WYO_HAS_XWAYLAND)
    else if (view->type == VIEW_TYPE_XWAYLAND && view->xwayland.xsurface &&
             view->xwayland.xsurface->size_hints) {
        xcb_size_hints_t *hints = view->xwayland.xsurface->size_hints;
        min_w = hints->min_width;
        min_h = hints->min_height;
        max_w = hints->max_width;
        max_h = hints->max_height;
    }
#endif

    view->min_width = min_w > 0 ? min_w : 0;
    view->min_height = min_h > 0 ? min_h : 0;
    view->max_width = max_w > 0 ? max_w : 0;
    view->max_height = max_h > 0 ? max_h : 0;
}

void view_set_geometry(View *view, int x, int y, int width, int height) {
	if (!view) return;

	/*
	 * Ignore degenerate window geometries (e.g. a couple of pixels) that
	 * clients emit before their real size is known; rendering them as
	 * windows leaves stray tiny windows on screen.
	 */
	if (width > 0 && height > 0 && (width < 8 || height < 8)) {
		return;
	}

	int offset_x = 0;
	int offset_y = 0;

	if (view->output) {
		offset_x = view->output->x;
		offset_y = view->output->y;
	}

	int new_x = x + offset_x;
	int new_y = y + offset_y;

	int old_x = view->x;
	int old_y = view->y;
	int old_width = view->width;
	int old_height = view->height;

	bool size_changed = old_width != width || old_height != height;
	bool target_pos_changed = old_x != new_x || old_y != new_y;
	bool first = view->target_width <= 0 || view->target_height <= 0;

	double new_cx = (double)new_x + (double)width * 0.5;
	double new_cy = (double)new_y + (double)height * 0.5;

	int target_cx = (int)lround(new_cx);
	int target_cy = (int)lround(new_cy);

	int visual_cx = (int)lround(view->anim_x.current);
	int visual_cy = (int)lround(view->anim_y.current);
	int visual_w = (int)lround(view->anim_w.current);
	int visual_h = (int)lround(view->anim_h.current);

	bool visual_center_changed = visual_cx != target_cx || visual_cy != target_cy;
	bool visual_changed = visual_center_changed || visual_w != width || visual_h != height;

	bool anim_running = view->anim_x.active ||
		view->anim_y.active ||
		view->anim_w.active ||
		view->anim_h.active;

	view->x = new_x;
	view->y = new_y;
	view->width = width;
	view->height = height;
	view->target_x = new_x;
	view->target_y = new_y;
	view->target_width = width;
	view->target_height = height;

	int duration = 160;
	EasingCurve curve = EASING_EASE_OUT;
	const BezierCurve *bezier = NULL;

	if (view->server) {
		for (int i = 0; i < view->server->config.anim_rule_count; i++) {
			if (strcmp(view->server->config.anim_rules[i].type, "windows") == 0 &&
				view->server->config.anim_rules[i].enabled) {
				duration = view->server->config.anim_rules[i].duration_ms;

				for (int j = 0; j < view->server->config.bezier_count; j++) {
					if (strcmp(view->server->config.beziers[j].name,
							   view->server->config.anim_rules[i].curve_name) == 0) {
						bezier = &view->server->config.beziers[j].curve;
						curve = EASING_BEZIER;
						break;
					}
				}

				if (!bezier) {
					curve = (EasingCurve)view->server->config.anim_window_curve;
				}

				break;
			}
		}
	}

	if (duration < 0) {
		duration = 0;
	}

	bool animate = false;

	if (duration > 0 && view->mapped && !first && !view->dragging) {
		if (target_pos_changed || size_changed || visual_changed) {
			animate = true;
		}

		if (view->server &&
            (view->server->shutting_down || view->server->drag.view == view || view->server->drag.active)) {
            animate = false;
        }
	}

	if (animate) {
		animation_set_target(&view->anim_x, new_cx, duration, curve, bezier);
		animation_set_target(&view->anim_y, new_cy, duration, curve, bezier);
		animation_set_target(&view->anim_w, (double)width, duration, curve, bezier);
		animation_set_target(&view->anim_h, (double)height, duration, curve, bezier);

		if (view->output) {
			wyo_output_schedule_frame(view->output->wyo_output);
		}
	} else if (visual_changed || !anim_running) {
		animation_set_target(&view->anim_x, new_cx, 0, EASING_LINEAR, NULL);
		animation_set_target(&view->anim_y, new_cy, 0, EASING_LINEAR, NULL);
		animation_set_target(&view->anim_w, (double)width, 0, EASING_LINEAR, NULL);
		animation_set_target(&view->anim_h, (double)height, 0, EASING_LINEAR, NULL);
	}

	if (view->type == VIEW_TYPE_XDG &&
		view->xdg.toplevel &&
		view->xdg.xdg_surface &&
		view->xdg.xdg_surface->initialized &&
		size_changed) {
		wyo_xdg_toplevel_set_size(view->xdg.toplevel, width, height);
	}
#if defined(WYO_HAS_XWAYLAND)
	else if (view->type == VIEW_TYPE_XWAYLAND &&
			 view->xwayland.xsurface &&
			 view->xwayland.xsurface->surface &&
			 size_changed) {
		wyo_xwayland_surface_configure(view->xwayland.xsurface, view->x, view->y, width, height);
	}
#endif

	view_apply_geometry(view);
	view_update_border(view);
	view_foreign_sync(view);
	view_update_scene_parent(view);
}

void view_set_opacity(View *view, double opacity) {
    if (!view) return;

    animation_set_target(&view->opacity, opacity, 0, EASING_LINEAR, NULL);
    view_apply_opacity(view);
}

void view_focus(View *view) {
    if (!view) return;

    if (view->demands_attention) {
        view->demands_attention = false;
        view_update_border(view);
    }

    if (view->root_tree) {
        wyo_scene_node_raise_to_top(&view->root_tree->node);
    } else if (view->scene_tree) {
        wyo_scene_node_raise_to_top(&view->scene_tree->node);
    }

    if (view->type == VIEW_TYPE_XDG && view->xdg.toplevel && view->xdg.xdg_surface && view->xdg.xdg_surface->initialized) {
        wyo_xdg_toplevel_set_activated(view->xdg.toplevel, true);
    }

    #if defined(WYO_HAS_XWAYLAND)
        else if (view->type == VIEW_TYPE_XWAYLAND && view->xwayland.xsurface) {
            wyo_xwayland_surface_activate(view->xwayland.xsurface, true);
        }
    #endif

   	int duration = 160;
	EasingCurve curve = EASING_EASE_OUT;
	const BezierCurve *bezier = NULL;
	if (view->server && !view->server->shutting_down) {
		for (int i = 0; i < view->server->config.anim_rule_count; i++) {
			if (strcmp(view->server->config.anim_rules[i].type, "fade") == 0 && view->server->config.anim_rules[i].enabled) {
				duration = view->server->config.anim_rules[i].duration_ms;
				for (int j = 0; j < view->server->config.bezier_count; j++) {
					if (strcmp(view->server->config.beziers[j].name, view->server->config.anim_rules[i].curve_name) == 0) {
						bezier = &view->server->config.beziers[j].curve;
						curve = EASING_BEZIER;
						break;
					}
				}
				if (!bezier) curve = (EasingCurve)view->server->config.anim_opacity_curve;
				break;
			}
		}
	} else {
		duration = 0;
	}
	animation_set_target(&view->border_blend, 1.0, duration, curve, bezier);
    view_update_border(view);
    view_foreign_sync(view);

    if (view->output) {
        wyo_output_schedule_frame(view->output->wyo_output);
    }
}

void view_unfocus(View *view) {
    if (!view) return;

    if (view->type == VIEW_TYPE_XDG && view->xdg.toplevel && view->xdg.xdg_surface && view->xdg.xdg_surface->initialized) {
        wyo_xdg_toplevel_set_activated(view->xdg.toplevel, false);
    }

    #if defined(WYO_HAS_XWAYLAND)
        else if (view->type == VIEW_TYPE_XWAYLAND && view->xwayland.xsurface) {
            wyo_xwayland_surface_activate(view->xwayland.xsurface, false);
        }
    #endif

   	int duration = 160;
	EasingCurve curve = EASING_EASE_OUT;
	const BezierCurve *bezier = NULL;
	if (view->server && !view->server->shutting_down) {
		for (int i = 0; i < view->server->config.anim_rule_count; i++) {
			if (strcmp(view->server->config.anim_rules[i].type, "fade") == 0 && view->server->config.anim_rules[i].enabled) {
				duration = view->server->config.anim_rules[i].duration_ms;
				for (int j = 0; j < view->server->config.bezier_count; j++) {
					if (strcmp(view->server->config.beziers[j].name, view->server->config.anim_rules[i].curve_name) == 0) {
						bezier = &view->server->config.beziers[j].curve;
						curve = EASING_BEZIER;
						break;
					}
				}
				if (!bezier) curve = (EasingCurve)view->server->config.anim_opacity_curve;
				break;
			}
		}
	} else {
		duration = 0;
	}
	animation_set_target(&view->border_blend, 0.0, duration, curve, bezier);
    view_update_border(view);
    view_foreign_sync(view);

    if (view->output) {
        wyo_output_schedule_frame(view->output->wyo_output);
    }
}

static void handle_toplevel_destroy(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xdg.toplevel_destroy);
    (void)data;
    if (!view->xdg.listeners_initialized) return;
    listener_remove(&view->xdg.request_fullscreen);
		listener_remove(&view->xdg.request_minimize);
		listener_remove(&view->xdg.request_show_window_menu);
	listener_remove(&view->xdg.request_move);
	listener_remove(&view->xdg.request_resize);
	listener_remove(&view->xdg.toplevel_destroy);
    listener_remove(&view->set_title);
    listener_remove(&view->set_app_id);
    view->xdg.toplevel = NULL;
}

static bool app_id_in_sticky_list(const char *app_id, const char *sticky_apps) {
    if (!app_id || !*app_id || !sticky_apps || !*sticky_apps) return false;
    char *copy = strdup(sticky_apps);
    if (!copy) return false;
    bool found = false;
    char *saveptr = NULL;
    for (char *tok = strtok_r(copy, ",", &saveptr); tok; tok = strtok_r(NULL, ",", &saveptr)) {
        while (*tok && isspace((unsigned char)*tok)) tok++;
        char *end = tok + strlen(tok) - 1;
        while (end > tok && isspace((unsigned char)*end)) *end-- = '\0';
        if (*tok && strcasecmp(tok, app_id) == 0) {
            found = true;
            break;
        }
    }
    free(copy);
    return found;
}

static void check_sticky(View *view) {
	if (!view || !view->server || view->sticky || view->server->shutting_down) return;
	if (view->type != VIEW_TYPE_XDG || !view->xdg.toplevel) return;
	const char *app_id = view->xdg.toplevel->app_id;
	if (!app_id_in_sticky_list(app_id, view->server->config.sticky_apps)) return;

	view->sticky = true;
	view->floating = true;

	if (view->workspace) {
		workspace_remove_view(view->workspace, view);
		view->workspace = NULL;
	}
}

static bool window_rule_pattern_match(const char *pattern, const char *value) {
    if (!pattern || !value || !*pattern || !*value) return false;
    if (strcmp(pattern, "*") == 0) return true;
    return strcasecmp(pattern, value) == 0;
}

static const char *view_rule_match_value(View *view, WindowRuleMatchType type) {
    if (!view) return NULL;
    if (view->type == VIEW_TYPE_XDG && view->xdg.toplevel) {
        if (type == WINDOW_RULE_MATCH_APP_ID) return view->xdg.toplevel->app_id;
        if (type == WINDOW_RULE_MATCH_TITLE) return view->xdg.toplevel->title;
        return NULL;
    }
#if defined(WYO_HAS_XWAYLAND)
    if (view->type == VIEW_TYPE_XWAYLAND && view->xwayland.xsurface) {
        if (type == WINDOW_RULE_MATCH_CLASS) return view->xwayland.xsurface->class;
        if (type == WINDOW_RULE_MATCH_INSTANCE) return view->xwayland.xsurface->instance;
        if (type == WINDOW_RULE_MATCH_TITLE) return view->xwayland.xsurface->title;
        return NULL;
    }
#endif
    return NULL;
}

void view_apply_window_rules(View *view) {
    if (!view || !view->server || view->server->shutting_down) return;
    Server *server = view->server;
    if (server->config.window_rule_count <= 0) return;
    for (int i = 0; i < server->config.window_rule_count; i++) {
        const ConfigWindowRule *rule = &server->config.window_rules[i];
        const char *value = view_rule_match_value(view, rule->match_type);
        if (!window_rule_pattern_match(rule->pattern, value)) continue;
        switch (rule->action) {
        case WINDOW_RULE_ACTION_FLOAT:
            if (view->tiled && view->workspace) {
                dwindle_remove_view(&view->workspace->layout, view);
                view->tiled = false;
            }
            view->floating = true;
            if (view->output) {
                int width = view->width > 0 ? view->width : 640;
                int height = view->height > 0 ? view->height : 480;
                int x = (view->output->width - width) / 2;
                int y = (view->output->height - height) / 2;
                if (x < 0) x = 0;
                if (y < 0) y = 0;
                view_set_geometry(view, x, y, width, height);
            }
            break;
        case WINDOW_RULE_ACTION_TILE:
            if (view->floating && view->workspace) {
                view->floating = false;
                dwindle_add_view(&view->workspace->layout, view);
                view->tiled = true;
            }
            break;
        case WINDOW_RULE_ACTION_STICKY:
            view->sticky = true;
            view->floating = true;
            if (view->tiled && view->workspace) {
                dwindle_remove_view(&view->workspace->layout, view);
                view->tiled = false;
            }
            if (view->workspace) {
                workspace_remove_view(view->workspace, view);
                view->workspace = NULL;
            }
            break;
        case WINDOW_RULE_ACTION_FULLSCREEN:
            if (!view->fullscreen && view->mapped) {
                view_toggle_fullscreen(view);
            }
            break;
        case WINDOW_RULE_ACTION_CENTER:
            view_center(view);
            break;
        case WINDOW_RULE_ACTION_WORKSPACE: {
            Workspace *ws = workspace_find(server, rule->arg);
            if (!ws || view->workspace == ws) break;
            if (view->workspace) {
                workspace_remove_view(view->workspace, view);
            }
            view->floating = false;
            view->sticky = false;
            workspace_add_view(ws, view);
            view->tiled = true;
            if (!ws->output && view->root_tree) {
                wyo_scene_node_set_enabled(&view->root_tree->node, false);
            }
            break;
        }
        }
    }
}

static void view_play_open_animation(View *view) {
	if (!view || !view->server || view->server->shutting_down) return;

	double target_opacity = view->server->config.active_opacity;
	if (view->server->focused_view != view) {
		target_opacity = view->server->config.inactive_opacity;
	}
	if (target_opacity < 0.0) target_opacity = 0.0;
	if (target_opacity > 1.0) target_opacity = 1.0;

	int fade_ms = 250;
	int win_ms = 208;
	EasingCurve fade_curve = EASING_EASE_OUT;
	EasingCurve win_curve = EASING_EASE_OUT;
	const BezierCurve *fade_bez = NULL;
	const BezierCurve *win_bez = NULL;

	for (int i = 0; i < view->server->config.anim_rule_count; i++) {
		const ConfigAnimRule *rule = &view->server->config.anim_rules[i];
		if (!rule->enabled) continue;

		if (strcmp(rule->type, "fade") == 0) {
			fade_ms = rule->duration_ms;
			for (int j = 0; j < view->server->config.bezier_count; j++) {
				if (strcmp(view->server->config.beziers[j].name, rule->curve_name) == 0) {
					fade_bez = &view->server->config.beziers[j].curve;
					fade_curve = EASING_BEZIER;
					break;
				}
			}
		} else if (strcmp(rule->type, "windows") == 0) {
			win_ms = rule->duration_ms;
			for (int j = 0; j < view->server->config.bezier_count; j++) {
				if (strcmp(view->server->config.beziers[j].name, rule->curve_name) == 0) {
					win_bez = &view->server->config.beziers[j].curve;
					win_curve = EASING_BEZIER;
					break;
				}
			}
		}
	}

	if (fade_ms < 0) fade_ms = 0;
	if (win_ms < 0) win_ms = 0;

	animation_set_target(&view->opacity, 0.0, 0, EASING_LINEAR, NULL);
	view_apply_opacity(view);

	animation_set_target(&view->anim_scale, 0.92, 0, EASING_LINEAR, NULL);
	view_apply_geometry(view);

	animation_set_target(&view->opacity, target_opacity, fade_ms, fade_curve, fade_bez);
	animation_set_target(&view->anim_scale, 1.0, win_ms, win_curve, win_bez);

	if (view->output) {
		wyo_output_schedule_frame(view->output->wyo_output);
	}
}

static void view_play_close_animation(View *view) {
    if (!view || !view->server || view->server->shutting_down) return;
    int fade_ms = 250;
    int win_ms = 208;
    EasingCurve fade_curve = EASING_EASE_OUT;
    EasingCurve win_curve = EASING_EASE_OUT;
    const BezierCurve *fade_bez = NULL;
    const BezierCurve *win_bez = NULL;
    for (int i = 0; i < view->server->config.anim_rule_count; i++) {
        const ConfigAnimRule *rule = &view->server->config.anim_rules[i];
        if (!rule->enabled) continue;
        if (strcmp(rule->type, "fade") == 0) {
            fade_ms = rule->duration_ms;
            for (int j = 0; j < view->server->config.bezier_count; j++) {
                if (strcmp(view->server->config.beziers[j].name, rule->curve_name) == 0) {
                    fade_bez = &view->server->config.beziers[j].curve;
                    fade_curve = EASING_BEZIER;
                    break;
                }
            }
        } else if (strcmp(rule->type, "windows") == 0) {
            win_ms = rule->duration_ms;
            for (int j = 0; j < view->server->config.bezier_count; j++) {
                if (strcmp(view->server->config.beziers[j].name, rule->curve_name) == 0) {
                    win_bez = &view->server->config.beziers[j].curve;
                    win_curve = EASING_BEZIER;
                    break;
                }
            }
        }
    }
    if (fade_ms < 0) fade_ms = 0;
    if (win_ms < 0) win_ms = 0;
    animation_set_target(&view->opacity, 0.0, fade_ms, fade_curve, fade_bez);
    animation_set_target(&view->anim_scale, 0.92, win_ms, win_curve, win_bez);
    if (view->output) {
        wyo_output_schedule_frame(view->output->wyo_output);
    }
}

static void handle_map(struct wl_listener *listener, void *data) {
	View *view = wl_container_of(listener, view, xdg.map);
	(void)data;
	if (!view || !view->server || view->server->shutting_down) return;

 view->closing = false;
    view->closing_output = NULL;
    if (view->closing_scene) {
        wyo_scene_node_destroy(&view->closing_scene->node);
        view->closing_scene = NULL;
    }
    if (view->close_buffer) {
        wyo_buffer_unlock(view->close_buffer);
        view->close_buffer = NULL;
    }
    if (view->root_tree) {
        wyo_scene_node_set_enabled(&view->root_tree->node, true);
    }

	view->mapped = true;

	animation_set_target(&view->opacity, 0.0, 0, EASING_LINEAR, NULL);
	view_apply_opacity(view);

	if (view->scene_tree) {
		wyo_scene_node_set_enabled(&view->scene_tree->node, true);
	}

	server_view_mapped(view->server, view);

	if (view->xdg.toplevel && view->xdg.toplevel->requested.fullscreen && !view->fullscreen) {
		view_toggle_fullscreen(view);
	}

	view_foreign_create(view);
	view_foreign_sync(view);
	view_refresh_decorations(view);
	check_sticky(view);
	view_play_open_animation(view);
}

static void handle_unmap(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xdg.unmap);
    (void)data;
    if (!view || !view->server) return;
    if (view->server->shutting_down) return;
    if (!view->mapped) return;
    view->mapped = false;
    if (view->fullscreen) {
        view->fullscreen = false;
        view->saved_tiled = false;
    }
    struct wyo_scene_buffer *sb = view_find_surface_buffer(view);
    struct wlr_buffer *buf = sb ? sb->buffer : NULL;
    if (!buf) {
        buf = view->close_buffer;
    }
    bool animate_close = buf != NULL &&
                         view->root_tree &&
                         view->width > 0 &&
                         view->height > 0;
    if (animate_close) {
        if (buf != view->close_buffer) {
            struct wlr_buffer *old = view->close_buffer;
            view->close_buffer = buf;
            wyo_buffer_lock(buf);
            if (old) {
                wyo_buffer_unlock(old);
            }
        }
        view->closing_scene = wyo_scene_buffer_create(view->root_tree, buf);
        if (view->closing_scene) {
            wyo_scene_buffer_set_dest_size(view->closing_scene, view->width, view->height);
            view->closing = true;
            view->closing_output = view->output;
            view_play_close_animation(view);
        } else {
            view->closing = false;
        }
    }
    if (view->scene_tree) {
        wyo_scene_node_set_enabled(&view->scene_tree->node, false);
    }
    server_view_unmapped(view->server, view);
    view_foreign_destroy(view);
    view_refresh_decorations(view);
}

static void handle_commit(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, xdg.commit);
    (void)data;
    if (!view || !view->server || view->server->shutting_down) return;

    bool transient_commit = view->xdg.toplevel && view->xdg.toplevel->parent != NULL;
    /* Transient toplevels must still receive their initial configure
     * (below), otherwise spec-compliant clients that wait for the
     * first configure before drawing hang forever. */
    bool needs_initial_configure = view->xdg.xdg_surface &&
        !view->xdg.xdg_surface->configured;
    if ((!transient_commit || needs_initial_configure) &&
        !view->mapped &&
        view->xdg.xdg_surface &&
        view->xdg.xdg_surface->initialized &&
        view->xdg.toplevel &&
        view->width == 0 &&
        view->height == 0) {
        struct wlr_box geo = view->xdg.xdg_surface->current.geometry;
        if (geo.width <= 0 || geo.height <= 0) {
            wyo_xdg_toplevel_set_size(view->xdg.toplevel, 800, 600);
        }
    }

    if (view->decoration && !view->decoration_mode_set && view->xdg.xdg_surface && view->xdg.xdg_surface->initialized) {
        wyo_xdg_toplevel_decoration_set_mode(view->decoration, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        view->decoration_mode_set = true;
    }

    if (view->mapped) {
        view_cache_buffer(view);
        if (view->floating && !view->fullscreen && view->xdg.xdg_surface) {
            struct wlr_box geo = view->xdg.xdg_surface->current.geometry;
            if (geo.width > 0 && geo.height > 0 &&
                (geo.width != view->width || geo.height != view->height)) {
                view->width = geo.width;
                view->height = geo.height;
                view->target_width = geo.width;
                view->target_height = geo.height;
            }
        }
        view_foreign_sync(view);
        view_apply_geometry(view);
        view_refresh_decorations(view);
    }
}

void view_close(View *view) {
    if (!view || !view->mapped) return;
    fprintf(stderr, "wyowm: close requested for %s\n", view_app_id(view) ? view_app_id(view) : "?");
    if (view->type == VIEW_TYPE_XDG) {
        if (!view->xdg.xdg_surface || !view->xdg.toplevel) return;
        wyo_xdg_toplevel_send_close(view->xdg.toplevel);
    } else if (view->type == VIEW_TYPE_XWAYLAND) {
#if defined(WYO_HAS_XWAYLAND)
        if (!view->xwayland.xsurface) return;
        wyo_xwayland_surface_close(view->xwayland.xsurface);
#endif
    }
}

void view_toggle_fullscreen(View *view) {
	if (!view || !view->server || view->server->shutting_down) return;
	if (!view->output) return;

	Output *output = view->output;
	Server *server = view->server;

	if (view->fullscreen) {
		view->fullscreen = false;
		if (view->type == VIEW_TYPE_XDG && view->xdg.toplevel && view->xdg.xdg_surface && view->xdg.xdg_surface->initialized) {
			wyo_xdg_toplevel_set_fullscreen(view->xdg.toplevel, false);
		}

		if (view->saved_tiled) {
			view->saved_tiled = false;
			if (!view->tiled && view->workspace) {
				dwindle_add_view(&view->workspace->layout, view);
				view->tiled = true;
				server_arrange(server);
			}
		} else {
			int width = view->saved_width > 0 ? view->saved_width : view->width;
			int height = view->saved_height > 0 ? view->saved_height : view->height;
			if (width <= 0) width = 800;
			if (height <= 0) height = 600;
			view_set_geometry(view, view->saved_x, view->saved_y, width, height);
		}

		view_update_scene_parent(view);
		view_update_border(view);
		if (view->root_tree) {
			wyo_scene_node_raise_to_top(&view->root_tree->node);
		}
		server_arrange(server);
		return;
	}

	if (!view->mapped) return;

	view->saved_x = view->x - output->x;
	view->saved_y = view->y - output->y;
	view->saved_width = view->width;
	view->saved_height = view->height;
	view->saved_tiled = view->tiled;

	if (view->tiled && view->workspace) {
		dwindle_remove_view(&view->workspace->layout, view);
		view->tiled = false;
	}

	view->fullscreen = true;
	if (view->type == VIEW_TYPE_XDG && view->xdg.toplevel && view->xdg.xdg_surface && view->xdg.xdg_surface->initialized) {
		wyo_xdg_toplevel_set_fullscreen(view->xdg.toplevel, true);
	}

	view_set_geometry(view, 0, 0, output->width, output->height);
	view_update_border(view);

	if (view->root_tree && server->fullscreen_tree) {
		wyo_scene_node_reparent(&view->root_tree->node, server->fullscreen_tree);
		wyo_scene_node_raise_to_top(&view->root_tree->node);
	}

	server_arrange(server);
}

void view_center(View *view) {
	if (!view || !view->server || view->server->shutting_down) return;
	if (!view->output || view->fullscreen) return;

	Output *output = view->output;

	if (view->tiled && view->workspace) {
		dwindle_remove_view(&view->workspace->layout, view);
		view->tiled = false;
		view->floating = true;
	}

	int width = view->width > 0 ? view->width : 800;
	int height = view->height > 0 ? view->height : 600;

	int x = (output->width - width) / 2;
	int y = (output->height - height) / 2;

	if (x < 0) x = 0;
	if (y < 0) y = 0;

	view_set_geometry(view, x, y, width, height);
}

void view_move_by(View *view, int dx, int dy) {
    if (!view || view->fullscreen) return;
    if (view->width <= 0 || view->height <= 0) return;

    int offset_x = 0;
    int offset_y = 0;

    if (view->output) {
        offset_x = view->output->x;
        offset_y = view->output->y;
    }

    int rel_x = view->x - offset_x + dx;
    int rel_y = view->y - offset_y + dy;

    view_set_geometry(view, rel_x, rel_y, view->width, view->height);
}

bool view_frame_update(View *view, int64_t now_ms) {
    if (!view) return false;
    bool active = false;
    if (view->closing) {
        bool anim_active = view->anim_x.active ||
                           view->anim_y.active ||
                           view->anim_w.active ||
                           view->anim_h.active ||
                           view->anim_scale.active ||
                           view->opacity.active;
        if (!anim_active) {
            view->closing = false;
            view->closing_output = NULL;
            if (view->closing_scene) {
                wyo_scene_node_destroy(&view->closing_scene->node);
                view->closing_scene = NULL;
            }
            if (view->close_buffer) {
                wyo_buffer_unlock(view->close_buffer);
                view->close_buffer = NULL;
            }
            for (int i = 0; i < 4; i++) {
                if (view->border[i]) {
                    wyo_scene_node_set_enabled(&view->border[i]->node, false);
                }
            }
            if (view->border_backdrop) {
                wyo_scene_node_set_enabled(&view->border_backdrop->node, false);
            }
            return false;
        }
        active = true;
    }
    if (view->anim_x.active || view->anim_y.active || view->anim_w.active || view->anim_h.active || view->anim_scale.active) {
        animation_update(&view->anim_x, now_ms);
        animation_update(&view->anim_y, now_ms);
        animation_update(&view->anim_w, now_ms);
        animation_update(&view->anim_h, now_ms);
        animation_update(&view->anim_scale, now_ms);
        view_apply_geometry(view);
        view_update_border(view);
        active = true;
    }
    if (view->opacity.active) {
        animation_update(&view->opacity, now_ms);
        view_apply_opacity(view);
        active = true;
    }
    if (view->border_blend.active) {
        animation_update(&view->border_blend, now_ms);
        view_update_border(view);
        active = true;
        if (view->demands_attention && !view->border_blend.active) {
            animation_set_target(&view->border_blend,
                view->border_blend.current > 0.5 ? 0.0 : 1.0,
                350, EASING_LINEAR, NULL);
            active = true;
        }
    }
    if (view->closing && view->closing_scene) {
        int vw = 0;
        int vh = 0;
        view_visual_size(view, &vw, &vh);
        wyo_scene_buffer_set_dest_size(view->closing_scene, vw, vh);
        float close_opacity = (float)view->opacity.current;
        if (close_opacity < 0.0f) close_opacity = 0.0f;
        if (close_opacity > 1.0f) close_opacity = 1.0f;
        wyo_scene_buffer_set_opacity(view->closing_scene, close_opacity);
    }
    return active;
}


/*
 * Ported into wyoWM from wlroots 0.20.2 (MIT licensed, see
 * wlroots/LICENSE and the upstream copyright notices in the protocol
 * files). The pragma keeps the protocol glue's unused-parameter noise
 * out of the WM's own -Werror build.
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

/*
 * Viewporter protocol (view.c)
 *
 * Ported in-tree from wlroots 0.20.2 (MIT licensed, see wlroots/LICENSE
 * and the upstream copyright notices in the protocol files).
 */

struct WyoViewporter {
	struct wl_global *global;
	struct {
		struct wl_signal destroy;
	} events;
	struct wl_listener display_destroy;
};

struct WyoTearingControl {
	struct wl_client *client;
	struct wl_list link;
	struct wl_resource *resource;
	enum wp_tearing_control_v1_presentation_hint current, pending;
	struct {
		struct wl_signal set_hint;
		struct wl_signal destroy;
	} events;
	struct wyo_surface *surface;
	enum wp_tearing_control_v1_presentation_hint previous;
	struct wlr_addon addon;
	struct wyo_surface_synced synced;
	struct wl_listener surface_commit;
};

struct WyoTearingControlManager {
	struct wl_global *global;
	struct wl_list surface_hints;
	struct {
		struct wl_signal new_object;
		struct wl_signal destroy;
	} events;
	void *data;
	struct wl_listener display_destroy;
};

typedef struct WyoViewport WyoViewport;
typedef struct WyoViewporter WyoViewporter;
typedef struct WyoTearingControl WyoTearingControl;
typedef struct WyoTearingControlManager WyoTearingControlManager;

#define VIEWPORTER_VERSION 1

struct WyoViewport {
	struct wl_resource *resource;
	struct wyo_surface *surface;

	struct wlr_addon addon;

	struct wl_listener surface_client_commit;
};

static const struct wp_viewport_interface vp_impl;

// Returns NULL if the viewport is inert
static WyoViewport *vp_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wp_viewport_interface,
		&vp_impl));
	return wl_resource_get_user_data(resource);
}

static void vp_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void vp_handle_set_source(struct wl_client *client,
		struct wl_resource *resource, wl_fixed_t x_fixed, wl_fixed_t y_fixed,
		wl_fixed_t width_fixed, wl_fixed_t height_fixed) {
	WyoViewport *viewport = vp_from_resource(resource);
	if (viewport == NULL) {
		wl_resource_post_error(resource, WP_VIEWPORT_ERROR_NO_SURFACE,
			"wp_viewport.set_source sent after wl_surface has been destroyed");
		return;
	}

	struct wyo_surface_state *pending = &viewport->surface->pending;

	double x = wl_fixed_to_double(x_fixed);
	double y = wl_fixed_to_double(y_fixed);
	double width = wl_fixed_to_double(width_fixed);
	double height = wl_fixed_to_double(height_fixed);

	if (x == -1.0 && y == -1.0 && width == -1.0 && height == -1.0) {
		pending->viewport.has_src = false;
	} else if (x < 0 || y < 0 || width <= 0 || height <= 0) {
		wl_resource_post_error(resource, WP_VIEWPORT_ERROR_BAD_VALUE,
			"wl_viewport.set_source sent with invalid values");
		return;
	} else {
		pending->viewport.has_src = true;
	}

	pending->viewport.src.x = x;
	pending->viewport.src.y = y;
	pending->viewport.src.width = width;
	pending->viewport.src.height = height;

	pending->committed |= WYO_SURFACE_STATE_VIEWPORT;
}

static void vp_handle_set_destination(struct wl_client *client,
		struct wl_resource *resource, int32_t width, int32_t height) {
	WyoViewport *viewport = vp_from_resource(resource);
	if (viewport == NULL) {
		wl_resource_post_error(resource, WP_VIEWPORT_ERROR_NO_SURFACE,
			"wp_viewport.set_destination sent after wl_surface has been destroyed");
		return;
	}

	struct wyo_surface_state *pending = &viewport->surface->pending;

	if (width == -1 && height == -1) {
		pending->viewport.has_dst = false;
	} else if (width <= 0 || height <= 0) {
		wl_resource_post_error(resource, WP_VIEWPORT_ERROR_BAD_VALUE,
			"wl_viewport.set_destination sent with invalid values");
		return;
	} else {
		pending->viewport.has_dst = true;
	}

	pending->viewport.dst_width = width;
	pending->viewport.dst_height = height;

	pending->committed |= WYO_SURFACE_STATE_VIEWPORT;
}

static const struct wp_viewport_interface vp_impl = {
	.destroy = vp_handle_destroy,
	.set_source = vp_handle_set_source,
	.set_destination = vp_handle_set_destination,
};

static void vp_destroy(WyoViewport *viewport) {
	if (viewport == NULL) {
		return;
	}

	struct wyo_surface_state *pending = &viewport->surface->pending;
	pending->viewport.has_src = false;
	pending->viewport.has_dst = false;
	pending->committed |= WYO_SURFACE_STATE_VIEWPORT;

	wyo_addon_finish(&viewport->addon);

	wl_resource_set_user_data(viewport->resource, NULL);
	wl_list_remove(&viewport->surface_client_commit.link);
	free(viewport);
}

static void vp_surface_addon_destroy(struct wlr_addon *addon) {
	WyoViewport *viewport = wl_container_of(addon, viewport, addon);
	vp_destroy(viewport);
}

static const struct wlr_addon_interface vp_surface_addon_impl = {
	.name = "wlr_viewport",
	.destroy = vp_surface_addon_destroy,
};

static void vp_handle_resource_destroy(struct wl_resource *resource) {
	WyoViewport *viewport = vp_from_resource(resource);
	vp_destroy(viewport);
}

static bool vp_check_src_buffer_bounds(const struct wyo_surface_state *state) {
	int width = state->buffer_width / state->scale;
	int height = state->buffer_height / state->scale;
	wyo_output_transform_coords(state->transform, &width, &height);

	struct wlr_fbox box = state->viewport.src;
	return box.x + box.width <= width && box.y + box.height <= height;
}

static void vp_handle_surface_client_commit(struct wl_listener *listener,
		void *data) {
	WyoViewport *viewport =
		wl_container_of(listener, viewport, surface_client_commit);

	struct wyo_surface_state *state = &viewport->surface->pending;

	if (!state->viewport.has_dst &&
			(floor(state->viewport.src.width) != state->viewport.src.width ||
			floor(state->viewport.src.height) != state->viewport.src.height)) {
		wyo_surface_reject_pending(viewport->surface,
			viewport->resource, WP_VIEWPORT_ERROR_BAD_SIZE,
			"wl_viewport.set_source width and height must be integers "
			"when the destination rectangle is unset");
		return;
	}

	if (state->viewport.has_src && wyo_surface_state_has_buffer(state) &&
			!vp_check_src_buffer_bounds(state)) {
		wyo_surface_reject_pending(viewport->surface,
			viewport->resource, WP_VIEWPORT_ERROR_OUT_OF_BUFFER,
			"source rectangle out of buffer bounds");
		return;
	}
}

static void vp_viewporter_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void vp_viewporter_handle_get_viewport(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *surface_resource) {
	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);

	if (wyo_addon_find(&surface->addons, NULL, &vp_surface_addon_impl) != NULL) {
		wl_resource_post_error(resource, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS,
			"wp_viewport for this surface already exists");
		return;
	}

	WyoViewport *viewport = calloc(1, sizeof(*viewport));
	if (viewport == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	uint32_t version = wl_resource_get_version(resource);
	viewport->resource = wl_resource_create(client, &wp_viewport_interface,
		version, id);
	if (viewport->resource == NULL) {
		wl_client_post_no_memory(client);
		free(viewport);
		return;
	}
	wl_resource_set_implementation(viewport->resource, &vp_impl,
		viewport, vp_handle_resource_destroy);

	viewport->surface = surface;

	wyo_addon_init(&viewport->addon, &surface->addons, NULL, &vp_surface_addon_impl);

	viewport->surface_client_commit.notify = vp_handle_surface_client_commit;
	wl_signal_add(&surface->events.client_commit, &viewport->surface_client_commit);
}

static const struct wp_viewporter_interface vp_viewporter_impl = {
	.destroy = vp_viewporter_handle_destroy,
	.get_viewport = vp_viewporter_handle_get_viewport,
};

static void vp_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	WyoViewporter *viewporter = data;

	struct wl_resource *resource = wl_resource_create(client,
		&wp_viewporter_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &vp_viewporter_impl, viewporter, NULL);
}

static void vp_handle_display_destroy(struct wl_listener *listener, void *data) {
	WyoViewporter *viewporter =
		wl_container_of(listener, viewporter, display_destroy);
	wl_signal_emit_mutable(&viewporter->events.destroy, NULL);

	assert(wl_list_empty(&viewporter->events.destroy.listener_list));

	wl_global_destroy(viewporter->global);
	free(viewporter);
}

void wyo_viewporter_create(struct wl_display *display) {
	WyoViewporter *viewporter = calloc(1, sizeof(*viewporter));
	if (viewporter == NULL) {
		return;
	}

	viewporter->global = wl_global_create(display, &wp_viewporter_interface,
		VIEWPORTER_VERSION, viewporter, vp_bind);
	if (viewporter->global == NULL) {
		free(viewporter);
		return;
	}

	wl_signal_init(&viewporter->events.destroy);

	viewporter->display_destroy.notify = vp_handle_display_destroy;
	wl_display_add_destroy_listener(display, &viewporter->display_destroy);
}


/*
 * Tearing control protocol (view.c)
 *
 * Ported in-tree from wlroots 0.20.2 (MIT licensed, see wlroots/LICENSE
 * and the upstream copyright notices in the protocol files).
 */
#define TEARING_CONTROL_MANAGER_VERSION 1

static const struct wp_tearing_control_manager_v1_interface tc_manager_impl;
static const struct wp_tearing_control_v1_interface tc_control_impl;

static WyoTearingControlManager *tc_manager_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wp_tearing_control_manager_v1_interface,
		&tc_manager_impl));
	return wl_resource_get_user_data(resource);
}

static WyoTearingControl *tc_hint_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wp_tearing_control_v1_interface,
		&tc_control_impl));
	return wl_resource_get_user_data(resource);
}

static void tc_destroy_hint(WyoTearingControl *hint) {
	if (hint == NULL) {
		return;
	}

	wl_signal_emit_mutable(&hint->events.destroy, NULL);

	assert(wl_list_empty(&hint->events.set_hint.listener_list));
	assert(wl_list_empty(&hint->events.destroy.listener_list));

	wl_list_remove(&hint->link);
	wl_resource_set_user_data(hint->resource, NULL);

	wyo_addon_finish(&hint->addon);
	wyo_surface_synced_finish(&hint->synced);
	wl_list_remove(&hint->surface_commit.link);

	free(hint);
}

static void tc_surface_addon_destroy(struct wlr_addon *addon) {
	WyoTearingControl *hint = wl_container_of(addon, hint, addon);

	tc_destroy_hint(hint);
}

static const struct wlr_addon_interface tc_surface_addon_impl = {
	.name = "wp_tearing_control_v1",
	.destroy = tc_surface_addon_destroy,
};

static void tc_resource_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void tc_handle_resource_destroy(struct wl_resource *resource) {
	WyoTearingControl *hint = tc_hint_from_resource(resource);
	tc_destroy_hint(hint);
}

static void tc_handle_set_presentation_hint(struct wl_client *client,
		struct wl_resource *resource, uint32_t hint) {
	WyoTearingControl *surface_hint =
		tc_hint_from_resource(resource);
	surface_hint->pending = hint;
}

static const struct wp_tearing_control_v1_interface tc_control_impl = {
	.destroy = tc_resource_handle_destroy,
	.set_presentation_hint = tc_handle_set_presentation_hint,
};

static const struct wyo_surface_synced_impl tc_surface_synced_impl = {
	.state_size = sizeof(enum wp_tearing_control_v1_presentation_hint),
};

static void tc_handle_surface_commit(struct wl_listener *listener, void *data) {
	WyoTearingControl *hint = wl_container_of(listener, hint, surface_commit);

	if (hint->current != hint->previous) {
		wl_signal_emit_mutable(&hint->events.set_hint, NULL);
	}

	hint->previous = hint->current;
}

static void tc_manager_handle_get_control(
		struct wl_client *client, struct wl_resource *resource, uint32_t id,
		struct wl_resource *surface_resource) {
	WyoTearingControlManager *manager = tc_manager_from_resource(resource);
	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);

	if (wyo_addon_find(&surface->addons, manager, &tc_surface_addon_impl) != NULL) {
		wl_resource_post_error(resource,
			WP_TEARING_CONTROL_MANAGER_V1_ERROR_TEARING_CONTROL_EXISTS,
			"Tearing control object already exists!");
		return;
	}

	WyoTearingControl *hint = calloc(1, sizeof(*hint));
	if (!hint) {
		wl_client_post_no_memory(client);
		return;
	}

	if (!wyo_surface_synced_init(&hint->synced, surface,
			&tc_surface_synced_impl, &hint->pending, &hint->current)) {
		free(hint);
		wl_client_post_no_memory(client);
		return;
	}

	struct wl_resource *created_resource =
		wl_resource_create(client, &wp_tearing_control_v1_interface,
			wl_resource_get_version(resource), id);

	if (created_resource == NULL) {
		free(hint);
		wl_resource_post_no_memory(resource);
		return;
	}

	wl_resource_set_implementation(created_resource, &tc_control_impl,
		hint, tc_handle_resource_destroy);

	hint->client = client;
	hint->resource = created_resource;
	hint->surface = surface;
	wyo_addon_init(&hint->addon, &hint->surface->addons, manager, &tc_surface_addon_impl);

	wl_signal_init(&hint->events.set_hint);
	wl_signal_init(&hint->events.destroy);

	hint->surface_commit.notify = tc_handle_surface_commit;
	wl_signal_add(&surface->events.commit, &hint->surface_commit);

	wl_list_insert(&manager->surface_hints, &hint->link);

	wl_signal_emit_mutable(&manager->events.new_object, hint);
}

static const struct wp_tearing_control_manager_v1_interface tc_manager_impl = {
	.destroy = tc_resource_handle_destroy,
	.get_tearing_control = tc_manager_handle_get_control,
};

static void tc_bind(struct wl_client *wl_client, void *data,
		uint32_t version, uint32_t id) {
	WyoTearingControlManager *manager = data;

	struct wl_resource *wl_resource = wl_resource_create(wl_client,
		&wp_tearing_control_manager_v1_interface, version, id);
	if (wl_resource == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}
	wl_resource_set_implementation(wl_resource, &tc_manager_impl, manager, NULL);
}

static void tc_handle_display_destroy(struct wl_listener *listener, void *data) {
	WyoTearingControlManager *manager =
		wl_container_of(listener, manager, display_destroy);

	wl_signal_emit_mutable(&manager->events.destroy, NULL);

	assert(wl_list_empty(&manager->events.new_object.listener_list));
	assert(wl_list_empty(&manager->events.destroy.listener_list));

	WyoTearingControl *hint, *tmp;
	wl_list_for_each_safe(hint, tmp, &manager->surface_hints, link) {
		tc_destroy_hint(hint);
	}

	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

void wyo_tearing_control_manager_create(
		struct wl_display *display, uint32_t version) {
	assert(version <= TEARING_CONTROL_MANAGER_VERSION);

	WyoTearingControlManager *manager = calloc(1, sizeof(*manager));
	if (!manager) {
		fprintf(stderr, "wyowm: tearing control allocation failed\n");
		return;
	}

	wl_signal_init(&manager->events.new_object);
	wl_signal_init(&manager->events.destroy);

	wl_list_init(&manager->surface_hints);

	manager->display_destroy.notify = tc_handle_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	manager->global = wl_global_create(display, &wp_tearing_control_manager_v1_interface,
		version, manager, tc_bind);

	if (manager->global == NULL) {
		wl_list_remove(&manager->display_destroy.link);
		free(manager);
	}
}

#pragma GCC diagnostic pop

/* ------------------------------------------------------------------ */
/* xdg-shell and xdg-decoration, ported from wlroots 0.20.2 (MIT).    */
/* ------------------------------------------------------------------ */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"


bool is_utf8(const char *string);

void create_xdg_surface(struct wyo_xdg_client *client, struct wyo_surface *wyo_surface,
	uint32_t id);
void destroy_xdg_surface(struct wyo_xdg_surface *surface);
bool set_xdg_surface_role(struct wyo_xdg_surface *surface, enum wyo_xdg_surface_role role);
void set_xdg_surface_role_object(struct wyo_xdg_surface *surface,
	struct wl_resource *role_resource);
void create_xdg_positioner(struct wyo_xdg_client *client, uint32_t id);
void create_xdg_popup(struct wyo_xdg_surface *surface,
	struct wyo_xdg_surface *parent,
	struct wyo_xdg_positioner *positioner, uint32_t id);
void reset_xdg_popup(struct wyo_xdg_popup *popup);
void destroy_xdg_popup(struct wyo_xdg_popup *popup);
void handle_xdg_popup_client_commit(struct wyo_xdg_popup *popup);
struct wyo_xdg_popup_configure *send_xdg_popup_configure(struct wyo_xdg_popup *popup);
void handle_xdg_popup_ack_configure(struct wyo_xdg_popup *popup,
	struct wyo_xdg_popup_configure *configure);
void create_xdg_toplevel(struct wyo_xdg_surface *surface, uint32_t id);
void reset_xdg_toplevel(struct wyo_xdg_toplevel *toplevel);
void destroy_xdg_toplevel(struct wyo_xdg_toplevel *toplevel);
void handle_xdg_toplevel_client_commit(struct wyo_xdg_toplevel *toplevel);
struct wyo_xdg_toplevel_configure *send_xdg_toplevel_configure(struct wyo_xdg_toplevel *toplevel);
void handle_xdg_toplevel_ack_configure(struct wyo_xdg_toplevel *toplevel,
	struct wyo_xdg_toplevel_configure *configure);

#define WM_BASE_VERSION 7

static const struct xdg_wm_base_interface xdg_shell_impl;

static struct wyo_xdg_client *xdg_client_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &xdg_wm_base_interface,
		&xdg_shell_impl));
	return wl_resource_get_user_data(resource);
}

static void xdg_shell_handle_create_positioner(struct wl_client *wl_client,
		struct wl_resource *resource, uint32_t id) {
	struct wyo_xdg_client *client =
		xdg_client_from_resource(resource);
	create_xdg_positioner(client, id);
}

static void xdg_shell_handle_get_xdg_surface(struct wl_client *wl_client,
		struct wl_resource *client_resource, uint32_t id,
		struct wl_resource *surface_resource) {
	struct wyo_xdg_client *client =
		xdg_client_from_resource(client_resource);
	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);
	create_xdg_surface(client, surface, id);
}

static void xdg_shell_handle_pong(struct wl_client *wl_client,
		struct wl_resource *resource, uint32_t serial) {
	struct wyo_xdg_client *client = xdg_client_from_resource(resource);

	if (client->ping_serial != serial) {
		return;
	}

	wl_event_source_timer_update(client->ping_timer, 0);
	client->ping_serial = 0;
}

static void xdg_shell_handle_destroy(struct wl_client *wl_client,
		struct wl_resource *resource) {
	struct wyo_xdg_client *client = xdg_client_from_resource(resource);

	if (!wl_list_empty(&client->surfaces)) {
		wl_resource_post_error(client->resource,
			XDG_WM_BASE_ERROR_DEFUNCT_SURFACES,
			"xdg_wm_base was destroyed before children");
		return;
	}

	wl_resource_destroy(resource);
}

static const struct xdg_wm_base_interface xdg_shell_impl = {
	.destroy = xdg_shell_handle_destroy,
	.create_positioner = xdg_shell_handle_create_positioner,
	.get_xdg_surface = xdg_shell_handle_get_xdg_surface,
	.pong = xdg_shell_handle_pong,
};

static void xdg_client_handle_resource_destroy(struct wl_resource *resource) {
	struct wyo_xdg_client *client = xdg_client_from_resource(resource);

	struct wyo_xdg_surface *surface, *tmp = NULL;
	wl_list_for_each_safe(surface, tmp, &client->surfaces, link) {
		destroy_xdg_surface(surface);
	}

	if (client->ping_timer != NULL) {
		wl_event_source_remove(client->ping_timer);
	}

	wl_list_remove(&client->link);
	free(client);
}

static int xdg_client_ping_timeout(void *user_data) {
	struct wyo_xdg_client *client = user_data;

	struct wyo_xdg_surface *surface;
	wl_list_for_each(surface, &client->surfaces, link) {
		wl_signal_emit_mutable(&surface->events.ping_timeout, NULL);
	}

	client->ping_serial = 0;
	return 1;
}

static void xdg_shell_bind(struct wl_client *wl_client, void *data,
		uint32_t version, uint32_t id) {
	struct wyo_xdg_shell *xdg_shell = data;

	struct wyo_xdg_client *client = calloc(1, sizeof(*client));
	if (client == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}

	wl_list_init(&client->surfaces);

	client->resource =
		wl_resource_create(wl_client, &xdg_wm_base_interface, version, id);
	if (client->resource == NULL) {
		free(client);
		wl_client_post_no_memory(wl_client);
		return;
	}
	client->client = wl_client;
	client->shell = xdg_shell;

	wl_resource_set_implementation(client->resource, &xdg_shell_impl, client,
		xdg_client_handle_resource_destroy);
	wl_list_insert(&xdg_shell->clients, &client->link);

	struct wl_display *display = wl_client_get_display(client->client);
	struct wl_event_loop *loop = wl_display_get_event_loop(display);
	client->ping_timer = wl_event_loop_add_timer(loop,
		xdg_client_ping_timeout, client);
	if (client->ping_timer == NULL) {
		wl_client_post_no_memory(client->client);
	}
}

static void handle_display_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xdg_shell *xdg_shell =
		wl_container_of(listener, xdg_shell, display_destroy);
	wl_signal_emit_mutable(&xdg_shell->events.destroy, xdg_shell);

	assert(wl_list_empty(&xdg_shell->events.new_surface.listener_list));
	assert(wl_list_empty(&xdg_shell->events.new_toplevel.listener_list));
	assert(wl_list_empty(&xdg_shell->events.new_popup.listener_list));
	assert(wl_list_empty(&xdg_shell->events.destroy.listener_list));

	wl_list_remove(&xdg_shell->display_destroy.link);
	wl_global_destroy(xdg_shell->global);
	free(xdg_shell);
}

struct wyo_xdg_shell *wyo_xdg_shell_create(struct wl_display *display,
		uint32_t version) {
	assert(version <= WM_BASE_VERSION);

	struct wyo_xdg_shell *xdg_shell = calloc(1, sizeof(*xdg_shell));
	if (!xdg_shell) {
		return NULL;
	}

	xdg_shell->version = version;
	xdg_shell->ping_timeout = 10000;

	wl_list_init(&xdg_shell->clients);
	wl_list_init(&xdg_shell->popup_grabs);

	struct wl_global *global = wl_global_create(display,
		&xdg_wm_base_interface, version, xdg_shell, xdg_shell_bind);
	if (!global) {
		free(xdg_shell);
		return NULL;
	}
	xdg_shell->global = global;

	wl_signal_init(&xdg_shell->events.new_surface);
	wl_signal_init(&xdg_shell->events.new_toplevel);
	wl_signal_init(&xdg_shell->events.new_popup);
	wl_signal_init(&xdg_shell->events.destroy);

	xdg_shell->display_destroy.notify = handle_display_destroy;
	wl_display_add_destroy_listener(display, &xdg_shell->display_destroy);

	return xdg_shell;
}

static void xdg_surface_configure_destroy(
		struct wyo_xdg_surface_configure *configure) {
	if (configure == NULL) {
		return;
	}
	wl_list_remove(&configure->link);
	free(configure->toplevel_configure);
	free(configure);
}

// An xdg_surface implementation is reset, when:
// 1) a surface is unmapped due to a commit with NULL buffer, or
// 2) the xdg_surface role object is destroyed, or
// 3) wyo_xdg_surface is destroyed
// An xdg_surface role object implementation is reset, when:
// 1) a surface is unmapped due to a commit with NULL buffer, or
// 2) the xdg_surface role object implementation is destroyed

static void reset_xdg_surface(struct wyo_xdg_surface *surface) {
	surface->configured = false;
	surface->initialized = false;

	struct wyo_xdg_popup *popup, *popup_tmp;
	wl_list_for_each_safe(popup, popup_tmp, &surface->popups, link) {
		wyo_xdg_popup_destroy(popup);
	}

	struct wyo_xdg_surface_configure *configure, *tmp;
	wl_list_for_each_safe(configure, tmp, &surface->configure_list, link) {
		xdg_surface_configure_destroy(configure);
	}

	if (surface->configure_idle) {
		wl_event_source_remove(surface->configure_idle);
		surface->configure_idle = NULL;
	}
}

static void reset_xdg_surface_role_object(struct wyo_xdg_surface *surface) {
	switch (surface->role) {
	case WYO_XDG_SURFACE_ROLE_TOPLEVEL:
	 	if (surface->toplevel != NULL) {
			reset_xdg_toplevel(surface->toplevel);
		}
		break;
	case WYO_XDG_SURFACE_ROLE_POPUP:
	 	if (surface->popup != NULL) {
			reset_xdg_popup(surface->popup);
		}
		break;
	case WYO_XDG_SURFACE_ROLE_NONE:
		break;
	}
}

static void xdg_surface_handle_ack_configure(struct wl_client *client,
		struct wl_resource *resource, uint32_t serial) {
	struct wyo_xdg_surface *surface = wyo_xdg_surface_from_resource(resource);
	if (surface == NULL) {
		return;
	}

	if (surface->role == WYO_XDG_SURFACE_ROLE_NONE) {
		wl_resource_post_error(surface->resource,
			XDG_SURFACE_ERROR_NOT_CONSTRUCTED,
			"xdg_surface must have a role");
		return;
	}

	// First find the ack'ed configure
	bool found = false;
	struct wyo_xdg_surface_configure *configure, *tmp;
	wl_list_for_each(configure, &surface->configure_list, link) {
		if (configure->serial == serial) {
			found = true;
			break;
		}
	}
	if (!found) {
		wl_resource_post_error(surface->client->resource,
			XDG_WM_BASE_ERROR_INVALID_SURFACE_STATE,
			"wrong configure serial: %u", serial);
		return;
	}
	// Then remove old configures from the list
	wl_list_for_each_safe(configure, tmp, &surface->configure_list, link) {
		if (configure->serial == serial) {
			break;
		}
		wl_signal_emit_mutable(&surface->events.ack_configure, configure);
		xdg_surface_configure_destroy(configure);
	}

	switch (surface->role) {
	case WYO_XDG_SURFACE_ROLE_NONE:
		assert(0 && "not reached");
		break;
	case WYO_XDG_SURFACE_ROLE_TOPLEVEL:
		if (surface->toplevel != NULL) {
			handle_xdg_toplevel_ack_configure(surface->toplevel,
				configure->toplevel_configure);
		}
		break;
	case WYO_XDG_SURFACE_ROLE_POPUP:
		if (surface->popup != NULL) {
			handle_xdg_popup_ack_configure(surface->popup,
				configure->popup_configure);
		}
		break;
	}

	surface->configured = true;
	surface->pending.configure_serial = serial;

	wl_signal_emit_mutable(&surface->events.ack_configure, configure);
	xdg_surface_configure_destroy(configure);
}

static void surface_send_configure(void *user_data) {
	struct wyo_xdg_surface *surface = user_data;

	surface->configure_idle = NULL;

	struct wyo_xdg_surface_configure *configure = calloc(1, sizeof(*configure));
	if (configure == NULL) {
		wl_client_post_no_memory(surface->client->client);
		return;
	}

	wl_list_insert(surface->configure_list.prev, &configure->link);
	configure->serial = surface->scheduled_serial;
	configure->surface = surface;

	switch (surface->role) {
	case WYO_XDG_SURFACE_ROLE_NONE:
		assert(0 && "not reached");
		break;
	case WYO_XDG_SURFACE_ROLE_TOPLEVEL:
	 	if (surface->toplevel != NULL) {
			configure->toplevel_configure =
				send_xdg_toplevel_configure(surface->toplevel);
		}
		break;
	case WYO_XDG_SURFACE_ROLE_POPUP:
		if (surface->popup != NULL) {
			configure->popup_configure =
				send_xdg_popup_configure(surface->popup);
		}
		break;
	}

	wl_signal_emit_mutable(&surface->events.configure, configure);

	xdg_surface_send_configure(surface->resource, configure->serial);
}

uint32_t wyo_xdg_surface_schedule_configure(struct wyo_xdg_surface *surface) {
	struct wl_display *display = wl_client_get_display(surface->client->client);
	struct wl_event_loop *loop = wl_display_get_event_loop(display);

	assert(surface->initialized);

	if (surface->configure_idle == NULL) {
		surface->scheduled_serial = wl_display_next_serial(display);
		surface->configure_idle = wl_event_loop_add_idle(loop,
			surface_send_configure, surface);
		if (surface->configure_idle == NULL) {
			wl_client_post_no_memory(surface->client->client);
		}
	}
	return surface->scheduled_serial;
}

static void xdg_surface_handle_get_popup(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *parent_resource,
		struct wl_resource *positioner_resource) {
	struct wyo_xdg_surface *xdg_surface =
		wyo_xdg_surface_from_resource(resource);
	assert(xdg_surface != NULL);
	struct wyo_xdg_surface *parent = NULL;
	if (parent_resource != NULL) {
		parent = wyo_xdg_surface_from_resource(parent_resource);
	}
	struct wyo_xdg_positioner *positioner =
		wyo_xdg_positioner_from_resource(positioner_resource);
	create_xdg_popup(xdg_surface, parent, positioner, id);
}

static void xdg_surface_handle_get_toplevel(struct wl_client *client,
		struct wl_resource *resource, uint32_t id) {
	struct wyo_xdg_surface *xdg_surface =
		wyo_xdg_surface_from_resource(resource);
	assert(xdg_surface != NULL);
	create_xdg_toplevel(xdg_surface, id);
}

static void xdg_surface_handle_set_window_geometry(struct wl_client *client,
		struct wl_resource *resource, int32_t x, int32_t y, int32_t width,
		int32_t height) {
	struct wyo_xdg_surface *surface = wyo_xdg_surface_from_resource(resource);
	assert(surface != NULL);

	if (surface->role == WYO_XDG_SURFACE_ROLE_NONE) {
		wl_resource_post_error(surface->resource,
			XDG_SURFACE_ERROR_NOT_CONSTRUCTED,
			"xdg_surface must have a role");
		return;
	}

	if (width <= 0 || height <= 0) {
		wl_resource_post_error(resource, XDG_SURFACE_ERROR_INVALID_SIZE,
			"Tried to set invalid xdg-surface geometry");
		return;
	}

	surface->pending.committed |= WYO_XDG_SURFACE_STATE_WINDOW_GEOMETRY;
	surface->pending.geometry.x = x;
	surface->pending.geometry.y = y;
	surface->pending.geometry.width = width;
	surface->pending.geometry.height = height;
}

static void xdg_surface_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	struct wyo_xdg_surface *surface = wyo_xdg_surface_from_resource(resource);
	if (surface == NULL) {
		return;
	}

	if (surface->role_resource != NULL) {
		wl_resource_post_error(resource,
			XDG_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT,
			"surface was destroyed before its role object");
		return;
	}

	wl_resource_destroy(resource);
}

static const struct xdg_surface_interface xdg_surface_implementation = {
	.destroy = xdg_surface_handle_destroy,
	.get_toplevel = xdg_surface_handle_get_toplevel,
	.get_popup = xdg_surface_handle_get_popup,
	.ack_configure = xdg_surface_handle_ack_configure,
	.set_window_geometry = xdg_surface_handle_set_window_geometry,
};

// The window geometry is updated on commit, unless the commit is going to map
// the surface, in which case it's updated on map, so that subsurfaces are
// mapped and surface extents are computed correctly.
static void update_geometry(struct wyo_xdg_surface *surface) {
	if (!wyo_box_empty(&surface->current.geometry)) {
		if ((surface->current.committed & WYO_XDG_SURFACE_STATE_WINDOW_GEOMETRY) != 0) {
			struct wlr_box *geom = &surface->geometry;
			wyo_surface_get_extents(surface->surface, geom);

			wyo_box_intersection(geom, geom, &surface->current.geometry);
			if (wyo_box_empty(geom)) {
				fprintf(stderr,
					"A client has committed an invalid effective window geometry (%d,%d %dx%d); "
					"this will result in client disconnection in the future",
					geom->x, geom->y, geom->width, geom->height);

				// Fall back to the explicitly set window geometry as extents could be empty which
				// would result in strange state when the client commits a buffer later
				*geom = surface->current.geometry;
			}
		}
	} else {
		wyo_surface_get_extents(surface->surface, &surface->geometry);
	}
}

static void xdg_surface_role_client_commit(struct wyo_surface *wyo_surface) {
	struct wyo_xdg_surface *surface = wyo_xdg_surface_try_from_wlr_surface(wyo_surface);
	assert(surface != NULL);

	if (wyo_surface_state_has_buffer(&wyo_surface->pending) && !surface->configured) {
		wyo_surface_reject_pending(wyo_surface, surface->resource,
			XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER, "xdg_surface has never been configured");
		return;
	}

	if (surface->role_resource == NULL) {
		wyo_surface_reject_pending(wyo_surface, surface->resource,
			XDG_SURFACE_ERROR_NOT_CONSTRUCTED, "xdg_surface must have a role object");
		return;
	}

	switch (surface->role) {
	case WYO_XDG_SURFACE_ROLE_NONE:
		assert(0 && "not reached");
		return;
	case WYO_XDG_SURFACE_ROLE_TOPLEVEL:
		if (surface->toplevel != NULL) {
			handle_xdg_toplevel_client_commit(surface->toplevel);
		}
		break;
	case WYO_XDG_SURFACE_ROLE_POPUP:
		if (surface->popup != NULL) {
			handle_xdg_popup_client_commit(surface->popup);
		}
		break;
	}
}

static void xdg_surface_role_commit(struct wyo_surface *wyo_surface) {
	struct wyo_xdg_surface *surface = wyo_xdg_surface_try_from_wlr_surface(wyo_surface);
	assert(surface != NULL);

	/*
	 * wyo_surface's unmap_commit is private in wlroots 0.20. A surface
	 * that is initialized, was mapped, and is no longer mapped has just
	 * been unmapped - the initial_commit guard keeps the first
	 * configure cycle intact for never-mapped surfaces.
	 */
	if (!surface->surface->mapped && surface->initialized && !surface->initial_commit) {
		reset_xdg_surface_role_object(surface);
		reset_xdg_surface(surface);
		surface->initial_commit = false;
	} else {
		surface->initial_commit = !surface->initialized;
		surface->initialized = true;
	}

	switch (surface->role) {
	case WYO_XDG_SURFACE_ROLE_NONE:
		assert(0 && "not reached");
		return;
	case WYO_XDG_SURFACE_ROLE_TOPLEVEL:
		if (surface->toplevel == NULL) {
			return;
		}
		break;
	case WYO_XDG_SURFACE_ROLE_POPUP:
		if (surface->popup == NULL) {
			return;
		}
		break;
	}

	if (!wyo_surface->mapped && wyo_surface_has_buffer(wyo_surface)) {
		wyo_surface_map(wyo_surface);
	} else {
		update_geometry(surface);
	}
}

static void xdg_surface_role_map(struct wyo_surface *wyo_surface) {
	struct wyo_xdg_surface *surface = wyo_xdg_surface_try_from_wlr_surface(wyo_surface);
	assert(surface != NULL);

	update_geometry(surface);
}

static void xdg_surface_role_destroy(struct wyo_surface *wyo_surface) {
	struct wyo_xdg_surface *surface = wyo_xdg_surface_try_from_wlr_surface(wyo_surface);
	if (surface == NULL) {
		// This is the only time xdg_surface can be inert
		return;
	}

	destroy_xdg_surface(surface);
}

static const struct wyo_surface_role xdg_surface_role = {
	.name = "xdg_surface",
	.client_commit = xdg_surface_role_client_commit,
	.commit = xdg_surface_role_commit,
	.map = xdg_surface_role_map,
	.destroy = xdg_surface_role_destroy,
};

static void xdg_surface_synced_move_state(void *_dst, void *_src) {
	struct wyo_xdg_surface_state *dst = _dst, *src = _src;
	*dst = *src;
	src->committed = 0;
}

static const struct wyo_surface_synced_impl xdg_surface_synced_impl = {
	.state_size = sizeof(struct wyo_xdg_surface_state),
	.move_state = xdg_surface_synced_move_state,
};

struct wyo_xdg_surface *wyo_xdg_surface_try_from_wlr_surface(
		struct wyo_surface *surface) {
	if (surface->role != &xdg_surface_role || surface->role_resource == NULL) {
		return NULL;
	}
	return wyo_xdg_surface_from_resource(surface->role_resource);
}

void create_xdg_surface(struct wyo_xdg_client *client, struct wyo_surface *wyo_surface,
		uint32_t id) {
	if (!wyo_surface_set_role(wyo_surface, &xdg_surface_role, client->resource,
			XDG_WM_BASE_ERROR_ROLE)) {
		return;
	}

	if (wyo_surface_has_buffer(wyo_surface)) {
		wl_resource_post_error(client->resource,
			XDG_SURFACE_ERROR_UNCONFIGURED_BUFFER,
			"xdg_surface must not have a buffer at creation");
		return;
	}

	struct wyo_xdg_surface *surface = calloc(1, sizeof(*surface));
	if (surface == NULL) {
		wl_client_post_no_memory(client->client);
		return;
	}

	if (!wyo_surface_synced_init(&surface->synced, wyo_surface,
			&xdg_surface_synced_impl, &surface->pending, &surface->current)) {
		goto error_surface;
	}

	surface->client = client;
	surface->role = WYO_XDG_SURFACE_ROLE_NONE;
	surface->surface = wyo_surface;
	surface->resource = wl_resource_create(client->client,
		&xdg_surface_interface, wl_resource_get_version(client->resource),
		id);
	if (surface->resource == NULL) {
		goto error_synced;
	}

	wl_list_init(&surface->configure_list);
	wl_list_init(&surface->popups);

	wl_signal_init(&surface->events.destroy);
	wl_signal_init(&surface->events.ping_timeout);
	wl_signal_init(&surface->events.new_popup);
	wl_signal_init(&surface->events.configure);
	wl_signal_init(&surface->events.ack_configure);

	fprintf(stderr, "new xdg_surface %p (res %p)", surface,
		surface->resource);
	wl_resource_set_implementation(surface->resource,
		&xdg_surface_implementation, surface, NULL);
	wl_list_insert(&client->surfaces, &surface->link);

	wyo_surface_set_role_object(wyo_surface, surface->resource);

	wl_signal_emit_mutable(&surface->client->shell->events.new_surface, surface);

	return;

error_synced:
	wyo_surface_synced_finish(&surface->synced);
error_surface:
	free(surface);
	wl_client_post_no_memory(client->client);
}

bool set_xdg_surface_role(struct wyo_xdg_surface *surface, enum wyo_xdg_surface_role role) {
	assert(role != WYO_XDG_SURFACE_ROLE_NONE);

	static const char *role_names[] = {
		[WYO_XDG_SURFACE_ROLE_TOPLEVEL] = "xdg_toplevel",
		[WYO_XDG_SURFACE_ROLE_POPUP] = "xdg_popup",
	};

	if (surface->role != WYO_XDG_SURFACE_ROLE_NONE && surface->role != role) {
		wl_resource_post_error(surface->client->resource, XDG_WM_BASE_ERROR_ROLE,
			"Cannot assign role %s to xdg_surface@%" PRIu32 ", already has role %s",
			role_names[role], wl_resource_get_id(surface->resource),
			role_names[surface->role]);
		return false;
	}
	if (surface->role_resource != NULL) {
		wl_resource_post_error(surface->client->resource, XDG_WM_BASE_ERROR_ROLE,
			"Cannot reassign role %s to xdg_surface@%" PRIu32 ", role object still exists",
			role_names[role], wl_resource_get_id(surface->resource));
		return false;
	}

	surface->role = role;
	return true;
}

static void destroy_xdg_surface_role_object(struct wyo_xdg_surface *surface) {
	if (surface->role_resource == NULL) {
		return;
	}

	switch (surface->role) {
	case WYO_XDG_SURFACE_ROLE_NONE:
		assert(0 && "not reached");
		break;
	case WYO_XDG_SURFACE_ROLE_TOPLEVEL:
		if (surface->toplevel != NULL) {
			destroy_xdg_toplevel(surface->toplevel);
		}
		break;
	case WYO_XDG_SURFACE_ROLE_POPUP:
		if (surface->popup != NULL) {
			destroy_xdg_popup(surface->popup);
		}
		break;
	}

	surface->role_resource = NULL;
	wl_list_remove(&surface->role_resource_destroy.link);
	wl_list_init(&surface->role_resource_destroy.link);
}

static void xdg_surface_handle_role_resource_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xdg_surface *surface = wl_container_of(listener, surface, role_resource_destroy);
	destroy_xdg_surface_role_object(surface);
	reset_xdg_surface(surface);
}

void set_xdg_surface_role_object(struct wyo_xdg_surface *surface,
		struct wl_resource *role_resource) {
	assert(surface->role != WYO_XDG_SURFACE_ROLE_NONE);
	assert(surface->role_resource == NULL);
	assert(role_resource != NULL);
	surface->role_resource = role_resource;
	surface->role_resource_destroy.notify = xdg_surface_handle_role_resource_destroy;
	wl_resource_add_destroy_listener(role_resource, &surface->role_resource_destroy);
}

void destroy_xdg_surface(struct wyo_xdg_surface *surface) {
	destroy_xdg_surface_role_object(surface);
	reset_xdg_surface(surface);

	wl_signal_emit_mutable(&surface->events.destroy, NULL);

	assert(wl_list_empty(&surface->events.destroy.listener_list));
	assert(wl_list_empty(&surface->events.ping_timeout.listener_list));
	assert(wl_list_empty(&surface->events.new_popup.listener_list));
	assert(wl_list_empty(&surface->events.configure.listener_list));
	assert(wl_list_empty(&surface->events.ack_configure.listener_list));

	wl_list_remove(&surface->link);
	wyo_surface_synced_finish(&surface->synced);
	wl_resource_set_user_data(surface->resource, NULL);
	free(surface);
}

struct wyo_xdg_surface *wyo_xdg_surface_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &xdg_surface_interface,
		&xdg_surface_implementation));
	return wl_resource_get_user_data(resource);
}

void wyo_xdg_surface_ping(struct wyo_xdg_surface *surface) {
	if (surface->client->ping_serial != 0) {
		// already pinged
		return;
	}

	surface->client->ping_serial =
		wl_display_next_serial(wl_client_get_display(surface->client->client));
	wl_event_source_timer_update(surface->client->ping_timer,
		surface->client->shell->ping_timeout);
	xdg_wm_base_send_ping(surface->client->resource,
		surface->client->ping_serial);
}

void wyo_xdg_popup_get_position(struct wyo_xdg_popup *popup,
		double *popup_sx, double *popup_sy) {
	struct wyo_xdg_surface *parent = wyo_xdg_surface_try_from_wlr_surface(popup->parent);
	assert(parent != NULL);
	*popup_sx = parent->geometry.x + popup->current.geometry.x - popup->base->geometry.x;
	*popup_sy = parent->geometry.y + popup->current.geometry.y - popup->base->geometry.y;
}

struct wyo_surface *wyo_xdg_surface_surface_at(
		struct wyo_xdg_surface *surface, double sx, double sy,
		double *sub_x, double *sub_y) {
	struct wyo_surface *sub = wyo_xdg_surface_popup_surface_at(surface, sx, sy,
			sub_x, sub_y);
	if (sub != NULL) {
		return sub;
	}
	return wyo_surface_surface_at(surface->surface, sx, sy, sub_x, sub_y);
}

struct wyo_surface *wyo_xdg_surface_popup_surface_at(
		struct wyo_xdg_surface *surface, double sx, double sy,
		double *sub_x, double *sub_y) {
	struct wyo_xdg_popup *popup;
	wl_list_for_each(popup, &surface->popups, link) {
		if (!popup->base->surface->mapped) {
			continue;
		}

		double popup_sx, popup_sy;
		wyo_xdg_popup_get_position(popup, &popup_sx, &popup_sy);

		struct wyo_surface *sub = wyo_xdg_surface_surface_at(
			popup->base, sx - popup_sx, sy - popup_sy,
			sub_x, sub_y);
		if (sub != NULL) {
			return sub;
		}
	}

	return NULL;
}

struct xdg_surface_iterator_data {
	wyo_surface_iterator_func_t user_iterator;
	void *user_data;
	int x, y;
};

static void xdg_surface_iterator(struct wyo_surface *surface,
		int sx, int sy, void *data) {
	struct xdg_surface_iterator_data *iter_data = data;
	iter_data->user_iterator(surface, iter_data->x + sx, iter_data->y + sy,
		iter_data->user_data);
}

static void xdg_surface_for_each_popup_surface(struct wyo_xdg_surface *surface,
		int x, int y, wyo_surface_iterator_func_t iterator, void *user_data) {
	struct wyo_xdg_popup *popup;
	wl_list_for_each(popup, &surface->popups, link) {
		if (!popup->base->surface->mapped) {
			continue;
		}

		double popup_sx, popup_sy;
		wyo_xdg_popup_get_position(popup, &popup_sx, &popup_sy);

		struct xdg_surface_iterator_data data = {
			.user_iterator = iterator,
			.user_data = user_data,
			.x = x + popup_sx, .y = y + popup_sy,
		};
		wyo_surface_for_each_surface(popup->base->surface,
			xdg_surface_iterator, &data);

		xdg_surface_for_each_popup_surface(popup->base,
			x + popup_sx, y + popup_sy, iterator, user_data);
	}
}

void wyo_xdg_surface_for_each_surface(struct wyo_xdg_surface *surface,
		wyo_surface_iterator_func_t iterator, void *user_data) {
	wyo_surface_for_each_surface(surface->surface, iterator, user_data);
	xdg_surface_for_each_popup_surface(surface, 0, 0, iterator, user_data);
}

void wyo_xdg_surface_for_each_popup_surface(struct wyo_xdg_surface *surface,
		wyo_surface_iterator_func_t iterator, void *user_data) {
	xdg_surface_for_each_popup_surface(surface, 0, 0, iterator, user_data);
}

void handle_xdg_toplevel_ack_configure(
		struct wyo_xdg_toplevel *toplevel,
		struct wyo_xdg_toplevel_configure *configure) {
	toplevel->pending.maximized = configure->maximized;
	toplevel->pending.fullscreen = configure->fullscreen;
	toplevel->pending.resizing = configure->resizing;
	toplevel->pending.activated = configure->activated;
	toplevel->pending.tiled = configure->tiled;
	toplevel->pending.constrained = configure->constrained;
	toplevel->pending.suspended = configure->suspended;

	toplevel->pending.width = configure->width;
	toplevel->pending.height = configure->height;
}

struct wyo_xdg_toplevel_configure *send_xdg_toplevel_configure(
		struct wyo_xdg_toplevel *toplevel) {
	struct wyo_xdg_toplevel_configure *configure =
		calloc(1, sizeof(*configure));
	if (configure == NULL) {
		fprintf(stderr, "Allocation failed");
		wl_resource_post_no_memory(toplevel->resource);
		return NULL;
	}
	*configure = toplevel->scheduled;

	uint32_t version = wl_resource_get_version(toplevel->resource);

	if ((configure->fields & WYO_XDG_TOPLEVEL_CONFIGURE_BOUNDS) &&
			version >= XDG_TOPLEVEL_CONFIGURE_BOUNDS_SINCE_VERSION) {
		xdg_toplevel_send_configure_bounds(toplevel->resource,
			configure->bounds.width, configure->bounds.height);
	}

	if ((configure->fields & WYO_XDG_TOPLEVEL_CONFIGURE_WM_CAPABILITIES) &&
			version >= XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION) {
		size_t caps_len = 0;
		uint32_t caps[32];
		if (configure->wm_capabilities & WYO_XDG_TOPLEVEL_WM_CAPABILITIES_WINDOW_MENU) {
			caps[caps_len++] = XDG_TOPLEVEL_WM_CAPABILITIES_WINDOW_MENU;
		}
		if (configure->wm_capabilities & WYO_XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE) {
			caps[caps_len++] = XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE;
		}
		if (configure->wm_capabilities & WYO_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN) {
			caps[caps_len++] = XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN;
		}
		if (configure->wm_capabilities & WYO_XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE) {
			caps[caps_len++] = XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE;
		}
		assert(caps_len <= sizeof(caps) / sizeof(caps[0]));

		struct wl_array caps_array = {
			.size = caps_len * sizeof(caps[0]),
			.data = caps,
		};
		xdg_toplevel_send_wm_capabilities(toplevel->resource, &caps_array);
	}

	size_t nstates = 0;
	uint32_t states[32];
	if (configure->maximized) {
		states[nstates++] = XDG_TOPLEVEL_STATE_MAXIMIZED;
	}
	if (configure->fullscreen) {
		states[nstates++] = XDG_TOPLEVEL_STATE_FULLSCREEN;
	}
	if (configure->resizing) {
		states[nstates++] = XDG_TOPLEVEL_STATE_RESIZING;
	}
	if (configure->activated) {
		states[nstates++] = XDG_TOPLEVEL_STATE_ACTIVATED;
	}
	if (configure->tiled && version >= XDG_TOPLEVEL_STATE_TILED_LEFT_SINCE_VERSION) {
		static const struct {
			enum wlr_edges edge;
			enum xdg_toplevel_state state;
		} tiled[] = {
			{ WLR_EDGE_LEFT, XDG_TOPLEVEL_STATE_TILED_LEFT },
			{ WLR_EDGE_RIGHT, XDG_TOPLEVEL_STATE_TILED_RIGHT },
			{ WLR_EDGE_TOP, XDG_TOPLEVEL_STATE_TILED_TOP },
			{ WLR_EDGE_BOTTOM, XDG_TOPLEVEL_STATE_TILED_BOTTOM },
		};

		for (size_t i = 0; i < sizeof(tiled) / sizeof(tiled[0]); ++i) {
			if ((configure->tiled & tiled[i].edge) == 0) {
				continue;
			}
			states[nstates++] = tiled[i].state;
		}
	}
	if (configure->suspended && version >= XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION) {
		states[nstates++] = XDG_TOPLEVEL_STATE_SUSPENDED;
	}
	if (configure->constrained && version >= XDG_TOPLEVEL_STATE_CONSTRAINED_LEFT_SINCE_VERSION) {
		static const struct {
			enum wlr_edges edge;
			enum xdg_toplevel_state state;
		} constrained[] = {
			{ WLR_EDGE_LEFT, XDG_TOPLEVEL_STATE_CONSTRAINED_LEFT },
			{ WLR_EDGE_RIGHT, XDG_TOPLEVEL_STATE_CONSTRAINED_RIGHT },
			{ WLR_EDGE_TOP, XDG_TOPLEVEL_STATE_CONSTRAINED_TOP },
			{ WLR_EDGE_BOTTOM, XDG_TOPLEVEL_STATE_CONSTRAINED_BOTTOM },
		};

		for (size_t i = 0; i < sizeof(constrained) / sizeof(constrained[0]); ++i) {
			if ((configure->constrained & constrained[i].edge) == 0) {
				continue;
			}
			states[nstates++] = constrained[i].state;
		}
	}
	assert(nstates <= sizeof(states) / sizeof(states[0]));

	int32_t width = configure->width;
	int32_t height = configure->height;
	struct wl_array wl_states = {
		.size = nstates * sizeof(states[0]),
		.data = states,
	};
	xdg_toplevel_send_configure(toplevel->resource,
		width, height, &wl_states);

	toplevel->scheduled.fields = 0;

	return configure;
}

void handle_xdg_toplevel_client_commit(struct wyo_xdg_toplevel *toplevel) {
	struct wyo_xdg_toplevel_state *pending = &toplevel->pending;

	// 1) Negative values are prohibited
	// 2) If both min and max are set (aren't 0), min ≤ max
	if (pending->min_width < 0 || pending->min_height < 0 ||
			pending->max_width < 0 || pending->max_height < 0 ||
			(pending->max_width != 0 && pending->max_width < pending->min_width) ||
			(pending->max_height != 0 && pending->max_height < pending->min_height)) {
		wyo_surface_reject_pending(toplevel->base->surface, toplevel->resource,
			XDG_TOPLEVEL_ERROR_INVALID_SIZE, "client provided an invalid min or max size");
		return;
	}
}

static const struct xdg_toplevel_interface xdg_toplevel_implementation;

struct wyo_xdg_toplevel *wyo_xdg_toplevel_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &xdg_toplevel_interface,
		&xdg_toplevel_implementation));
	return wl_resource_get_user_data(resource);
}

struct wyo_xdg_toplevel *wyo_xdg_toplevel_try_from_wlr_surface(struct wyo_surface *surface) {
	struct wyo_xdg_surface *xdg_surface = wyo_xdg_surface_try_from_wlr_surface(surface);
	if (xdg_surface == NULL || xdg_surface->role != WYO_XDG_SURFACE_ROLE_TOPLEVEL) {
		return NULL;
	}
	return xdg_surface->toplevel;
}

static void handle_parent_unmap(struct wl_listener *listener, void *data) {
	struct wyo_xdg_toplevel *toplevel =
		wl_container_of(listener, toplevel, parent_unmap);
	if (!wyo_xdg_toplevel_set_parent(toplevel, toplevel->parent->parent)) {
		assert(0 && "Unreachable");
	}
}

bool wyo_xdg_toplevel_set_parent(struct wyo_xdg_toplevel *toplevel,
		struct wyo_xdg_toplevel *parent) {
	// Check for a loop
	struct wyo_xdg_toplevel *iter = parent;
	while (iter != NULL) {
		if (iter == toplevel) {
			return false;
		}
		iter = iter->parent;
	}

	if (toplevel->parent != NULL) {
		wl_list_remove(&toplevel->parent_unmap.link);
	}

	if (parent != NULL && parent->base->surface->mapped) {
		toplevel->parent = parent;
		toplevel->parent_unmap.notify = handle_parent_unmap;
		wl_signal_add(&toplevel->parent->base->surface->events.unmap,
			&toplevel->parent_unmap);
	} else {
		toplevel->parent = NULL;
	}

	wl_signal_emit_mutable(&toplevel->events.set_parent, NULL);
	return true;
}

static void xdg_toplevel_handle_set_parent(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *parent_resource) {
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(resource);
	struct wyo_xdg_toplevel *parent = NULL;

	if (parent_resource != NULL) {
		parent = wyo_xdg_toplevel_from_resource(parent_resource);
	}

	if (!wyo_xdg_toplevel_set_parent(toplevel, parent)) {
		wl_resource_post_error(resource, XDG_TOPLEVEL_ERROR_INVALID_PARENT,
			"a toplevel cannot be a parent of itself or its ancestor");
	}
}

static void xdg_toplevel_handle_set_title(struct wl_client *client,
		struct wl_resource *resource, const char *title) {
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(resource);
	char *tmp;

	if (!is_utf8(title)) {
		// TODO: update when xdg_toplevel has a dedicated error code for this
		wl_resource_post_error(resource, (uint32_t)-1, "xdg_toplevel title is not valid UTF-8");
		return;
	}

	tmp = strdup(title);
	if (tmp == NULL) {
		wl_resource_post_no_memory(resource);
		return;
	}

	free(toplevel->title);
	toplevel->title = tmp;
	wl_signal_emit_mutable(&toplevel->events.set_title, NULL);
}

static void xdg_toplevel_handle_set_app_id(struct wl_client *client,
		struct wl_resource *resource, const char *app_id) {
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(resource);
	char *tmp;

	tmp = strdup(app_id);
	if (tmp == NULL) {
		wl_resource_post_no_memory(resource);
		return;
	}

	free(toplevel->app_id);
	toplevel->app_id = tmp;
	wl_signal_emit_mutable(&toplevel->events.set_app_id, NULL);
}

static void xdg_toplevel_handle_show_window_menu(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *seat_resource,
		uint32_t serial, int32_t x, int32_t y) {
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(resource);
	struct wyo_seat_client *seat =
		wyo_seat_client_from_resource(seat_resource);

	if (!toplevel->base->configured) {
		wl_resource_post_error(toplevel->base->resource,
			XDG_SURFACE_ERROR_NOT_CONSTRUCTED,
			"surface has not been configured yet");
		return;
	}

	struct wyo_xdg_toplevel_show_window_menu_event event = {
		.toplevel = toplevel,
		.seat = seat,
		.serial = serial,
		.x = x,
		.y = y,
	};

	wl_signal_emit_mutable(&toplevel->events.request_show_window_menu, &event);
}

static void xdg_toplevel_handle_move(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *seat_resource,
		uint32_t serial) {
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(resource);
	struct wyo_seat_client *seat =
		wyo_seat_client_from_resource(seat_resource);

	if (!toplevel->base->configured) {
		wl_resource_post_error(toplevel->base->resource,
			XDG_SURFACE_ERROR_NOT_CONSTRUCTED,
			"surface has not been configured yet");
		return;
	}

	struct wyo_xdg_toplevel_move_event event = {
		.toplevel = toplevel,
		.seat = seat,
		.serial = serial,
	};

	wl_signal_emit_mutable(&toplevel->events.request_move, &event);
}

static void xdg_toplevel_handle_resize(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *seat_resource,
		uint32_t serial, uint32_t edges) {
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(resource);
	struct wyo_seat_client *seat =
		wyo_seat_client_from_resource(seat_resource);

	uint32_t version = wl_resource_get_version(toplevel->base->resource);
	if (!xdg_toplevel_resize_edge_is_valid(edges, version)) {
		wl_resource_post_error(toplevel->base->resource,
			XDG_TOPLEVEL_ERROR_INVALID_RESIZE_EDGE,
			"provided value is not a valid variant of the resize_edge enum");
		return;
	}

	if (!toplevel->base->configured) {
		wl_resource_post_error(toplevel->base->resource,
			XDG_SURFACE_ERROR_NOT_CONSTRUCTED,
			"surface has not been configured yet");
		return;
	}

	struct wyo_xdg_toplevel_resize_event event = {
		.toplevel = toplevel,
		.seat = seat,
		.serial = serial,
		.edges = edges,
	};

	wl_signal_emit_mutable(&toplevel->events.request_resize, &event);
}

static void xdg_toplevel_handle_set_max_size(struct wl_client *client,
		struct wl_resource *resource, int32_t width, int32_t height) {
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(resource);
	toplevel->pending.max_width = width;
	toplevel->pending.max_height = height;
}

static void xdg_toplevel_handle_set_min_size(struct wl_client *client,
		struct wl_resource *resource, int32_t width, int32_t height) {
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(resource);
	toplevel->pending.min_width = width;
	toplevel->pending.min_height = height;
}

static void xdg_toplevel_handle_set_maximized(struct wl_client *client,
		struct wl_resource *resource) {
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(resource);
	toplevel->requested.maximized = true;
	wl_signal_emit_mutable(&toplevel->events.request_maximize, NULL);
}

static void xdg_toplevel_handle_unset_maximized(struct wl_client *client,
		struct wl_resource *resource) {
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(resource);
	toplevel->requested.maximized = false;
	wl_signal_emit_mutable(&toplevel->events.request_maximize, NULL);
}

static void handle_fullscreen_output_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_xdg_toplevel_requested *req =
		wl_container_of(listener, req, fullscreen_output_destroy);
	req->fullscreen_output = NULL;
	wl_list_remove(&req->fullscreen_output_destroy.link);
}

static void store_fullscreen_requested(struct wyo_xdg_toplevel *toplevel,
		bool fullscreen, struct wyo_output *output) {
	struct wyo_xdg_toplevel_requested *req = &toplevel->requested;
	req->fullscreen = fullscreen;
	if (req->fullscreen_output) {
		wl_list_remove(&req->fullscreen_output_destroy.link);
	}
	req->fullscreen_output = output;
	if (req->fullscreen_output) {
		req->fullscreen_output_destroy.notify =
			handle_fullscreen_output_destroy;
		wl_signal_add(&req->fullscreen_output->events.destroy,
				&req->fullscreen_output_destroy);
	}
}

static void xdg_toplevel_handle_set_fullscreen(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *output_resource) {
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(resource);

	struct wyo_output *output = NULL;
	if (output_resource != NULL) {
		output = wyo_output_from_resource(output_resource);
	}

	store_fullscreen_requested(toplevel, true, output);

	wl_signal_emit_mutable(&toplevel->events.request_fullscreen, NULL);
}

static void xdg_toplevel_handle_unset_fullscreen(struct wl_client *client,
		struct wl_resource *resource) {
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(resource);

	store_fullscreen_requested(toplevel, false, NULL);

	wl_signal_emit_mutable(&toplevel->events.request_fullscreen, NULL);
}

static void xdg_toplevel_handle_set_minimized(struct wl_client *client,
		struct wl_resource *resource) {
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(resource);
	toplevel->requested.minimized = true;
	wl_signal_emit_mutable(&toplevel->events.request_minimize, NULL);
}

static void xdg_toplevel_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct xdg_toplevel_interface xdg_toplevel_implementation = {
	.destroy = xdg_toplevel_handle_destroy,
	.set_parent = xdg_toplevel_handle_set_parent,
	.set_title = xdg_toplevel_handle_set_title,
	.set_app_id = xdg_toplevel_handle_set_app_id,
	.show_window_menu = xdg_toplevel_handle_show_window_menu,
	.move = xdg_toplevel_handle_move,
	.resize = xdg_toplevel_handle_resize,
	.set_max_size = xdg_toplevel_handle_set_max_size,
	.set_min_size = xdg_toplevel_handle_set_min_size,
	.set_maximized = xdg_toplevel_handle_set_maximized,
	.unset_maximized = xdg_toplevel_handle_unset_maximized,
	.set_fullscreen = xdg_toplevel_handle_set_fullscreen,
	.unset_fullscreen = xdg_toplevel_handle_unset_fullscreen,
	.set_minimized = xdg_toplevel_handle_set_minimized,
};

static const struct wyo_surface_synced_impl xdg_toplevel_synced_impl = {
	.state_size = sizeof(struct wyo_xdg_toplevel_state),
};

void create_xdg_toplevel(struct wyo_xdg_surface *surface,
		uint32_t id) {
	if (!set_xdg_surface_role(surface, WYO_XDG_SURFACE_ROLE_TOPLEVEL)) {
		return;
	}

	assert(surface->toplevel == NULL);
	surface->toplevel = calloc(1, sizeof(*surface->toplevel));
	if (surface->toplevel == NULL) {
		wl_resource_post_no_memory(surface->resource);
		return;
	}
	surface->toplevel->base = surface;

	wl_signal_init(&surface->toplevel->events.destroy);
	wl_signal_init(&surface->toplevel->events.request_maximize);
	wl_signal_init(&surface->toplevel->events.request_fullscreen);
	wl_signal_init(&surface->toplevel->events.request_minimize);
	wl_signal_init(&surface->toplevel->events.request_move);
	wl_signal_init(&surface->toplevel->events.request_resize);
	wl_signal_init(&surface->toplevel->events.request_show_window_menu);
	wl_signal_init(&surface->toplevel->events.set_parent);
	wl_signal_init(&surface->toplevel->events.set_title);
	wl_signal_init(&surface->toplevel->events.set_app_id);
	wl_signal_init(&surface->toplevel->events.set_tag);
	wl_signal_init(&surface->toplevel->events.set_description);

	if (!wyo_surface_synced_init(&surface->toplevel->synced, surface->surface,
			&xdg_toplevel_synced_impl, &surface->toplevel->pending, &surface->toplevel->current)) {
		goto error_toplevel;
	}

	surface->toplevel->resource = wl_resource_create(
		surface->client->client, &xdg_toplevel_interface,
		wl_resource_get_version(surface->resource), id);
	if (surface->toplevel->resource == NULL) {
		goto error_synced;
	}
	wl_resource_set_implementation(surface->toplevel->resource,
		&xdg_toplevel_implementation, surface->toplevel, NULL);

	set_xdg_surface_role_object(surface, surface->toplevel->resource);

	if (surface->client->shell->version >= XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION) {
		// The first configure event must carry WM capabilities
		surface->toplevel->scheduled.wm_capabilities =
			WYO_XDG_TOPLEVEL_WM_CAPABILITIES_WINDOW_MENU |
			WYO_XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE |
			WYO_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN |
			WYO_XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE;
		surface->toplevel->scheduled.fields |= WYO_XDG_TOPLEVEL_CONFIGURE_WM_CAPABILITIES;
	}

	wl_signal_emit_mutable(&surface->client->shell->events.new_toplevel, surface->toplevel);

	return;

error_synced:
	wyo_surface_synced_finish(&surface->toplevel->synced);
error_toplevel:
	free(surface->toplevel);
	surface->toplevel = NULL;
	wl_resource_post_no_memory(surface->resource);
}

void reset_xdg_toplevel(struct wyo_xdg_toplevel *toplevel) {
	if (toplevel->parent) {
		wl_list_remove(&toplevel->parent_unmap.link);
		toplevel->parent = NULL;
	}
	free(toplevel->title);
	toplevel->title = NULL;
	free(toplevel->app_id);
	toplevel->app_id = NULL;
	free(toplevel->tag);
	toplevel->tag = NULL;
	free(toplevel->description);
	toplevel->description = NULL;

	if (toplevel->requested.fullscreen_output) {
		wl_list_remove(&toplevel->requested.fullscreen_output_destroy.link);
		toplevel->requested.fullscreen_output = NULL;
	}
	toplevel->requested.fullscreen = false;
	toplevel->requested.maximized = false;
	toplevel->requested.minimized = false;
}

void destroy_xdg_toplevel(struct wyo_xdg_toplevel *toplevel) {
	wyo_surface_unmap(toplevel->base->surface);
	reset_xdg_toplevel(toplevel);

	wl_signal_emit_mutable(&toplevel->events.destroy, NULL);

	assert(wl_list_empty(&toplevel->events.destroy.listener_list));
	assert(wl_list_empty(&toplevel->events.request_maximize.listener_list));
	assert(wl_list_empty(&toplevel->events.request_fullscreen.listener_list));
	assert(wl_list_empty(&toplevel->events.request_minimize.listener_list));
	assert(wl_list_empty(&toplevel->events.request_move.listener_list));
	assert(wl_list_empty(&toplevel->events.request_resize.listener_list));
	assert(wl_list_empty(&toplevel->events.request_show_window_menu.listener_list));
	assert(wl_list_empty(&toplevel->events.set_parent.listener_list));
	assert(wl_list_empty(&toplevel->events.set_title.listener_list));
	assert(wl_list_empty(&toplevel->events.set_app_id.listener_list));

	wyo_surface_synced_finish(&toplevel->synced);
	toplevel->base->toplevel = NULL;
	wl_resource_set_user_data(toplevel->resource, NULL);
	free(toplevel);
}

void wyo_xdg_toplevel_send_close(struct wyo_xdg_toplevel *toplevel) {
	xdg_toplevel_send_close(toplevel->resource);
}

uint32_t wyo_xdg_toplevel_configure(struct wyo_xdg_toplevel *toplevel,
		const struct wyo_xdg_toplevel_configure *configure) {
	toplevel->scheduled.width = configure->width;
	toplevel->scheduled.height = configure->height;
	toplevel->scheduled.maximized = configure->maximized;
	toplevel->scheduled.fullscreen = configure->fullscreen;
	toplevel->scheduled.resizing = configure->resizing;
	toplevel->scheduled.activated = configure->activated;
	toplevel->scheduled.suspended = configure->suspended;
	toplevel->scheduled.tiled = configure->tiled;

	if (configure->fields & WYO_XDG_TOPLEVEL_CONFIGURE_BOUNDS) {
		toplevel->scheduled.fields |= WYO_XDG_TOPLEVEL_CONFIGURE_BOUNDS;
		toplevel->scheduled.bounds = configure->bounds;
	}

	if (configure->fields & WYO_XDG_TOPLEVEL_CONFIGURE_WM_CAPABILITIES) {
		toplevel->scheduled.fields |= WYO_XDG_TOPLEVEL_CONFIGURE_WM_CAPABILITIES;
		toplevel->scheduled.wm_capabilities = configure->wm_capabilities;
	}

	return wyo_xdg_surface_schedule_configure(toplevel->base);
}

uint32_t wyo_xdg_toplevel_set_size(struct wyo_xdg_toplevel *toplevel,
		int32_t width, int32_t height) {
	assert(width >= 0 && height >= 0);
	toplevel->scheduled.width = width;
	toplevel->scheduled.height = height;
	return wyo_xdg_surface_schedule_configure(toplevel->base);
}

uint32_t wyo_xdg_toplevel_set_activated(struct wyo_xdg_toplevel *toplevel,
		bool activated) {
	toplevel->scheduled.activated = activated;
	return wyo_xdg_surface_schedule_configure(toplevel->base);
}

uint32_t wyo_xdg_toplevel_set_maximized(struct wyo_xdg_toplevel *toplevel,
		bool maximized) {
	toplevel->scheduled.maximized = maximized;
	return wyo_xdg_surface_schedule_configure(toplevel->base);
}

uint32_t wyo_xdg_toplevel_set_fullscreen(struct wyo_xdg_toplevel *toplevel,
		bool fullscreen) {
	toplevel->scheduled.fullscreen = fullscreen;
	return wyo_xdg_surface_schedule_configure(toplevel->base);
}

uint32_t wyo_xdg_toplevel_set_resizing(struct wyo_xdg_toplevel *toplevel,
		bool resizing) {
	toplevel->scheduled.resizing = resizing;
	return wyo_xdg_surface_schedule_configure(toplevel->base);
}

uint32_t wyo_xdg_toplevel_set_tiled(struct wyo_xdg_toplevel *toplevel,
		uint32_t tiled) {
	assert(toplevel->base->client->shell->version >=
		XDG_TOPLEVEL_STATE_TILED_LEFT_SINCE_VERSION);
	toplevel->scheduled.tiled = tiled;
	return wyo_xdg_surface_schedule_configure(toplevel->base);
}

uint32_t wyo_xdg_toplevel_set_bounds(struct wyo_xdg_toplevel *toplevel,
		int32_t width, int32_t height) {
	assert(toplevel->base->client->shell->version >=
		XDG_TOPLEVEL_CONFIGURE_BOUNDS_SINCE_VERSION);
	assert(width >= 0 && height >= 0);
	toplevel->scheduled.fields |= WYO_XDG_TOPLEVEL_CONFIGURE_BOUNDS;
	toplevel->scheduled.bounds.width = width;
	toplevel->scheduled.bounds.height = height;
	return wyo_xdg_surface_schedule_configure(toplevel->base);
}

uint32_t wyo_xdg_toplevel_set_wm_capabilities(struct wyo_xdg_toplevel *toplevel,
		uint32_t caps) {
	assert(toplevel->base->client->shell->version >=
		XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION);
	toplevel->scheduled.fields |= WYO_XDG_TOPLEVEL_CONFIGURE_WM_CAPABILITIES;
	toplevel->scheduled.wm_capabilities = caps;
	return wyo_xdg_surface_schedule_configure(toplevel->base);
}

uint32_t wyo_xdg_toplevel_set_suspended(struct wyo_xdg_toplevel *toplevel,
		bool suspended) {
	assert(toplevel->base->client->shell->version >=
		XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION);
	toplevel->scheduled.suspended = suspended;
	return wyo_xdg_surface_schedule_configure(toplevel->base);
}

uint32_t wyo_xdg_toplevel_set_constrained(struct wyo_xdg_toplevel *toplevel, uint32_t constrained) {
	assert(toplevel->base->client->shell->version >=
		XDG_TOPLEVEL_STATE_CONSTRAINED_LEFT_SINCE_VERSION);
	toplevel->scheduled.constrained = constrained;
	return wyo_xdg_surface_schedule_configure(toplevel->base);
}

void handle_xdg_popup_ack_configure(
		struct wyo_xdg_popup *popup,
		struct wyo_xdg_popup_configure *configure) {
	popup->pending.geometry = configure->geometry;
	popup->pending.reactive = configure->rules.reactive;
}

struct wyo_xdg_popup_configure *send_xdg_popup_configure(
		struct wyo_xdg_popup *popup) {
	struct wyo_xdg_popup_configure *configure = calloc(1, sizeof(*configure));
	if (configure == NULL) {
		wl_resource_post_no_memory(popup->resource);
		return NULL;
	}
	*configure = popup->scheduled;

	uint32_t version = wl_resource_get_version(popup->resource);

	if ((configure->fields & WYO_XDG_POPUP_CONFIGURE_REPOSITION_TOKEN) &&
			version >= XDG_POPUP_REPOSITIONED_SINCE_VERSION) {
		xdg_popup_send_repositioned(popup->resource,
			configure->reposition_token);
	}

	struct wlr_box *geometry = &configure->geometry;
	assert(geometry->width > 0 && geometry->height > 0);
	xdg_popup_send_configure(popup->resource,
		geometry->x, geometry->y,
		geometry->width, geometry->height);

	popup->scheduled.fields = 0;

	return configure;
}

static void xdg_popup_grab_end(struct wyo_xdg_popup_grab *popup_grab) {
	struct wyo_xdg_popup *popup, *tmp;
	wl_list_for_each_safe(popup, tmp, &popup_grab->popups, grab_link) {
		xdg_popup_send_popup_done(popup->resource);
	}

	wyo_seat_pointer_end_grab(popup_grab->seat);
	wyo_seat_keyboard_end_grab(popup_grab->seat);
	wyo_seat_touch_end_grab(popup_grab->seat);
}

static void xdg_pointer_grab_enter(struct wyo_seat_pointer_grab *grab,
		struct wyo_surface *surface, double sx, double sy) {
	struct wyo_xdg_popup_grab *popup_grab = grab->data;
	if (wl_resource_get_client(surface->resource) == popup_grab->client) {
		wyo_seat_pointer_enter(grab->seat, surface, sx, sy);
	} else {
		wyo_seat_pointer_clear_focus(grab->seat);
	}
}

static void xdg_pointer_grab_clear_focus(struct wyo_seat_pointer_grab *grab) {
	wyo_seat_pointer_clear_focus(grab->seat);
}

static void xdg_pointer_grab_motion(struct wyo_seat_pointer_grab *grab,
		uint32_t time, double sx, double sy) {
	wyo_seat_pointer_send_motion(grab->seat, time, sx, sy);
}

static uint32_t xdg_pointer_grab_button(struct wyo_seat_pointer_grab *grab,
		uint32_t time, uint32_t button, uint32_t state) {
	uint32_t serial =
		wyo_seat_pointer_send_button(grab->seat, time, button, state);
	if (serial) {
		return serial;
	} else {
		xdg_popup_grab_end(grab->data);
		return 0;
	}
}

static void xdg_pointer_grab_axis(struct wyo_seat_pointer_grab *grab,
		uint32_t time, enum wl_pointer_axis orientation, double value,
		int32_t value_discrete, enum wl_pointer_axis_source source,
		enum wl_pointer_axis_relative_direction relative_direction) {
	wyo_seat_pointer_send_axis(grab->seat, time, orientation, value,
		value_discrete, source, relative_direction);
}

static void xdg_pointer_grab_frame(struct wyo_seat_pointer_grab *grab) {
	wyo_seat_pointer_send_frame(grab->seat);
}

static void xdg_pointer_grab_cancel(struct wyo_seat_pointer_grab *grab) {
	xdg_popup_grab_end(grab->data);
}

static const struct wyo_pointer_grab_interface xdg_pointer_grab_impl = {
	.enter = xdg_pointer_grab_enter,
	.clear_focus = xdg_pointer_grab_clear_focus,
	.motion = xdg_pointer_grab_motion,
	.button = xdg_pointer_grab_button,
	.cancel = xdg_pointer_grab_cancel,
	.axis = xdg_pointer_grab_axis,
	.frame = xdg_pointer_grab_frame,
};

static void xdg_keyboard_grab_enter(struct wyo_seat_keyboard_grab *grab,
		struct wyo_surface *surface, const uint32_t keycodes[], size_t num_keycodes,
		const struct wlr_keyboard_modifiers *modifiers) {
	// keyboard focus should remain on the popup
}

static void xdg_keyboard_grab_clear_focus(struct wyo_seat_keyboard_grab *grab) {
	// keyboard focus should remain on the popup
}

static void xdg_keyboard_grab_key(struct wyo_seat_keyboard_grab *grab, uint32_t time,
		uint32_t key, uint32_t state) {
	wyo_seat_keyboard_send_key(grab->seat, time, key, state);
}

static void xdg_keyboard_grab_modifiers(struct wyo_seat_keyboard_grab *grab,
		const struct wlr_keyboard_modifiers *modifiers) {
	wyo_seat_keyboard_send_modifiers(grab->seat, modifiers);
}

static void xdg_keyboard_grab_cancel(struct wyo_seat_keyboard_grab *grab) {
	wyo_seat_pointer_end_grab(grab->seat);
}

static const struct wyo_keyboard_grab_interface xdg_keyboard_grab_impl = {
	.enter = xdg_keyboard_grab_enter,
	.clear_focus = xdg_keyboard_grab_clear_focus,
	.key = xdg_keyboard_grab_key,
	.modifiers = xdg_keyboard_grab_modifiers,
	.cancel = xdg_keyboard_grab_cancel,
};

static uint32_t xdg_touch_grab_down(struct wyo_seat_touch_grab *grab,
		uint32_t time, struct wyo_touch_point *point) {
	struct wyo_xdg_popup_grab *popup_grab = grab->data;

	if (wl_resource_get_client(point->surface->resource) != popup_grab->client) {
		xdg_popup_grab_end(grab->data);
		return 0;
	}

	return wyo_seat_touch_send_down(grab->seat, point->surface, time,
			point->touch_id, point->sx, point->sy);
}

static uint32_t xdg_touch_grab_up(struct wyo_seat_touch_grab *grab,
		uint32_t time, struct wyo_touch_point *point) {
	return wyo_seat_touch_send_up(grab->seat, time, point->touch_id);
}

static void xdg_touch_grab_motion(struct wyo_seat_touch_grab *grab,
		uint32_t time, struct wyo_touch_point *point) {
	wyo_seat_touch_send_motion(grab->seat, time, point->touch_id, point->sx,
		point->sy);
}

static void xdg_touch_grab_enter(struct wyo_seat_touch_grab *grab,
		uint32_t time, struct wyo_touch_point *point) {
}

static void xdg_touch_grab_frame(struct wyo_seat_touch_grab *grab) {
	wyo_seat_touch_send_frame(grab->seat);
}

static void xdg_touch_grab_cancel(struct wyo_seat_touch_grab *grab) {
	wyo_seat_touch_end_grab(grab->seat);
}

static void xdg_touch_grab_clear_focus(struct wyo_seat_touch_grab *grab, uint32_t time_msec,
		struct wyo_touch_point *point) {
	wyo_seat_touch_point_clear_focus(grab->seat, time_msec, point->touch_id);
}

static const struct wyo_touch_grab_interface xdg_touch_grab_impl = {
	.down = xdg_touch_grab_down,
	.up = xdg_touch_grab_up,
	.motion = xdg_touch_grab_motion,
	.enter = xdg_touch_grab_enter,
	.frame = xdg_touch_grab_frame,
	.cancel = xdg_touch_grab_cancel,
	.clear_focus = xdg_touch_grab_clear_focus,
};

static void destroy_xdg_popup_grab(struct wyo_xdg_popup_grab *xdg_grab) {
	if (xdg_grab == NULL) {
		return;
	}

	wl_list_remove(&xdg_grab->seat_destroy.link);

	struct wyo_xdg_popup *popup, *tmp;
	wl_list_for_each_safe(popup, tmp, &xdg_grab->popups, grab_link) {
		wyo_xdg_popup_destroy(popup);
	}

	wl_list_remove(&xdg_grab->link);
	free(xdg_grab);
}

static void xdg_popup_grab_handle_seat_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_xdg_popup_grab *xdg_grab =
		wl_container_of(listener, xdg_grab, seat_destroy);
	destroy_xdg_popup_grab(xdg_grab);
}

static struct wyo_xdg_popup_grab *get_xdg_shell_popup_grab_from_seat(
		struct wyo_xdg_shell *shell, struct wyo_seat *seat) {
	struct wyo_xdg_popup_grab *xdg_grab;
	wl_list_for_each(xdg_grab, &shell->popup_grabs, link) {
		if (xdg_grab->seat == seat) {
			return xdg_grab;
		}
	}

	xdg_grab = calloc(1, sizeof(*xdg_grab));
	if (!xdg_grab) {
		return NULL;
	}

	xdg_grab->pointer_grab.data = xdg_grab;
	xdg_grab->pointer_grab.interface = &xdg_pointer_grab_impl;
	xdg_grab->keyboard_grab.data = xdg_grab;
	xdg_grab->keyboard_grab.interface = &xdg_keyboard_grab_impl;
	xdg_grab->touch_grab.data = xdg_grab;
	xdg_grab->touch_grab.interface = &xdg_touch_grab_impl;

	wl_list_init(&xdg_grab->popups);

	wl_list_insert(&shell->popup_grabs, &xdg_grab->link);
	xdg_grab->seat = seat;

	xdg_grab->seat_destroy.notify = xdg_popup_grab_handle_seat_destroy;
	wl_signal_add(&seat->events.destroy, &xdg_grab->seat_destroy);

	return xdg_grab;
}

void handle_xdg_popup_client_commit(struct wyo_xdg_popup *popup) {
	if (!popup->parent) {
		wyo_surface_reject_pending(popup->base->surface, popup->base->resource,
			XDG_SURFACE_ERROR_NOT_CONSTRUCTED, "xdg_popup has no parent");
		return;
	}
}

static const struct xdg_popup_interface xdg_popup_implementation;

struct wyo_xdg_popup *wyo_xdg_popup_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &xdg_popup_interface,
		&xdg_popup_implementation));
	return wl_resource_get_user_data(resource);
}

struct wyo_xdg_popup *wyo_xdg_popup_try_from_wlr_surface(struct wyo_surface *surface) {
	struct wyo_xdg_surface *xdg_surface = wyo_xdg_surface_try_from_wlr_surface(surface);
	if (xdg_surface == NULL || xdg_surface->role != WYO_XDG_SURFACE_ROLE_POPUP) {
		return NULL;
	}
	return xdg_surface->popup;
}

static void xdg_popup_handle_grab(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *seat_resource,
		uint32_t serial) {
	struct wyo_xdg_popup *popup =
		wyo_xdg_popup_from_resource(resource);
	if (!popup) {
		return;
	}

	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_resource(seat_resource);
	if (seat_client == NULL) {
		wyo_xdg_popup_destroy(popup);
		return;
	}
	if (popup->base->surface->mapped) {
		wl_resource_post_error(popup->resource,
			XDG_POPUP_ERROR_INVALID_GRAB,
			"xdg_popup is already mapped");
		return;
	}

	struct wyo_xdg_popup_grab *popup_grab = get_xdg_shell_popup_grab_from_seat(
		popup->base->client->shell, seat_client->seat);

	if (!wl_list_empty(&popup->base->popups)) {
		wl_resource_post_error(popup->base->client->resource,
			XDG_WM_BASE_ERROR_NOT_THE_TOPMOST_POPUP,
			"xdg_popup was not created on the topmost popup");
		return;
	}

	popup_grab->client = popup->base->client->client;
	popup->seat = seat_client->seat;

	wl_list_insert(&popup_grab->popups, &popup->grab_link);

	wyo_seat_pointer_start_grab(seat_client->seat,
		&popup_grab->pointer_grab);
	wyo_seat_keyboard_start_grab(seat_client->seat,
		&popup_grab->keyboard_grab);
	wyo_seat_touch_start_grab(seat_client->seat,
		&popup_grab->touch_grab);
}

static void xdg_popup_handle_reposition(
		struct wl_client *client, struct wl_resource *resource,
		struct wl_resource *positioner_resource, uint32_t token) {
	struct wyo_xdg_popup *popup =
		wyo_xdg_popup_from_resource(resource);
	if (!popup) {
		return;
	}

	struct wyo_xdg_positioner *positioner = wyo_xdg_positioner_from_resource(positioner_resource);
	if (!wyo_xdg_positioner_is_complete(positioner)) {
		wl_resource_post_error(popup->base->client->resource,
			XDG_WM_BASE_ERROR_INVALID_POSITIONER, "positioner object is not complete");
		return;
	}

	wyo_xdg_positioner_rules_get_geometry(
		&positioner->rules, &popup->scheduled.geometry);
	popup->scheduled.rules = positioner->rules;

	popup->scheduled.fields |= WYO_XDG_POPUP_CONFIGURE_REPOSITION_TOKEN;
	popup->scheduled.reposition_token = token;

	wyo_xdg_surface_schedule_configure(popup->base);

	wl_signal_emit_mutable(&popup->events.reposition, NULL);
}

static void xdg_popup_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	struct wyo_xdg_popup *popup =
		wyo_xdg_popup_from_resource(resource);

	if (popup && !wl_list_empty(&popup->base->popups)) {
		wl_resource_post_error(popup->base->client->resource,
			XDG_WM_BASE_ERROR_NOT_THE_TOPMOST_POPUP,
			"xdg_popup was destroyed while it was not the topmost popup");
		return;
	}

	wl_resource_destroy(resource);
}

static const struct xdg_popup_interface xdg_popup_implementation = {
	.destroy = xdg_popup_handle_destroy,
	.grab = xdg_popup_handle_grab,
	.reposition = xdg_popup_handle_reposition,
};

static const struct wyo_surface_synced_impl xdg_popup_synced_impl = {
	.state_size = sizeof(struct wyo_xdg_popup_state),
};

void create_xdg_popup(struct wyo_xdg_surface *surface, struct wyo_xdg_surface *parent,
		struct wyo_xdg_positioner *positioner, uint32_t id) {
	if (!wyo_xdg_positioner_is_complete(positioner)) {
		wl_resource_post_error(surface->client->resource,
			XDG_WM_BASE_ERROR_INVALID_POSITIONER, "positioner object is not complete");
		return;
	}

	if (!set_xdg_surface_role(surface, WYO_XDG_SURFACE_ROLE_POPUP)) {
		return;
	}

	if (parent != NULL && parent->role == WYO_XDG_SURFACE_ROLE_NONE) {
		wl_resource_post_error(surface->client->resource, XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT,
			"a popup parent must have a role");
		return;
	}

	assert(surface->popup == NULL);
	surface->popup = calloc(1, sizeof(*surface->popup));
	if (!surface->popup) {
		wl_resource_post_no_memory(surface->resource);
		return;
	}
	surface->popup->base = surface;

	if (!wyo_surface_synced_init(&surface->popup->synced, surface->surface,
			&xdg_popup_synced_impl, &surface->popup->pending,
			&surface->popup->current)) {
		goto error_popup;
	}

	surface->popup->resource = wl_resource_create(
		surface->client->client, &xdg_popup_interface,
		wl_resource_get_version(surface->resource), id);
	if (surface->popup->resource == NULL) {
		goto error_synced;
	}
	wl_resource_set_implementation(surface->popup->resource,
		&xdg_popup_implementation, surface->popup, NULL);

	surface->role = WYO_XDG_SURFACE_ROLE_POPUP;

	wyo_xdg_positioner_rules_get_geometry(
		&positioner->rules, &surface->popup->scheduled.geometry);
	surface->popup->scheduled.rules = positioner->rules;

	wl_signal_init(&surface->popup->events.destroy);
	wl_signal_init(&surface->popup->events.reposition);

	if (parent) {
		surface->popup->parent = parent->surface;
		wl_list_insert(&parent->popups, &surface->popup->link);
	} else {
		wl_list_init(&surface->popup->link);
	}

	set_xdg_surface_role_object(surface, surface->popup->resource);

	wl_signal_emit_mutable(&surface->client->shell->events.new_popup, surface->popup);
	if (parent) {
		wl_signal_emit_mutable(&parent->events.new_popup, surface->popup);
	}

	return;

error_synced:
	wyo_surface_synced_finish(&surface->popup->synced);
error_popup:
	free(surface->popup);
	surface->popup = NULL;
	wl_resource_post_no_memory(surface->resource);
}

void reset_xdg_popup(struct wyo_xdg_popup *popup) {
	if (popup->seat != NULL) {
		struct wyo_xdg_popup_grab *grab =
			get_xdg_shell_popup_grab_from_seat(
				popup->base->client->shell, popup->seat);

		wl_list_remove(&popup->grab_link);

		if (wl_list_empty(&grab->popups)) {
			if (grab->seat->pointer_state.grab == &grab->pointer_grab) {
				wyo_seat_pointer_end_grab(grab->seat);
			}
			if (grab->seat->keyboard_state.grab == &grab->keyboard_grab) {
				wyo_seat_keyboard_end_grab(grab->seat);
			}
			if (grab->seat->touch_state.grab == &grab->touch_grab) {
				wyo_seat_touch_end_grab(grab->seat);
			}

			destroy_xdg_popup_grab(grab);
		}

		popup->seat = NULL;
	}
}

void destroy_xdg_popup(struct wyo_xdg_popup *popup) {
	wyo_surface_unmap(popup->base->surface);
	reset_xdg_popup(popup);

	wl_signal_emit_mutable(&popup->events.destroy, NULL);

	assert(wl_list_empty(&popup->events.destroy.listener_list));
	assert(wl_list_empty(&popup->events.reposition.listener_list));

	wyo_surface_synced_finish(&popup->synced);
	popup->base->popup = NULL;
	wl_list_remove(&popup->link);
	wl_resource_set_user_data(popup->resource, NULL);
	free(popup);
}

void wyo_xdg_popup_destroy(struct wyo_xdg_popup *popup) {
	if (popup == NULL) {
		return;
	}

	struct wyo_xdg_popup *child, *child_tmp;
	wl_list_for_each_safe(child, child_tmp, &popup->base->popups, link) {
		wyo_xdg_popup_destroy(child);
	}

	xdg_popup_send_popup_done(popup->resource);
	destroy_xdg_popup(popup);
}

void wyo_xdg_popup_get_toplevel_coords(struct wyo_xdg_popup *popup,
		int popup_sx, int popup_sy, int *toplevel_sx, int *toplevel_sy) {
	struct wyo_surface *parent = popup->parent;
	struct wyo_xdg_surface *xdg_surface;
	while ((xdg_surface = wyo_xdg_surface_try_from_wlr_surface(parent))) {
		if (xdg_surface->role == WYO_XDG_SURFACE_ROLE_POPUP && xdg_surface->popup != NULL) {
			popup_sx += xdg_surface->popup->current.geometry.x;
			popup_sy += xdg_surface->popup->current.geometry.y;
			parent = xdg_surface->popup->parent;
		} else {
			popup_sx += xdg_surface->geometry.x;
			popup_sy += xdg_surface->geometry.y;
			break;
		}
	}
	assert(parent);

	*toplevel_sx = popup_sx;
	*toplevel_sy = popup_sy;
}

void wyo_xdg_popup_unconstrain_from_box(struct wyo_xdg_popup *popup,
		const struct wlr_box *toplevel_space_box) {
	int toplevel_sx, toplevel_sy;
	wyo_xdg_popup_get_toplevel_coords(popup,
		0, 0, &toplevel_sx, &toplevel_sy);
	struct wlr_box popup_constraint = {
		.x = toplevel_space_box->x - toplevel_sx,
		.y = toplevel_space_box->y - toplevel_sy,
		.width = toplevel_space_box->width,
		.height = toplevel_space_box->height,
	};
	wyo_xdg_positioner_rules_unconstrain_box(&popup->scheduled.rules,
		&popup_constraint, &popup->scheduled.geometry);
	wyo_xdg_surface_schedule_configure(popup->base);
}

static const struct xdg_positioner_interface xdg_positioner_implementation;

struct wyo_xdg_positioner *wyo_xdg_positioner_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &xdg_positioner_interface,
		&xdg_positioner_implementation));
	return wl_resource_get_user_data(resource);
}

static void xdg_positioner_handle_set_size(struct wl_client *client,
		struct wl_resource *resource, int32_t width, int32_t height) {
	struct wyo_xdg_positioner *positioner =
		wyo_xdg_positioner_from_resource(resource);

	if (width < 1 || height < 1) {
		wl_resource_post_error(resource,
			XDG_POSITIONER_ERROR_INVALID_INPUT,
			"width and height must be positive and non-zero");
		return;
	}

	positioner->rules.size.width = width;
	positioner->rules.size.height = height;
}

static void xdg_positioner_handle_set_anchor_rect(struct wl_client *client,
		struct wl_resource *resource, int32_t x, int32_t y, int32_t width,
		int32_t height) {
	struct wyo_xdg_positioner *positioner =
		wyo_xdg_positioner_from_resource(resource);

	if (width < 0 || height < 0) {
		wl_resource_post_error(resource,
			XDG_POSITIONER_ERROR_INVALID_INPUT,
			"width and height must be positive");
		return;
	}

	positioner->rules.anchor_rect.x = x;
	positioner->rules.anchor_rect.y = y;
	positioner->rules.anchor_rect.width = width;
	positioner->rules.anchor_rect.height = height;
}

static void xdg_positioner_handle_set_anchor(struct wl_client *client,
		struct wl_resource *resource, uint32_t anchor) {
	struct wyo_xdg_positioner *positioner =
		wyo_xdg_positioner_from_resource(resource);

	uint32_t version = wl_resource_get_version(resource);
	if (!xdg_positioner_anchor_is_valid(anchor, version)) {
		wl_resource_post_error(resource,
			XDG_POSITIONER_ERROR_INVALID_INPUT,
			"invalid anchor value");
		return;
	}

	positioner->rules.anchor = anchor;
}

static void xdg_positioner_handle_set_gravity(struct wl_client *client,
		struct wl_resource *resource, uint32_t gravity) {
	struct wyo_xdg_positioner *positioner =
		wyo_xdg_positioner_from_resource(resource);

	uint32_t version = wl_resource_get_version(resource);
	if (!xdg_positioner_gravity_is_valid(gravity, version)) {
		wl_resource_post_error(resource,
			XDG_POSITIONER_ERROR_INVALID_INPUT,
			"invalid gravity value");
		return;
	}

	positioner->rules.gravity = gravity;
}

static void xdg_positioner_handle_set_constraint_adjustment(
		struct wl_client *client, struct wl_resource *resource,
		uint32_t constraint_adjustment) {
	struct wyo_xdg_positioner *positioner =
		wyo_xdg_positioner_from_resource(resource);

	uint32_t version = wl_resource_get_version(resource);
	if (!xdg_positioner_constraint_adjustment_is_valid(constraint_adjustment, version)) {
		wl_resource_post_error(resource,
			XDG_POSITIONER_ERROR_INVALID_INPUT,
			"invalid constraint_adjustment value");
		return;
	}

	positioner->rules.constraint_adjustment = constraint_adjustment;
}

static void xdg_positioner_handle_set_offset(struct wl_client *client,
		struct wl_resource *resource, int32_t x, int32_t y) {
	struct wyo_xdg_positioner *positioner =
		wyo_xdg_positioner_from_resource(resource);

	positioner->rules.offset.x = x;
	positioner->rules.offset.y = y;
}

static void xdg_positioner_handle_set_reactive(
		struct wl_client *client, struct wl_resource *resource) {
	struct wyo_xdg_positioner *positioner =
		wyo_xdg_positioner_from_resource(resource);

	positioner->rules.reactive = true;
}

static void xdg_positioner_handle_set_parent_configure(
		struct wl_client *client, struct wl_resource *resource,
		uint32_t serial) {
	struct wyo_xdg_positioner *positioner =
		wyo_xdg_positioner_from_resource(resource);

	positioner->rules.has_parent_configure_serial = true;
	positioner->rules.parent_configure_serial = serial;
}

static void xdg_positioner_handle_set_parent_size(struct wl_client *client,
		struct wl_resource *resource,
		int32_t parent_width, int32_t parent_height) {
	struct wyo_xdg_positioner *positioner =
		wyo_xdg_positioner_from_resource(resource);

	positioner->rules.parent_size.width = parent_width;
	positioner->rules.parent_size.height = parent_height;
}

static void xdg_positioner_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct xdg_positioner_interface
		xdg_positioner_implementation = {
	.destroy = xdg_positioner_handle_destroy,
	.set_size = xdg_positioner_handle_set_size,
	.set_anchor_rect = xdg_positioner_handle_set_anchor_rect,
	.set_anchor = xdg_positioner_handle_set_anchor,
	.set_gravity = xdg_positioner_handle_set_gravity,
	.set_constraint_adjustment =
		xdg_positioner_handle_set_constraint_adjustment,
	.set_offset = xdg_positioner_handle_set_offset,
	.set_reactive = xdg_positioner_handle_set_reactive,
	.set_parent_size = xdg_positioner_handle_set_parent_size,
	.set_parent_configure = xdg_positioner_handle_set_parent_configure,
};

static void xdg_positioner_handle_resource_destroy(
		struct wl_resource *resource) {
	struct wyo_xdg_positioner *positioner =
		wyo_xdg_positioner_from_resource(resource);
	free(positioner);
}

void create_xdg_positioner(struct wyo_xdg_client *client, uint32_t id) {
	struct wyo_xdg_positioner *positioner = calloc(1, sizeof(*positioner));
	if (positioner == NULL) {
		wl_client_post_no_memory(client->client);
		return;
	}

	positioner->resource = wl_resource_create(client->client,
		&xdg_positioner_interface,
		wl_resource_get_version(client->resource),
		id);
	if (positioner->resource == NULL) {
		free(positioner);
		wl_client_post_no_memory(client->client);
		return;
	}
	wl_resource_set_implementation(positioner->resource,
		&xdg_positioner_implementation,
		positioner, xdg_positioner_handle_resource_destroy);
}

static uint32_t xdg_positioner_anchor_to_wlr_edges(
		enum xdg_positioner_anchor anchor) {
	switch (anchor) {
	case XDG_POSITIONER_ANCHOR_NONE:
		return WLR_EDGE_NONE;
	case XDG_POSITIONER_ANCHOR_TOP:
		return WLR_EDGE_TOP;
	case XDG_POSITIONER_ANCHOR_TOP_LEFT:
		return WLR_EDGE_TOP | WLR_EDGE_LEFT;
	case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
		return WLR_EDGE_TOP | WLR_EDGE_RIGHT;
	case XDG_POSITIONER_ANCHOR_BOTTOM:
		return WLR_EDGE_BOTTOM;
	case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
		return WLR_EDGE_BOTTOM | WLR_EDGE_LEFT;
	case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
		return WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT;
	case XDG_POSITIONER_ANCHOR_LEFT:
		return WLR_EDGE_LEFT;
	case XDG_POSITIONER_ANCHOR_RIGHT:
		return WLR_EDGE_RIGHT;
	}

	abort(); // Unreachable
}

static uint32_t xdg_positioner_gravity_to_wlr_edges(
		enum xdg_positioner_gravity gravity) {
	// Gravity and edge enums are the same
	return xdg_positioner_anchor_to_wlr_edges((enum xdg_positioner_anchor)gravity);
}

bool wyo_xdg_positioner_is_complete(struct wyo_xdg_positioner *positioner) {
	struct wyo_xdg_positioner_rules *rules = &positioner->rules;
	return rules->size.width > 0 && rules->anchor_rect.width > 0;
}

void wyo_xdg_positioner_rules_get_geometry(
		const struct wyo_xdg_positioner_rules *rules, struct wlr_box *box) {
	box->x = rules->offset.x;
	box->y = rules->offset.y;
	box->width = rules->size.width;
	box->height = rules->size.height;

	uint32_t edges = xdg_positioner_anchor_to_wlr_edges(rules->anchor);

	if (edges & WLR_EDGE_TOP) {
		box->y += rules->anchor_rect.y;
	} else if (edges & WLR_EDGE_BOTTOM) {
		box->y += rules->anchor_rect.y + rules->anchor_rect.height;
	} else {
		box->y += rules->anchor_rect.y + rules->anchor_rect.height / 2;
	}

	if (edges & WLR_EDGE_LEFT) {
		box->x += rules->anchor_rect.x;
	} else if (edges & WLR_EDGE_RIGHT) {
		box->x += rules->anchor_rect.x + rules->anchor_rect.width;
	} else {
		box->x += rules->anchor_rect.x + rules->anchor_rect.width / 2;
	}

	edges = xdg_positioner_gravity_to_wlr_edges(rules->gravity);

	if (edges & WLR_EDGE_TOP) {
		box->y -= box->height;
	} else if (~edges & WLR_EDGE_BOTTOM) {
		box->y -= box->height / 2;
	}

	if (edges & WLR_EDGE_LEFT) {
		box->x -= box->width;
	} else if (~edges & WLR_EDGE_RIGHT) {
		box->x -= box->width / 2;
	}
}

static enum xdg_positioner_anchor xdg_positioner_anchor_invert_x(
		enum xdg_positioner_anchor anchor) {
	switch (anchor) {
	case XDG_POSITIONER_ANCHOR_LEFT:
		return XDG_POSITIONER_ANCHOR_RIGHT;
	case XDG_POSITIONER_ANCHOR_RIGHT:
		return XDG_POSITIONER_ANCHOR_LEFT;
	case XDG_POSITIONER_ANCHOR_TOP_LEFT:
		return XDG_POSITIONER_ANCHOR_TOP_RIGHT;
	case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
		return XDG_POSITIONER_ANCHOR_TOP_LEFT;
	case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
		return XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT;
	case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
		return XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
	default:
		return anchor;
	}
}

static enum xdg_positioner_gravity xdg_positioner_gravity_invert_x(
		enum xdg_positioner_gravity gravity) {
	// gravity and edge enums are the same
	return (enum xdg_positioner_gravity)xdg_positioner_anchor_invert_x(
		(enum xdg_positioner_anchor)gravity);
}

static enum xdg_positioner_anchor xdg_positioner_anchor_invert_y(
		enum xdg_positioner_anchor anchor) {
	switch (anchor) {
	case XDG_POSITIONER_ANCHOR_TOP:
		return XDG_POSITIONER_ANCHOR_BOTTOM;
	case XDG_POSITIONER_ANCHOR_BOTTOM:
		return XDG_POSITIONER_ANCHOR_TOP;
	case XDG_POSITIONER_ANCHOR_TOP_LEFT:
		return XDG_POSITIONER_ANCHOR_BOTTOM_LEFT;
	case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
		return XDG_POSITIONER_ANCHOR_TOP_LEFT;
	case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
		return XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT;
	case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT:
		return XDG_POSITIONER_ANCHOR_TOP_RIGHT;
	default:
		return anchor;
	}
}

static enum xdg_positioner_gravity xdg_positioner_gravity_invert_y(
		enum xdg_positioner_gravity gravity) {
	// gravity and edge enums are the same
	return (enum xdg_positioner_gravity)xdg_positioner_anchor_invert_y(
		(enum xdg_positioner_anchor)gravity);
}

/**
 * Distances from each edge of the box to the corresponding edge of
 * the anchor rect. Each distance is positive if the edge is outside
 * the anchor rect, and negative if the edge is inside it.
 */
struct constraint_offsets {
	int top;
	int bottom;
	int left;
	int right;
};

static bool is_unconstrained(const struct constraint_offsets *offsets) {
	return offsets->top <= 0 && offsets->bottom <= 0 &&
		offsets->left <= 0 && offsets->right <= 0;
}

static void get_constrained_box_offsets(const struct wlr_box *constraint,
		const struct wlr_box *box, struct constraint_offsets *offsets) {
	offsets->left = constraint->x - box->x;
	offsets->right = box->x + box->width - constraint->x - constraint->width;
	offsets->top = constraint->y - box->y;
	offsets->bottom = box->y + box->height - constraint->y - constraint->height;
}

static bool xdg_positioner_rules_unconstrain_by_flip(
		const struct wyo_xdg_positioner_rules *rules,
		const struct wlr_box *constraint, struct wlr_box *box,
		struct constraint_offsets *offsets) {
	// If none of the edges are constrained, no need to flip.
	// If both edges are constrained, the box is bigger than
	// the anchor rect and flipping won't help anyway.
	bool flip_x = ((offsets->left > 0) ^ (offsets->right > 0)) &&
		(rules->constraint_adjustment & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X);
	bool flip_y = ((offsets->top > 0) ^ (offsets->bottom > 0)) &&
		(rules->constraint_adjustment & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y);

	if (!flip_x && !flip_y) {
		return false;
	}

	struct wyo_xdg_positioner_rules flipped = *rules;
	if (flip_x) {
		flipped.anchor = xdg_positioner_anchor_invert_x(flipped.anchor);
		flipped.gravity = xdg_positioner_gravity_invert_x(flipped.gravity);
	}
	if (flip_y) {
		flipped.anchor = xdg_positioner_anchor_invert_y(flipped.anchor);
		flipped.gravity = xdg_positioner_gravity_invert_y(flipped.gravity);
	}

	struct wlr_box flipped_box;
	wyo_xdg_positioner_rules_get_geometry(&flipped, &flipped_box);
	struct constraint_offsets flipped_offsets;
	get_constrained_box_offsets(constraint, &flipped_box, &flipped_offsets);

	// Only apply flipping if it helps
	if (flipped_offsets.left <= 0 && flipped_offsets.right <= 0) {
		box->x = flipped_box.x;
		offsets->left = flipped_offsets.left;
		offsets->right = flipped_offsets.right;
	}
	if (flipped_offsets.top <= 0 && flipped_offsets.bottom <= 0) {
		box->y = flipped_box.y;
		offsets->top = flipped_offsets.top;
		offsets->bottom = flipped_offsets.bottom;
	}

	return is_unconstrained(offsets);
}

static bool xdg_positioner_rules_unconstrain_by_slide(
		const struct wyo_xdg_positioner_rules *rules,
		const struct wlr_box *constraint, struct wlr_box *box,
		struct constraint_offsets *offsets) {
	uint32_t gravity = xdg_positioner_gravity_to_wlr_edges(rules->gravity);

	bool slide_x = (offsets->left > 0 || offsets->right > 0) &&
		(rules->constraint_adjustment & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X);
	bool slide_y = (offsets->top > 0 || offsets->bottom > 0) &&
		(rules->constraint_adjustment & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y);

	if (!slide_x && !slide_y) {
		return false;
	}

	if (slide_x) {
		if (offsets->left > 0 && offsets->right > 0) {
			// The protocol states: "First try to slide towards the direction of
			// the gravity [...] Then try to slide towards the opposite direction
			// of the gravity". The only situation where this order matters is when
			// the box is bigger than the anchor rect and completely includes it.
			// In this case, the second slide will fail immediately, so simply
			// slide towards the direction of the gravity.
			// Note that the protocol doesn't specify the behavior when there is no
			// gravity on the axis (which is what e.g. GTK tooltips use). In this
			// case, fall back to sliding the box to the right/bottom, which is what
			// GTK X11 popup adjustment code does.
			if (gravity & WLR_EDGE_LEFT) {
				box->x -= offsets->right;
			} else {
				box->x += offsets->left;
			}
		} else {
			// If at least one edge is already unconstrained, the order of slide
			// attempts doesn't matter. Slide for the minimal distance needed to
			// satisfy the requirement of constraining one edge or unconstraining
			// another.
			int abs_left = offsets->left > 0 ? offsets->left : -offsets->left;
			int abs_right = offsets->right > 0 ? offsets->right : -offsets->right;
			if (abs_left < abs_right) {
				box->x += offsets->left;
			} else {
				box->x -= offsets->right;
			}
		}
	}
	if (slide_y) {
		if (offsets->top > 0 && offsets->bottom > 0) {
			if (gravity & WLR_EDGE_TOP) {
				box->y -= offsets->bottom;
			} else {
				box->y += offsets->top;
			}
		} else {
			int abs_top = offsets->top > 0 ? offsets->top : -offsets->top;
			int abs_bottom = offsets->bottom > 0 ? offsets->bottom : -offsets->bottom;
			if (abs_top < abs_bottom) {
				box->y += offsets->top;
			} else {
				box->y -= offsets->bottom;
			}
		}
	}

	get_constrained_box_offsets(constraint, box, offsets);
	return is_unconstrained(offsets);
}

static bool xdg_positioner_rules_unconstrain_by_resize(
		const struct wyo_xdg_positioner_rules *rules,
		const struct wlr_box *constraint, struct wlr_box *box,
		struct constraint_offsets *offsets) {
	bool resize_x = (offsets->left > 0 || offsets->right > 0) &&
		(rules->constraint_adjustment & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X);
	bool resize_y = (offsets->top > 0 || offsets->bottom > 0) &&
		(rules->constraint_adjustment & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y);

	if (!resize_x && !resize_y) {
		return false;
	}

	if (offsets->left < 0) {
		offsets->left = 0;
	}
	if (offsets->right < 0) {
		offsets->right = 0;
	}
	if (offsets->top < 0) {
		offsets->top = 0;
	}
	if (offsets->bottom < 0) {
		offsets->bottom = 0;
	}

	// Try to satisfy the constraints by clipping the box.
	struct wlr_box resized_box = *box;
	if (resize_x) {
		resized_box.x += offsets->left;
		resized_box.width -= offsets->left + offsets->right;
	}
	if (resize_y) {
		resized_box.y += offsets->top;
		resized_box.height -= offsets->top + offsets->bottom;
	}

	if (wyo_box_empty(&resized_box)) {
		return false;
	}

	*box = resized_box;
	get_constrained_box_offsets(constraint, box, offsets);
	return is_unconstrained(offsets);
}

void wyo_xdg_positioner_rules_unconstrain_box(
		const struct wyo_xdg_positioner_rules *rules,
		const struct wlr_box *constraint, struct wlr_box *box) {
	struct constraint_offsets offsets;
	get_constrained_box_offsets(constraint, box, &offsets);
	if (is_unconstrained(&offsets)) {
		// Already unconstrained
		return;
	}
	if (xdg_positioner_rules_unconstrain_by_flip(rules, constraint, box, &offsets)) {
		return;
	}
	if (xdg_positioner_rules_unconstrain_by_slide(rules, constraint, box, &offsets)) {
		return;
	}
	if (xdg_positioner_rules_unconstrain_by_resize(rules, constraint, box, &offsets)) {
		return;
	}
}

static bool in_range(char x, uint8_t low, uint8_t high) {
	uint8_t v = (uint8_t)x;
	return low <= v && v <= high;
}

bool is_utf8(const char *string) {
	/* Returns true iff the string is 'well-formed', as defined by
	 * Unicode Standard 15.0.0. See Chapter 3, D92 and Table 3.7.
	 *
	 * UTF-8 strings are sequences of code points encoded in one of the
	 * following ways. The first byte determines the pattern.
	 *
	 * 00..7F
	 * C2..DF 80..BF
	 * E0     A0..BF 80..BF
	 * E1..EC 80..BF 80..BF
	 * ED     80..9F 80..BF
	 * EE..EF 80..BF 80..BF
	 * F0     90..BF 80..BF 80..BF
	 * F1..F3 80..BF 80..BF 80..BF
	 * F4     80..8F 80..BF 80..BF
	 */
	uint8_t range_table[9][8] = {
		{0x00, 0x7F},
		{0xC2, 0xDF, 0x80, 0xBF},
		{0xE0, 0xE0, 0xA0, 0xBF, 0x80, 0xBF},
		{0xE1, 0xEC, 0x80, 0xBF, 0x80, 0xBF},
		{0xED, 0xED, 0x80, 0x9F, 0x80, 0xBF},
		{0xEE, 0xEF, 0x80, 0xBF, 0x80, 0xBF},
		{0xF0, 0xF0, 0x90, 0xBF, 0x80, 0xBF, 0x80, 0xBF},
		{0xF1, 0xF3, 0x80, 0xBF, 0x80, 0xBF, 0x80, 0xBF},
		{0xF4, 0xF4, 0x80, 0x8F, 0x80, 0xBF, 0x80, 0xBF},
	};
	int lengths[9] = {
		1, 2, 3, 3, 3, 3, 4, 4, 4
	};

	while (string[0]) {
		bool accept = false;
		for (int i = 0; i < 9; i++) {
			if (!in_range(string[0], range_table[i][0],
					range_table[i][1])) {
				continue;
			}
			for (int j = 1; j < lengths[i]; j++) {
				if (!in_range(string[j], range_table[i][2 * j],
						range_table[i][2 * j + 1])) {
					// Early exit is necessary to avoid
					// reading past the null terminator
					return false;
				}
			}
			string += lengths[i];
			accept = true;
			break;
		}
		if (!accept) {
			return false;
		}
	}

	return true;
}

#define DECORATION_MANAGER_VERSION 1

static const struct zxdg_toplevel_decoration_v1_interface
	toplevel_decoration_impl;

static struct wyo_xdg_toplevel_decoration *toplevel_decoration_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zxdg_toplevel_decoration_v1_interface, &toplevel_decoration_impl));
	return wl_resource_get_user_data(resource);
}

static void toplevel_decoration_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void toplevel_decoration_handle_set_mode(struct wl_client *client,
		struct wl_resource *resource,
		enum zxdg_toplevel_decoration_v1_mode mode) {
	struct wyo_xdg_toplevel_decoration *decoration =
		toplevel_decoration_from_resource(resource);

	decoration->requested_mode =
		(enum wyo_xdg_toplevel_decoration_mode)mode;
	wl_signal_emit_mutable(&decoration->events.request_mode, decoration);
}

static void toplevel_decoration_handle_unset_mode(struct wl_client *client,
		struct wl_resource *resource) {
	struct wyo_xdg_toplevel_decoration *decoration =
		toplevel_decoration_from_resource(resource);

	decoration->requested_mode = WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_NONE;
	wl_signal_emit_mutable(&decoration->events.request_mode, decoration);
}

static const struct zxdg_toplevel_decoration_v1_interface
		toplevel_decoration_impl = {
	.destroy = toplevel_decoration_handle_destroy,
	.set_mode = toplevel_decoration_handle_set_mode,
	.unset_mode = toplevel_decoration_handle_unset_mode,
};

uint32_t wyo_xdg_toplevel_decoration_set_mode(
		struct wyo_xdg_toplevel_decoration *decoration,
		enum wyo_xdg_toplevel_decoration_mode mode) {
	assert(mode != WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_NONE);
	decoration->scheduled_mode = mode;
	return wyo_xdg_surface_schedule_configure(decoration->toplevel->base);
}

static void toplevel_decoration_handle_resource_destroy(
		struct wl_resource *resource) {
	struct wyo_xdg_toplevel_decoration *decoration =
		toplevel_decoration_from_resource(resource);
	wl_signal_emit_mutable(&decoration->events.destroy, decoration);

	assert(wl_list_empty(&decoration->events.destroy.listener_list));
	assert(wl_list_empty(&decoration->events.request_mode.listener_list));

	wyo_surface_synced_finish(&decoration->synced);
	wl_list_remove(&decoration->toplevel_destroy.link);
	wl_list_remove(&decoration->surface_configure.link);
	wl_list_remove(&decoration->surface_ack_configure.link);
	struct wyo_xdg_toplevel_decoration_configure *configure, *tmp;
	wl_list_for_each_safe(configure, tmp, &decoration->configure_list, link) {
		free(configure);
	}
	wl_list_remove(&decoration->link);
	free(decoration);
}

static void toplevel_decoration_handle_toplevel_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_xdg_toplevel_decoration *decoration =
		wl_container_of(listener, decoration, toplevel_destroy);

	wl_resource_post_error(decoration->resource,
		ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ORPHANED,
		"xdg_toplevel destroyed before xdg_toplevel_decoration");

	wl_resource_destroy(decoration->resource);
}

static void toplevel_decoration_handle_surface_configure(
		struct wl_listener *listener, void *data) {
	struct wyo_xdg_toplevel_decoration *decoration =
		wl_container_of(listener, decoration, surface_configure);
	struct wyo_xdg_surface_configure *surface_configure = data;

	if (decoration->pending.mode == decoration->scheduled_mode) {
		return;
	}

	struct wyo_xdg_toplevel_decoration_configure *configure = calloc(1, sizeof(*configure));
	if (configure == NULL) {
		return;
	}
	configure->surface_configure = surface_configure;
	configure->mode = decoration->scheduled_mode;
	wl_list_insert(decoration->configure_list.prev, &configure->link);

	zxdg_toplevel_decoration_v1_send_configure(decoration->resource,
		configure->mode);
}

static void toplevel_decoration_handle_surface_ack_configure(
		struct wl_listener *listener, void *data) {
	struct wyo_xdg_toplevel_decoration *decoration =
		wl_container_of(listener, decoration, surface_ack_configure);
	struct wyo_xdg_surface_configure *surface_configure = data;

	// First find the ack'ed configure
	bool found = false;
	struct wyo_xdg_toplevel_decoration_configure *configure, *tmp;
	wl_list_for_each(configure, &decoration->configure_list, link) {
		if (configure->surface_configure == surface_configure) {
			found = true;
			break;
		}
	}
	if (!found) {
		return;
	}
	// Then remove old configures from the list
	wl_list_for_each_safe(configure, tmp, &decoration->configure_list, link) {
		if (configure->surface_configure == surface_configure) {
			break;
		}
		wl_list_remove(&configure->link);
		free(configure);
	}

	decoration->pending.mode = configure->mode;

	wl_list_remove(&configure->link);
	free(configure);
}

static const struct wyo_surface_synced_impl surface_synced_impl = {
	.state_size = sizeof(struct wyo_xdg_toplevel_decoration_state),
};

static const struct zxdg_decoration_manager_v1_interface decoration_manager_impl;

static struct wyo_xdg_decoration_manager *
		decoration_manager_from_resource(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zxdg_decoration_manager_v1_interface,
		&decoration_manager_impl));
	return wl_resource_get_user_data(resource);
}

static void decoration_manager_handle_destroy(
		struct wl_client *client, struct wl_resource *manager_resource) {
	wl_resource_destroy(manager_resource);
}

static void decoration_manager_handle_get_toplevel_decoration(
		struct wl_client *client, struct wl_resource *manager_resource,
		uint32_t id, struct wl_resource *toplevel_resource) {
	struct wyo_xdg_decoration_manager *manager =
		decoration_manager_from_resource(manager_resource);
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(toplevel_resource);

	if (wyo_surface_has_buffer(toplevel->base->surface)) {
		wl_resource_post_error(manager_resource,
			ZXDG_TOPLEVEL_DECORATION_V1_ERROR_UNCONFIGURED_BUFFER,
			"xdg_toplevel_decoration must not have a buffer at creation");
		return;
	}

	struct wyo_xdg_toplevel_decoration *existing;
	wl_list_for_each(existing, &manager->decorations, link) {
		if (existing->toplevel == toplevel) {
			wl_resource_post_error(manager_resource,
				ZXDG_TOPLEVEL_DECORATION_V1_ERROR_ALREADY_CONSTRUCTED,
				"xdg_toplevel already has a decoration object");
			return;
		}
	}

	struct wyo_xdg_toplevel_decoration *decoration = calloc(1, sizeof(*decoration));
	if (decoration == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	decoration->manager = manager;
	decoration->toplevel = toplevel;

	if (!wyo_surface_synced_init(&decoration->synced, toplevel->base->surface,
			&surface_synced_impl, &decoration->pending, &decoration->current)) {
		free(decoration);
		wl_client_post_no_memory(client);
		return;
	}

	uint32_t version = wl_resource_get_version(manager_resource);
	decoration->resource = wl_resource_create(client,
		&zxdg_toplevel_decoration_v1_interface, version, id);
	if (decoration->resource == NULL) {
		wyo_surface_synced_finish(&decoration->synced);
		free(decoration);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(decoration->resource,
		&toplevel_decoration_impl, decoration,
		toplevel_decoration_handle_resource_destroy);

	fprintf(stderr, "new xdg_toplevel_decoration %p (res %p)", decoration,
		decoration->resource);

	wl_list_init(&decoration->configure_list);

	wl_signal_init(&decoration->events.destroy);
	wl_signal_init(&decoration->events.request_mode);

	wl_signal_add(&toplevel->events.destroy, &decoration->toplevel_destroy);
	decoration->toplevel_destroy.notify = toplevel_decoration_handle_toplevel_destroy;
	wl_signal_add(&toplevel->base->events.configure, &decoration->surface_configure);
	decoration->surface_configure.notify = toplevel_decoration_handle_surface_configure;
	wl_signal_add(&toplevel->base->events.ack_configure, &decoration->surface_ack_configure);
	decoration->surface_ack_configure.notify = toplevel_decoration_handle_surface_ack_configure;

	wl_list_insert(&manager->decorations, &decoration->link);

	wl_signal_emit_mutable(&manager->events.new_toplevel_decoration, decoration);
}

static const struct zxdg_decoration_manager_v1_interface
		decoration_manager_impl = {
	.destroy = decoration_manager_handle_destroy,
	.get_toplevel_decoration = decoration_manager_handle_get_toplevel_decoration,
};

static void decoration_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wyo_xdg_decoration_manager *manager = data;

	struct wl_resource *resource = wl_resource_create(client,
		&zxdg_decoration_manager_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &decoration_manager_impl,
		manager, NULL);
}

static void deco_handle_display_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xdg_decoration_manager *manager =
		wl_container_of(listener, manager, display_destroy);
	wl_signal_emit_mutable(&manager->events.destroy, manager);

	assert(wl_list_empty(&manager->events.new_toplevel_decoration.listener_list));
	assert(wl_list_empty(&manager->events.destroy.listener_list));

	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

struct wyo_xdg_decoration_manager *
		wyo_xdg_decoration_manager_create(struct wl_display *display) {
	struct wyo_xdg_decoration_manager *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		return NULL;
	}
	manager->global = wl_global_create(display,
		&zxdg_decoration_manager_v1_interface, DECORATION_MANAGER_VERSION,
		manager, decoration_manager_bind);
	if (manager->global == NULL) {
		free(manager);
		return NULL;
	}
	wl_list_init(&manager->decorations);

	wl_signal_init(&manager->events.new_toplevel_decoration);
	wl_signal_init(&manager->events.destroy);

	manager->display_destroy.notify = deco_handle_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

#pragma GCC diagnostic pop

/*
 * Foreign-toplevel management, ported in-tree from wlroots 0.20.2 (MIT).
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define FOREIGN_TOPLEVEL_MANAGEMENT_V1_VERSION 3

#define FOREIGN_TOPLEVEL_HANDLE_V1_STATE_COUNT 32

static const struct zwlr_foreign_toplevel_handle_v1_interface toplevel_handle_impl;

static struct wyo_foreign_toplevel_handle_v1 *toplevel_handle_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
			&zwlr_foreign_toplevel_handle_v1_interface,
			&toplevel_handle_impl));
	return wl_resource_get_user_data(resource);
}

static void toplevel_handle_send_maximized_event(struct wl_resource *resource,
		bool state) {
	struct wyo_foreign_toplevel_handle_v1 *toplevel =
		toplevel_handle_from_resource(resource);
	if (!toplevel) {
		return;
	}
	struct wyo_foreign_toplevel_handle_v1_maximized_event event = {
		.toplevel = toplevel,
		.maximized = state,
	};
	wl_signal_emit_mutable(&toplevel->events.request_maximize, &event);
}

static void foreign_toplevel_handle_set_maximized(struct wl_client *client,
		struct wl_resource *resource) {
	toplevel_handle_send_maximized_event(resource, true);
}

static void foreign_toplevel_handle_unset_maximized(struct wl_client *client,
		struct wl_resource *resource) {
	toplevel_handle_send_maximized_event(resource, false);
}

static void toplevel_send_minimized_event(struct wl_resource *resource,
		bool state) {
	struct wyo_foreign_toplevel_handle_v1 *toplevel =
		toplevel_handle_from_resource(resource);
	if (!toplevel) {
		return;
	}

	struct wyo_foreign_toplevel_handle_v1_minimized_event event = {
		.toplevel = toplevel,
		.minimized = state,
	};
	wl_signal_emit_mutable(&toplevel->events.request_minimize, &event);
}

static void foreign_toplevel_handle_set_minimized(struct wl_client *client,
		struct wl_resource *resource) {
	toplevel_send_minimized_event(resource, true);
}

static void foreign_toplevel_handle_unset_minimized(struct wl_client *client,
		struct wl_resource *resource) {
	toplevel_send_minimized_event(resource, false);
}

static void toplevel_send_fullscreen_event(struct wl_resource *resource,
		bool state, struct wl_resource *output_resource) {
	struct wyo_foreign_toplevel_handle_v1 *toplevel =
		toplevel_handle_from_resource(resource);
	if (!toplevel) {
		return;
	}

	struct wyo_output *output = NULL;
	if (output_resource) {
		output = wyo_output_from_resource(output_resource);
	}
	struct wyo_foreign_toplevel_handle_v1_fullscreen_event event = {
		.toplevel = toplevel,
		.fullscreen = state,
		.output = output,
	};
	wl_signal_emit_mutable(&toplevel->events.request_fullscreen, &event);
}

static void foreign_toplevel_handle_set_fullscreen(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *output) {
	toplevel_send_fullscreen_event(resource, true, output);
}

static void foreign_toplevel_handle_unset_fullscreen(struct wl_client *client,
		struct wl_resource *resource) {
	toplevel_send_fullscreen_event(resource, false, NULL);
}

static void foreign_toplevel_handle_activate(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *seat) {
	struct wyo_foreign_toplevel_handle_v1 *toplevel =
		toplevel_handle_from_resource(resource);
	if (!toplevel) {
		return;
	}
	struct wyo_seat_client *seat_client = wyo_seat_client_from_resource(seat);
	if (!seat_client) {
		return;
	}

	struct wyo_foreign_toplevel_handle_v1_activated_event event = {
		.toplevel = toplevel,
		.seat = seat_client->seat,
	};
	wl_signal_emit_mutable(&toplevel->events.request_activate, &event);
}

static void foreign_toplevel_handle_close(struct wl_client *client,
		struct wl_resource *resource) {
	struct wyo_foreign_toplevel_handle_v1 *toplevel =
		toplevel_handle_from_resource(resource);
	if (!toplevel) {
		return;
	}
	wl_signal_emit_mutable(&toplevel->events.request_close, toplevel);
}

static void foreign_toplevel_handle_set_rectangle(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *surface,
		int32_t x, int32_t y, int32_t width, int32_t height) {
	struct wyo_foreign_toplevel_handle_v1 *toplevel =
		toplevel_handle_from_resource(resource);
	if (!toplevel) {
		return;
	}

	if (width < 0 || height < 0) {
		wl_resource_post_error(resource,
			ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_ERROR_INVALID_RECTANGLE,
			"invalid rectangle passed to set_rectangle: width/height < 0");
		return;
	}

	struct wyo_foreign_toplevel_handle_v1_set_rectangle_event event = {
		.toplevel = toplevel,
		.surface = wyo_surface_from_resource(surface),
		.x = x,
		.y = y,
		.width = width,
		.height = height,
	};
	wl_signal_emit_mutable(&toplevel->events.set_rectangle, &event);
}

static void foreign_toplevel_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zwlr_foreign_toplevel_handle_v1_interface toplevel_handle_impl = {
	.set_maximized = foreign_toplevel_handle_set_maximized,
	.unset_maximized = foreign_toplevel_handle_unset_maximized,
	.set_minimized = foreign_toplevel_handle_set_minimized,
	.unset_minimized = foreign_toplevel_handle_unset_minimized,
	.activate = foreign_toplevel_handle_activate,
	.close = foreign_toplevel_handle_close,
	.set_rectangle = foreign_toplevel_handle_set_rectangle,
	.destroy = foreign_toplevel_handle_destroy,
	.set_fullscreen = foreign_toplevel_handle_set_fullscreen,
	.unset_fullscreen = foreign_toplevel_handle_unset_fullscreen,
};

static void toplevel_idle_send_done(void *data) {
	struct wyo_foreign_toplevel_handle_v1 *toplevel = data;
	struct wl_resource *resource;
	wl_resource_for_each(resource, &toplevel->resources) {
		zwlr_foreign_toplevel_handle_v1_send_done(resource);
	}

	toplevel->idle_source = NULL;
}

static void toplevel_update_idle_source(
	struct wyo_foreign_toplevel_handle_v1 *toplevel) {
	if (toplevel->idle_source) {
		return;
	}

	toplevel->idle_source = wl_event_loop_add_idle(toplevel->manager->event_loop,
		toplevel_idle_send_done, toplevel);
}

void wyo_foreign_toplevel_handle_v1_set_title(
		struct wyo_foreign_toplevel_handle_v1 *toplevel, const char *title) {
	free(toplevel->title);
	toplevel->title = strdup(title);
	if (toplevel->title == NULL) {
		fprintf(stderr, "failed to allocate memory for toplevel title");
		return;
	}

	struct wl_resource *resource;
	wl_resource_for_each(resource, &toplevel->resources) {
		zwlr_foreign_toplevel_handle_v1_send_title(resource, title);
	}

	toplevel_update_idle_source(toplevel);
}

void wyo_foreign_toplevel_handle_v1_set_app_id(
		struct wyo_foreign_toplevel_handle_v1 *toplevel, const char *app_id) {
	free(toplevel->app_id);
	toplevel->app_id = strdup(app_id);
	if (toplevel->app_id == NULL) {
		fprintf(stderr, "failed to allocate memory for toplevel app_id");
		return;
	}

	struct wl_resource *resource;
	wl_resource_for_each(resource, &toplevel->resources) {
		zwlr_foreign_toplevel_handle_v1_send_app_id(resource, app_id);
	}

	toplevel_update_idle_source(toplevel);
}

static void send_output_to_resource(struct wl_resource *resource,
		struct wyo_output *output, bool enter) {
	struct wl_client *client = wl_resource_get_client(resource);
	struct wl_resource *output_resource;

	wl_resource_for_each(output_resource, &output->resources) {
		if (wl_resource_get_client(output_resource) == client) {
			if (enter) {
				zwlr_foreign_toplevel_handle_v1_send_output_enter(resource,
					output_resource);
			} else {
				zwlr_foreign_toplevel_handle_v1_send_output_leave(resource,
					output_resource);
			}
		}
	}
}

static void toplevel_send_output(struct wyo_foreign_toplevel_handle_v1 *toplevel,
		struct wyo_output *output, bool enter) {
	struct wl_resource *resource;
	wl_resource_for_each(resource, &toplevel->resources) {
		send_output_to_resource(resource, output, enter);
	}

	toplevel_update_idle_source(toplevel);
}

static void toplevel_handle_output_bind(struct wl_listener *listener,
		void *data) {
	struct wyo_foreign_toplevel_handle_v1_output *toplevel_output =
		wl_container_of(listener, toplevel_output, output_bind);
	struct wyo_output_event_bind *event = data;
	struct wl_client *client = wl_resource_get_client(event->resource);

	struct wl_resource *resource;
	wl_resource_for_each(resource, &toplevel_output->toplevel->resources) {
		if (wl_resource_get_client(resource) == client) {
			send_output_to_resource(resource, toplevel_output->output, true);
		}
	}

	toplevel_update_idle_source(toplevel_output->toplevel);
}

static void toplevel_output_destroy(
		struct wyo_foreign_toplevel_handle_v1_output *toplevel_output) {
	wl_list_remove(&toplevel_output->link);
	wl_list_remove(&toplevel_output->output_bind.link);
	wl_list_remove(&toplevel_output->output_destroy.link);
	free(toplevel_output);
}

static void toplevel_output_leave(
		struct wyo_foreign_toplevel_handle_v1_output *toplevel_output) {
	struct wyo_foreign_toplevel_handle_v1 *toplevel = toplevel_output->toplevel;
	struct wyo_output *output = toplevel_output->output;
	toplevel_send_output(toplevel, output, false);
	toplevel_output_destroy(toplevel_output);
}

static void toplevel_handle_output_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_foreign_toplevel_handle_v1_output *toplevel_output =
		wl_container_of(listener, toplevel_output, output_destroy);
	toplevel_output_leave(toplevel_output);
}

void wyo_foreign_toplevel_handle_v1_output_enter(
		struct wyo_foreign_toplevel_handle_v1 *toplevel,
		struct wyo_output *output) {
	struct wyo_foreign_toplevel_handle_v1_output *toplevel_output;
	wl_list_for_each(toplevel_output, &toplevel->outputs, link) {
		if (toplevel_output->output == output) {
			return; // we have already sent output_enter event
		}
	}

	toplevel_output = calloc(1, sizeof(*toplevel_output));
	if (!toplevel_output) {
		fprintf(stderr, "failed to allocate memory for toplevel output");
		return;
	}

	toplevel_output->output = output;
	toplevel_output->toplevel = toplevel;
	wl_list_insert(&toplevel->outputs, &toplevel_output->link);

	toplevel_output->output_bind.notify = toplevel_handle_output_bind;
	wl_signal_add(&output->events.bind, &toplevel_output->output_bind);

	toplevel_output->output_destroy.notify = toplevel_handle_output_destroy;
	wl_signal_add(&output->events.destroy, &toplevel_output->output_destroy);

	toplevel_send_output(toplevel, output, true);
}

void wyo_foreign_toplevel_handle_v1_output_leave(
		struct wyo_foreign_toplevel_handle_v1 *toplevel,
		struct wyo_output *output) {
	struct wyo_foreign_toplevel_handle_v1_output *toplevel_output_iterator;
	wl_list_for_each(toplevel_output_iterator, &toplevel->outputs, link) {
		if (toplevel_output_iterator->output == output) {
			toplevel_output_leave(toplevel_output_iterator);
			return;
		}
	}

	// XXX: log an error? crash?
}

static void fill_array_from_toplevel_state(struct wl_array *states,
		uint32_t data[], uint32_t state, uint32_t version) {
	size_t nstates = 0;
	if (state & WYO_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED) {
		data[nstates++] = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED;
	}
	if (state & WYO_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED) {
		data[nstates++] = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED;
	}
	if (state & WYO_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED) {
		data[nstates++] = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED;
	}
	if (version >= ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN_SINCE_VERSION
			&& (state & WYO_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN)) {
		data[nstates++] = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN;
	}
	assert(nstates <= FOREIGN_TOPLEVEL_HANDLE_V1_STATE_COUNT);

	*states = (struct wl_array){
		.data = data,
		.size = nstates * sizeof(data[0])
	};
}

static void toplevel_send_state(struct wyo_foreign_toplevel_handle_v1 *toplevel) {
	struct wl_array state_array;
	uint32_t states[FOREIGN_TOPLEVEL_HANDLE_V1_STATE_COUNT];

	struct wl_resource *resource;
	wl_resource_for_each(resource, &toplevel->resources) {
		fill_array_from_toplevel_state(&state_array, states,
			toplevel->state, wl_resource_get_version(resource));
		zwlr_foreign_toplevel_handle_v1_send_state(resource, &state_array);
	}
	toplevel_update_idle_source(toplevel);
}

static void set_state(struct wyo_foreign_toplevel_handle_v1 *toplevel,
		bool new_state_val, enum wyo_foreign_toplevel_handle_v1_state state) {
	if (new_state_val == !!(toplevel->state & state)) {
		return;
	}
	if (new_state_val) {
		toplevel->state |= state;
	} else {
		toplevel->state &= ~state;
	}
	toplevel_send_state(toplevel);
}

void wyo_foreign_toplevel_handle_v1_set_maximized(
		struct wyo_foreign_toplevel_handle_v1 *toplevel, bool maximized) {
	set_state(toplevel, maximized, WYO_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED);
}

void wyo_foreign_toplevel_handle_v1_set_minimized(
		struct wyo_foreign_toplevel_handle_v1 *toplevel, bool minimized) {
	set_state(toplevel, minimized, WYO_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED);
}

void wyo_foreign_toplevel_handle_v1_set_activated(
		struct wyo_foreign_toplevel_handle_v1 *toplevel, bool activated) {
	set_state(toplevel, activated, WYO_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED);
}

void wyo_foreign_toplevel_handle_v1_set_fullscreen(
		struct wyo_foreign_toplevel_handle_v1 * toplevel, bool fullscreen) {
	set_state(toplevel, fullscreen, WYO_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN);
}

static void toplevel_resource_send_parent(
		struct wl_resource *toplevel_resource,
		struct wyo_foreign_toplevel_handle_v1 *parent) {
	if (wl_resource_get_version(toplevel_resource) <
			ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_PARENT_SINCE_VERSION) {
		return;
	}
	struct wl_client *client = wl_resource_get_client(toplevel_resource);
	if (parent) {
		struct wl_resource *parent_resource;
		wl_resource_for_each(parent_resource, &parent->resources) {
			if (wl_resource_get_client(parent_resource) == client) {
				zwlr_foreign_toplevel_handle_v1_send_parent(
					toplevel_resource, parent_resource);
			}
		}
	} else {
		zwlr_foreign_toplevel_handle_v1_send_parent(toplevel_resource, NULL);
	}
}

void wyo_foreign_toplevel_handle_v1_set_parent(
		struct wyo_foreign_toplevel_handle_v1 *toplevel,
		struct wyo_foreign_toplevel_handle_v1 *parent) {
	if (parent == toplevel->parent) {
		/* only send parent event to the clients if there was a change */
		return;
	}
	struct wl_resource *toplevel_resource, *tmp;
	wl_resource_for_each_safe(toplevel_resource, tmp, &toplevel->resources) {
		toplevel_resource_send_parent(toplevel_resource, parent);
	}
	toplevel->parent = parent;
	toplevel_update_idle_source(toplevel);
}

void wyo_foreign_toplevel_handle_v1_destroy(
		struct wyo_foreign_toplevel_handle_v1 *toplevel) {
	if (!toplevel) {
		return;
	}

	wl_signal_emit_mutable(&toplevel->events.destroy, toplevel);

	assert(wl_list_empty(&toplevel->events.request_maximize.listener_list));
	assert(wl_list_empty(&toplevel->events.request_minimize.listener_list));
	assert(wl_list_empty(&toplevel->events.request_activate.listener_list));
	assert(wl_list_empty(&toplevel->events.request_fullscreen.listener_list));
	assert(wl_list_empty(&toplevel->events.request_close.listener_list));
	assert(wl_list_empty(&toplevel->events.set_rectangle.listener_list));
	assert(wl_list_empty(&toplevel->events.destroy.listener_list));

	struct wl_resource *resource, *tmp;
	wl_resource_for_each_safe(resource, tmp, &toplevel->resources) {
		zwlr_foreign_toplevel_handle_v1_send_closed(resource);
		wl_resource_set_user_data(resource, NULL);
		wl_list_remove(wl_resource_get_link(resource));
		wl_list_init(wl_resource_get_link(resource));
	}

	struct wyo_foreign_toplevel_handle_v1_output *toplevel_output, *tmp2;
	wl_list_for_each_safe(toplevel_output, tmp2, &toplevel->outputs, link) {
		toplevel_output_destroy(toplevel_output);
	}

	if (toplevel->idle_source) {
		wl_event_source_remove(toplevel->idle_source);
	}

	wl_list_remove(&toplevel->link);

	/* need to ensure no other toplevels hold a pointer to this one as
	 * a parent, so that a later call to foreign_toplevel_manager_bind()
	 * will not result in a segfault */
	struct wyo_foreign_toplevel_handle_v1 *tl, *tmp3;
	wl_list_for_each_safe(tl, tmp3, &toplevel->manager->toplevels, link) {
		if (tl->parent == toplevel) {
			/* Note: we send a parent signal to all clients in this case;
			 * the caller should first destroy the child handles if it
			 * wishes to avoid this behavior. */
			wyo_foreign_toplevel_handle_v1_set_parent(tl, NULL);
		}
	}

	free(toplevel->title);
	free(toplevel->app_id);
	free(toplevel);
}

static void foreign_toplevel_resource_destroy(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
}

static struct wl_resource *create_toplevel_resource_for_resource(
		struct wyo_foreign_toplevel_handle_v1 *toplevel,
		struct wl_resource *manager_resource) {
	struct wl_client *client = wl_resource_get_client(manager_resource);
	struct wl_resource *resource = wl_resource_create(client,
			&zwlr_foreign_toplevel_handle_v1_interface,
			wl_resource_get_version(manager_resource), 0);
	if (!resource) {
		wl_client_post_no_memory(client);
		return NULL;
	}

	wl_resource_set_implementation(resource, &toplevel_handle_impl, toplevel,
		foreign_toplevel_resource_destroy);

	wl_list_insert(&toplevel->resources, wl_resource_get_link(resource));
	zwlr_foreign_toplevel_manager_v1_send_toplevel(manager_resource, resource);
	return resource;
}

struct wyo_foreign_toplevel_handle_v1 *
wyo_foreign_toplevel_handle_v1_create(
		struct wyo_foreign_toplevel_manager_v1 *manager) {
	struct wyo_foreign_toplevel_handle_v1 *toplevel = calloc(1, sizeof(*toplevel));
	if (!toplevel) {
		return NULL;
	}

	wl_list_insert(manager->toplevels.prev, &toplevel->link);
	toplevel->manager = manager;

	wl_list_init(&toplevel->resources);
	wl_list_init(&toplevel->outputs);

	wl_signal_init(&toplevel->events.request_maximize);
	wl_signal_init(&toplevel->events.request_minimize);
	wl_signal_init(&toplevel->events.request_activate);
	wl_signal_init(&toplevel->events.request_fullscreen);
	wl_signal_init(&toplevel->events.request_close);
	wl_signal_init(&toplevel->events.set_rectangle);
	wl_signal_init(&toplevel->events.destroy);

	struct wl_resource *manager_resource, *tmp;
	wl_resource_for_each_safe(manager_resource, tmp, &manager->resources) {
		create_toplevel_resource_for_resource(toplevel, manager_resource);
	}

	return toplevel;
}

static const struct zwlr_foreign_toplevel_manager_v1_interface
	foreign_toplevel_manager_impl;

static void foreign_toplevel_manager_handle_stop(struct wl_client *client,
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwlr_foreign_toplevel_manager_v1_interface,
		&foreign_toplevel_manager_impl));

	zwlr_foreign_toplevel_manager_v1_send_finished(resource);
	wl_resource_destroy(resource);
}

static const struct zwlr_foreign_toplevel_manager_v1_interface
		foreign_toplevel_manager_impl = {
	.stop = foreign_toplevel_manager_handle_stop
};

static void foreign_toplevel_manager_resource_destroy(
		struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
}

static void toplevel_send_details_to_toplevel_resource(
		struct wyo_foreign_toplevel_handle_v1 *toplevel,
		struct wl_resource *resource) {
	if (toplevel->title) {
		zwlr_foreign_toplevel_handle_v1_send_title(resource, toplevel->title);
	}
	if (toplevel->app_id) {
		zwlr_foreign_toplevel_handle_v1_send_app_id(resource, toplevel->app_id);
	}

	struct wyo_foreign_toplevel_handle_v1_output *output;
	wl_list_for_each(output, &toplevel->outputs, link) {
		send_output_to_resource(resource, output->output, true);
	}

	struct wl_array state_array;
	uint32_t states[FOREIGN_TOPLEVEL_HANDLE_V1_STATE_COUNT];
	fill_array_from_toplevel_state(&state_array, states,
		toplevel->state, wl_resource_get_version(resource));
	zwlr_foreign_toplevel_handle_v1_send_state(resource, &state_array);

	toplevel_resource_send_parent(resource, toplevel->parent);

	zwlr_foreign_toplevel_handle_v1_send_done(resource);
}

static void foreign_toplevel_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wyo_foreign_toplevel_manager_v1 *manager = data;
	struct wl_resource *resource = wl_resource_create(client,
			&zwlr_foreign_toplevel_manager_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &foreign_toplevel_manager_impl,
			manager, foreign_toplevel_manager_resource_destroy);

	wl_list_insert(&manager->resources, wl_resource_get_link(resource));

	struct wyo_foreign_toplevel_handle_v1 *toplevel, *tmp;
	/* First loop: create a handle for all toplevels for all clients.
	 * Separation into two loops avoid the case where a child handle
	 * is created before a parent handle, so the parent relationship
	 * could not be sent to a client. */
	wl_list_for_each_safe(toplevel, tmp, &manager->toplevels, link) {
		create_toplevel_resource_for_resource(toplevel, resource);
	}
	/* Second loop: send details about each toplevel. */
	wl_list_for_each_safe(toplevel, tmp, &manager->toplevels, link) {
		struct wl_resource *toplevel_resource;
		wl_resource_for_each(toplevel_resource, &toplevel->resources) {
			if (wl_resource_get_client(toplevel_resource) == client) {
				toplevel_send_details_to_toplevel_resource(toplevel,
					toplevel_resource);
			}
		}
	}
}

static void ftl_handle_display_destroy(struct wl_listener *listener, void *data) {
	struct wyo_foreign_toplevel_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	wl_signal_emit_mutable(&manager->events.destroy, manager);

	assert(wl_list_empty(&manager->events.destroy.listener_list));

	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

struct wyo_foreign_toplevel_manager_v1 *wyo_foreign_toplevel_manager_v1_create(
		struct wl_display *display) {
	struct wyo_foreign_toplevel_manager_v1 *manager = calloc(1, sizeof(*manager));
	if (!manager) {
		return NULL;
	}

	manager->event_loop = wl_display_get_event_loop(display);
	manager->global = wl_global_create(display,
			&zwlr_foreign_toplevel_manager_v1_interface,
			FOREIGN_TOPLEVEL_MANAGEMENT_V1_VERSION, manager,
			foreign_toplevel_manager_bind);
	if (!manager->global) {
		free(manager);
		return NULL;
	}

	wl_signal_init(&manager->events.destroy);

	wl_list_init(&manager->resources);
	wl_list_init(&manager->toplevels);

	manager->display_destroy.notify = ftl_handle_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

/*
 * ext-foreign-toplevel-list-v1, ported in-tree from wlroots 0.20.2 (MIT).
 * Read-only toplevel list for panels/taskbars: title, app_id and a
 * stable identifier per toplevel, no action requests.
 */

#define EXT_FOREIGN_TOPLEVEL_LIST_V1_VERSION 1

static const struct ext_foreign_toplevel_handle_v1_interface extlist_handle_impl;

struct wlr_ext_foreign_toplevel_handle_v1 *wlr_ext_foreign_toplevel_handle_v1_from_resource(
		struct wl_resource *resource) {
	if (!wl_resource_instance_of(resource,
			&ext_foreign_toplevel_handle_v1_interface,
			&extlist_handle_impl)) {
		return NULL;
	}
	return wl_resource_get_user_data(resource);
}

static void extlist_handle_resource_destroy(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
}

static void extlist_manager_resource_destroy(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
}

static void extlist_handle_send_state(
		struct wlr_ext_foreign_toplevel_handle_v1 *handle,
		struct wl_resource *resource) {
	if (handle->identifier) {
		ext_foreign_toplevel_handle_v1_send_identifier(resource, handle->identifier);
	}
	if (handle->title) {
		ext_foreign_toplevel_handle_v1_send_title(resource, handle->title);
	}
	if (handle->app_id) {
		ext_foreign_toplevel_handle_v1_send_app_id(resource, handle->app_id);
	}
	ext_foreign_toplevel_handle_v1_send_done(resource);
}

static struct wl_resource *extlist_create_handle_resource(
		struct wlr_ext_foreign_toplevel_handle_v1 *handle,
		struct wl_resource *manager_resource) {
	struct wl_client *client = wl_resource_get_client(manager_resource);
	struct wl_resource *resource = wl_resource_create(client,
			&ext_foreign_toplevel_handle_v1_interface,
			wl_resource_get_version(manager_resource), 0);
	if (!resource) {
		wl_client_post_no_memory(client);
		return NULL;
	}
	wl_resource_set_implementation(resource, &extlist_handle_impl, handle,
		extlist_handle_resource_destroy);
	wl_list_insert(&handle->resources, wl_resource_get_link(resource));
	ext_foreign_toplevel_list_v1_send_toplevel(manager_resource, resource);
	return resource;
}

static void extlist_manager_handle_stop(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	ext_foreign_toplevel_list_v1_send_finished(resource);
	wl_resource_destroy(resource);
}

static void extlist_manager_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_foreign_toplevel_list_v1_interface extlist_manager_impl = {
	.stop = extlist_manager_handle_stop,
	.destroy = extlist_manager_handle_destroy,
};

static void extlist_handle_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_foreign_toplevel_handle_v1_interface extlist_handle_impl = {
	.destroy = extlist_handle_handle_destroy,
};

static void extlist_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_ext_foreign_toplevel_list_v1 *list = data;
	struct wl_resource *resource = wl_resource_create(client,
			&ext_foreign_toplevel_list_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &extlist_manager_impl, list,
		extlist_manager_resource_destroy);
	wl_list_insert(&list->resources, wl_resource_get_link(resource));

	struct wlr_ext_foreign_toplevel_handle_v1 *handle;
	wl_list_for_each(handle, &list->toplevels, link) {
		struct wl_resource *handle_resource =
			extlist_create_handle_resource(handle, resource);
		if (handle_resource) {
			extlist_handle_send_state(handle, handle_resource);
		}
	}
}

static void extlist_handle_display_destroy(struct wl_listener *listener, void *data) {
	struct wlr_ext_foreign_toplevel_list_v1 *list =
		wl_container_of(listener, list, display_destroy);
	(void)data;
	wl_signal_emit_mutable(&list->events.destroy, list);
	wl_list_remove(&list->display_destroy.link);
	wl_global_destroy(list->global);
	free(list);
}

struct wlr_ext_foreign_toplevel_list_v1 *wlr_ext_foreign_toplevel_list_v1_create(
		struct wl_display *display, uint32_t version) {
	if (version > EXT_FOREIGN_TOPLEVEL_LIST_V1_VERSION) {
		version = EXT_FOREIGN_TOPLEVEL_LIST_V1_VERSION;
	}
	struct wlr_ext_foreign_toplevel_list_v1 *list = calloc(1, sizeof(*list));
	if (!list) {
		return NULL;
	}
	list->global = wl_global_create(display,
			&ext_foreign_toplevel_list_v1_interface, version, list,
			extlist_manager_bind);
	if (!list->global) {
		free(list);
		return NULL;
	}
	wl_signal_init(&list->events.destroy);
	wl_list_init(&list->resources);
	wl_list_init(&list->toplevels);
	list->display_destroy.notify = extlist_handle_display_destroy;
	wl_display_add_destroy_listener(display, &list->display_destroy);
	return list;
}

struct wlr_ext_foreign_toplevel_handle_v1 *wlr_ext_foreign_toplevel_handle_v1_create(
		struct wlr_ext_foreign_toplevel_list_v1 *list,
		const struct wlr_ext_foreign_toplevel_handle_v1_state *state) {
	struct wlr_ext_foreign_toplevel_handle_v1 *handle = calloc(1, sizeof(*handle));
	if (!handle) {
		return NULL;
	}
	handle->list = list;
	wl_list_init(&handle->resources);
	wl_signal_init(&handle->events.destroy);
	wl_list_insert(&list->toplevels, &handle->link);

	/* New handle resources for every bound manager, then state. */
	struct wl_resource *resource;
	wl_resource_for_each(resource, &list->resources) {
		struct wl_resource *handle_resource =
			extlist_create_handle_resource(handle, resource);
		if (handle_resource) {
			extlist_handle_send_state(handle, handle_resource);
		}
	}
	if (state) {
		struct wlr_ext_foreign_toplevel_handle_v1_state update = {0};
		update.title = state->title;
		update.app_id = state->app_id;
		wlr_ext_foreign_toplevel_handle_v1_update_state(handle, &update);
	}
	return handle;
}

void wlr_ext_foreign_toplevel_handle_v1_update_state(
		struct wlr_ext_foreign_toplevel_handle_v1 *handle,
		const struct wlr_ext_foreign_toplevel_handle_v1_state *state) {
	bool changed = false;
	if (state->title && (!handle->title || strcmp(handle->title, state->title) != 0)) {
		char *copy = strdup(state->title);
		if (copy) {
			free(handle->title);
			handle->title = copy;
			struct wl_resource *resource;
			wl_resource_for_each(resource, &handle->resources) {
				ext_foreign_toplevel_handle_v1_send_title(resource, handle->title);
			}
			changed = true;
		}
	}
	if (state->app_id && (!handle->app_id || strcmp(handle->app_id, state->app_id) != 0)) {
		char *copy = strdup(state->app_id);
		if (copy) {
			free(handle->app_id);
			handle->app_id = copy;
			struct wl_resource *resource;
			wl_resource_for_each(resource, &handle->resources) {
				ext_foreign_toplevel_handle_v1_send_app_id(resource, handle->app_id);
			}
			changed = true;
		}
	}
	if (changed) {
		struct wl_resource *resource;
		wl_resource_for_each(resource, &handle->resources) {
			ext_foreign_toplevel_handle_v1_send_done(resource);
		}
	}
}

/* wyoWM addition: identifier is set by the compositor after create,
 * so broadcast it (plus done) to live resources here. */
static void wlr_ext_foreign_toplevel_handle_v1_set_identifier(
		struct wlr_ext_foreign_toplevel_handle_v1 *handle,
		const char *identifier) {
	char *copy = identifier ? strdup(identifier) : NULL;
	if (identifier && !copy) {
		return;
	}
	free(handle->identifier);
	handle->identifier = copy;
	struct wl_resource *resource;
	wl_resource_for_each(resource, &handle->resources) {
		if (handle->identifier) {
			ext_foreign_toplevel_handle_v1_send_identifier(resource, handle->identifier);
		}
		ext_foreign_toplevel_handle_v1_send_done(resource);
	}
}

void wlr_ext_foreign_toplevel_handle_v1_destroy(
		struct wlr_ext_foreign_toplevel_handle_v1 *handle) {
	if (!handle) {
		return;
	}
	struct wl_resource *resource, *tmp;
	wl_resource_for_each_safe(resource, tmp, &handle->resources) {
		ext_foreign_toplevel_handle_v1_send_closed(resource);
		wl_resource_destroy(resource);
	}
	wl_signal_emit_mutable(&handle->events.destroy, handle);
	wl_list_remove(&handle->link);
	free(handle->identifier);
	free(handle->title);
	free(handle->app_id);
	free(handle);
}

#pragma GCC diagnostic pop

/* Fractional scale, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define FRACTIONAL_SCALE_VERSION 1

struct wyo_fractional_scale_v1 {
	struct wl_resource *resource;
	struct wlr_addon addon;

	// Used for dummy objects to store scale
	double scale;
};

static const struct wp_fractional_scale_v1_interface fractional_scale_interface;

static struct wyo_fractional_scale_v1 *fractional_scale_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&wp_fractional_scale_v1_interface, &fractional_scale_interface));
	return wl_resource_get_user_data(resource);
}

static const struct wp_fractional_scale_manager_v1_interface scale_manager_interface;

static void fractional_scale_destroy(struct wyo_fractional_scale_v1 *info) {
	if (info == NULL) {
		return;
	}

	// If this is a dummy object then we do not have a wl_resource
	if (info->resource != NULL) {
		wl_resource_set_user_data(info->resource, NULL);
	}
	wyo_addon_finish(&info->addon);
	free(info);
}

static void fractional_scale_handle_resource_destroy(struct wl_resource *resource) {
	struct wyo_fractional_scale_v1 *info = fractional_scale_from_resource(resource);
	fractional_scale_destroy(info);
}

static void fractional_scale_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wp_fractional_scale_v1_interface fractional_scale_interface = {
	.destroy = fractional_scale_handle_destroy,
};

static void fractional_scale_addon_destroy(struct wlr_addon *addon) {
	struct wyo_fractional_scale_v1 *info = wl_container_of(addon, info, addon);
	fractional_scale_destroy(info);
}

static const struct wlr_addon_interface fractional_scale_addon_impl = {
	.name = "wyo_fractional_scale_v1",
	.destroy = fractional_scale_addon_destroy,
};

static uint32_t double_to_v120(double d) {
	return round(d * 120);
}

void wyo_fractional_scale_v1_notify_scale(struct wyo_surface *surface, double scale) {
	struct wlr_addon *addon = wyo_addon_find(&surface->addons,
		NULL, &fractional_scale_addon_impl);

	if (addon == NULL) {
		// Create a dummy object to store the scale
		struct wyo_fractional_scale_v1 *info = calloc(1, sizeof(*info));
		if (info == NULL) {
			return;
		}

		wyo_addon_init(&info->addon, &surface->addons, NULL, &fractional_scale_addon_impl);
		info->scale = scale;
		return;
	}

	struct wyo_fractional_scale_v1 *info = wl_container_of(addon, info, addon);
	if (info->scale == scale) {
		return;
	}

	info->scale = scale;

	if (!info->resource) {
		// Update existing dummy object
		return;
	}

	wp_fractional_scale_v1_send_preferred_scale(info->resource, double_to_v120(scale));
}

static void handle_get_fractional_scale(struct wl_client *client,
		struct wl_resource *mgr_resource, uint32_t id,
		struct wl_resource *surface_resource) {
	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);
	struct wyo_fractional_scale_v1 *info = NULL;

	// If no fractional_scale object had been created but scale had been set, then
	// there will be a dummy object for us to fill out with a resource. Check if
	// that's the case.
	struct wlr_addon *addon = wyo_addon_find(&surface->addons, NULL, &fractional_scale_addon_impl);

	if (addon != NULL) {
		info = wl_container_of(addon, info, addon);
		if (info->resource != NULL) {
			wl_resource_post_error(mgr_resource,
				WP_FRACTIONAL_SCALE_MANAGER_V1_ERROR_FRACTIONAL_SCALE_EXISTS,
				"a surface scale object for that surface already exists");
			return;
		}
	}

	if (info == NULL) {
		info = calloc(1, sizeof(*info));
		if (info == NULL) {
			wl_client_post_no_memory(client);
			return;
		}

		wyo_addon_init(&info->addon, &surface->addons, NULL, &fractional_scale_addon_impl);
	}

	uint32_t version = wl_resource_get_version(mgr_resource);
	info->resource = wl_resource_create(client, &wp_fractional_scale_v1_interface, version, id);
	if (info->resource == NULL) {
		wl_client_post_no_memory(client);
		fractional_scale_destroy(info);
		return;
	}
	wl_resource_set_implementation(info->resource,
		&fractional_scale_interface, info,
		fractional_scale_handle_resource_destroy);

	if (info->scale != 0) {
		wp_fractional_scale_v1_send_preferred_scale(info->resource, double_to_v120(info->scale));
	}
}

static void fractional_scale_manager_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wp_fractional_scale_manager_v1_interface scale_manager_interface = {
	.destroy = fractional_scale_manager_handle_destroy,
	.get_fractional_scale = handle_get_fractional_scale,
};

static void fractional_scale_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wyo_fractional_scale_manager_v1 *mgr = data;

	struct wl_resource *resource = wl_resource_create(client,
		&wp_fractional_scale_manager_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &scale_manager_interface, mgr, NULL);
}

static void fs_handle_display_destroy(struct wl_listener *listener, void *data) {
	struct wyo_fractional_scale_manager_v1 *mgr =
		wl_container_of(listener, mgr, display_destroy);
	wl_signal_emit_mutable(&mgr->events.destroy, NULL);
	assert(wl_list_empty(&mgr->events.destroy.listener_list));
	wl_list_remove(&mgr->display_destroy.link);
	free(mgr);
}

struct wyo_fractional_scale_manager_v1 *wyo_fractional_scale_manager_v1_create(
		struct wl_display *display, uint32_t version) {
	assert(version <= FRACTIONAL_SCALE_VERSION);

	struct wyo_fractional_scale_manager_v1 *mgr = calloc(1, sizeof(*mgr));
	if (mgr == NULL) {
		return NULL;
	}

	mgr->global = wl_global_create(display,
		&wp_fractional_scale_manager_v1_interface,
		version, mgr, fractional_scale_manager_bind);
	if (mgr->global == NULL) {
		free(mgr);
		return NULL;
	}

	mgr->display_destroy.notify = fs_handle_display_destroy;
	wl_display_add_destroy_listener(display, &mgr->display_destroy);

	wl_signal_init(&mgr->events.destroy);

	return mgr;
}


#pragma GCC diagnostic pop

/* xdg-toplevel-icon, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define MANAGER_VERSION 1

static const struct xdg_toplevel_icon_v1_interface icon_impl;

static struct wyo_xdg_toplevel_icon_v1 *icon_from_resource(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &xdg_toplevel_icon_v1_interface, &icon_impl));
	return wl_resource_get_user_data(resource);
}

static void icon_destroy(struct wyo_xdg_toplevel_icon_v1 *icon) {
	struct wyo_xdg_toplevel_icon_v1_buffer *icon_buffer, *tmp;
	wl_list_for_each_safe(icon_buffer, tmp, &icon->buffers, link) {
		wyo_buffer_unlock(icon_buffer->buffer);
		wl_list_remove(&icon_buffer->link);
		free(icon_buffer);
	}

	free(icon->name);
	free(icon);
}

static void icon_handle_destroy(struct wl_client *client, struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void icon_handle_set_name(struct wl_client *client, struct wl_resource *resource,
		const char *name) {
	struct wyo_xdg_toplevel_icon_v1 *icon = icon_from_resource(resource);
	if (icon->immutable) {
		wl_resource_post_error(resource, XDG_TOPLEVEL_ICON_V1_ERROR_IMMUTABLE,
			"the icon has already been assigned to a toplevel and must not be changed");
		return;
	}

	char *dup = strdup(name);
	if (dup == NULL) {
		wl_resource_post_no_memory(resource);
		return;
	}

	free(icon->name);
	icon->name = dup;
}

static void icon_handle_add_buffer(struct wl_client *client, struct wl_resource *resource,
		struct wl_resource *buffer_resource, int32_t scale) {
	struct wyo_xdg_toplevel_icon_v1 *icon = icon_from_resource(resource);
	if (icon->immutable) {
		wl_resource_post_error(resource, XDG_TOPLEVEL_ICON_V1_ERROR_IMMUTABLE,
			"the icon has already been assigned to a toplevel and must not be changed");
		return;
	}

	struct wlr_buffer *buffer = wyo_buffer_try_from_resource(buffer_resource);

	const char *bad_buffer_msg = NULL;

	struct wlr_shm_attributes shm_attribs;
	if (!wyo_buffer_get_shm(buffer, &shm_attribs)) {
		bad_buffer_msg = "not backed by wl_shm";
	} else if (buffer->width != buffer->height) {
		bad_buffer_msg = "not square";
	}

	if (bad_buffer_msg != NULL) {
		wl_resource_post_error(resource, XDG_TOPLEVEL_ICON_V1_ERROR_INVALID_BUFFER,
			"the provided buffer does not satisfy requirements: %s", bad_buffer_msg);
		wyo_buffer_unlock(buffer);
		return;
	}

	struct wyo_xdg_toplevel_icon_v1_buffer *icon_buffer;
	wl_list_for_each(icon_buffer, &icon->buffers, link) {
		if (icon_buffer->buffer->width == buffer->width && icon_buffer->scale == scale) {
			wyo_buffer_unlock(icon_buffer->buffer);
			icon_buffer->buffer = buffer;
			return;
		}
	}

	icon_buffer = calloc(1, sizeof(*icon_buffer));
	if (icon_buffer == NULL) {
		wl_resource_post_no_memory(resource);
	}

	icon_buffer->buffer = buffer;
	icon_buffer->scale = scale;

	wl_list_insert(&icon->buffers, &icon_buffer->link);
}

static const struct xdg_toplevel_icon_v1_interface icon_impl = {
	.destroy = icon_handle_destroy,
	.set_name = icon_handle_set_name,
	.add_buffer = icon_handle_add_buffer,
};

static void icon_handle_resource_destroy(struct wl_resource *resource) {
	wyo_xdg_toplevel_icon_v1_unref(icon_from_resource(resource));
}

struct wyo_xdg_toplevel_icon_v1 *wyo_xdg_toplevel_icon_v1_ref(
		struct wyo_xdg_toplevel_icon_v1 *icon) {
	++icon->n_refs;
	return icon;
}

void wyo_xdg_toplevel_icon_v1_unref(struct wyo_xdg_toplevel_icon_v1 *icon) {
	if (icon == NULL) {
		return;
	}

	assert(icon->n_refs > 0);
	--icon->n_refs;
	if (icon->n_refs == 0) {
		icon_destroy(icon);
	};
}

static const struct xdg_toplevel_icon_manager_v1_interface manager_impl;

static struct wyo_xdg_toplevel_icon_manager_v1 *manager_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &xdg_toplevel_icon_manager_v1_interface,
		&manager_impl));
	return wl_resource_get_user_data(resource);
}

static void manager_handle_destroy(struct wl_client *client, struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void manager_handle_create_icon(struct wl_client *client, struct wl_resource *resource,
		uint32_t id) {
	struct wyo_xdg_toplevel_icon_v1 *icon = calloc(1, sizeof(*icon));
	if (icon == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	struct wl_resource *icon_resource = wl_resource_create(client,
		&xdg_toplevel_icon_v1_interface, wl_resource_get_version(resource), id);
	if (icon_resource == NULL) {
		wl_client_post_no_memory(client);
		free(icon);
		return;
	}

	wl_list_init(&icon->buffers);
	icon->n_refs = 1;

	wl_resource_set_implementation(icon_resource, &icon_impl, icon, icon_handle_resource_destroy);
}

static void manager_handle_set_icon(struct wl_client *client, struct wl_resource *resource,
		struct wl_resource *toplevel_resource, struct wl_resource *icon_resource) {
	struct wyo_xdg_toplevel_icon_manager_v1 *manager = manager_from_resource(resource);
	struct wyo_xdg_toplevel *toplevel = wyo_xdg_toplevel_from_resource(toplevel_resource);

	struct wyo_xdg_toplevel_icon_v1 *icon = NULL;
	if (icon_resource != NULL) {
		icon = icon_from_resource(icon_resource);
		icon->immutable = true;

		if (icon->name == NULL && wl_list_empty(&icon->buffers)) {
			// Same as supplying null icon
			icon = NULL;
		}
	}

	struct wyo_xdg_toplevel_icon_manager_v1_set_icon_event event = {
		.toplevel = toplevel,
		.icon = icon,
	};

	wl_signal_emit_mutable(&manager->events.set_icon, &event);
}

static const struct xdg_toplevel_icon_manager_v1_interface manager_impl = {
	.destroy = manager_handle_destroy,
	.create_icon = manager_handle_create_icon,
	.set_icon = manager_handle_set_icon,
};

static void manager_send_sizes(struct wyo_xdg_toplevel_icon_manager_v1 *manager,
		struct wl_resource *resource) {
	for (size_t i = 0; i < manager->n_sizes; i++) {
		xdg_toplevel_icon_manager_v1_send_icon_size(resource, manager->sizes[i]);
	}
	xdg_toplevel_icon_manager_v1_send_done(resource);
}

static void manager_handle_resource_destroy(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
}

static void manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
	struct wyo_xdg_toplevel_icon_manager_v1 *manager = data;

	struct wl_resource *resource = wl_resource_create(client,
		&xdg_toplevel_icon_manager_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &manager_impl, manager, manager_handle_resource_destroy);

	wl_list_insert(&manager->resources, wl_resource_get_link(resource));

	manager_send_sizes(manager, resource);
}

static void manager_handle_display_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xdg_toplevel_icon_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);

	wl_signal_emit_mutable(&manager->events.destroy, NULL);

	assert(wl_list_empty(&manager->events.set_icon.listener_list));
	assert(wl_list_empty(&manager->events.destroy.listener_list));

	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);

	wl_list_remove(&manager->resources);

	free(manager->sizes);
	free(manager);
}

void wyo_xdg_toplevel_icon_manager_v1_set_sizes(struct wyo_xdg_toplevel_icon_manager_v1 *manager,
		int *sizes, size_t n_sizes) {
	if (n_sizes != manager->n_sizes) {
		int *dup_sizes = NULL;
		if (n_sizes > 0) {
			dup_sizes = calloc(n_sizes, sizeof(*dup_sizes));
			if (dup_sizes == NULL) {
				fprintf(stderr, "Allocation failed");
				return;
			}
		}

		free(manager->sizes);
		manager->sizes = dup_sizes;
		manager->n_sizes = n_sizes;
	}

	for (size_t i = 0; i < n_sizes; i++) {
		manager->sizes[i] = sizes[i];
	}

	struct wl_resource *resource;
	wl_resource_for_each(resource, &manager->resources) {
		manager_send_sizes(manager, resource);
	}
}

struct wyo_xdg_toplevel_icon_manager_v1 *wyo_xdg_toplevel_icon_manager_v1_create(
			struct wl_display *display, uint32_t version) {
	assert(version <= MANAGER_VERSION);

	struct wyo_xdg_toplevel_icon_manager_v1 *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		return NULL;
	}

	manager->global = wl_global_create(display, &xdg_toplevel_icon_manager_v1_interface,
		version, manager, manager_bind);
	if (manager->global == NULL) {
		free(manager);
		return NULL;
	}

	wl_signal_init(&manager->events.set_icon);
	wl_signal_init(&manager->events.destroy);

	wl_list_init(&manager->resources);

	manager->display_destroy.notify = manager_handle_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

#pragma GCC diagnostic pop
