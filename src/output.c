#include "output.h"
#include <wlr/types/wlr_output_power_management_v1.h>
#include <wlr/types/wlr_content_type_v1.h>
#include "content-type-v1-protocol.h"
#include "wlr-output-power-management-unstable-v1-protocol.h"
#include "server.h"
#include "view.h"
#include "wallpaper.h"
#include <assert.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <wlr/util/box.h>
#include <wlr/render/swapchain.h>
#include <drm_fourcc.h>
#include <limits.h>
#include <float.h>
#include <xf86drm.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_tablet_tool.h>
#include <wlr/types/wlr_touch.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include "render.h"
#include "listener.h"
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/util/log.h>
#include "wlr-screencopy-unstable-v1-protocol.h"
#include "ext-image-capture-source-v1-protocol.h"
#include "ext-image-copy-capture-v1-protocol.h"

/* Bridges to wlroots renderer-private helpers (removed when the renderer is ported in-tree). */
const struct wlr_drm_format_set *wyo_renderer_get_render_formats(struct wlr_renderer *renderer);
void wyo_drm_format_init(struct wlr_drm_format *fmt, uint32_t format);
bool wyo_drm_format_has(const struct wlr_drm_format *fmt, uint64_t modifier);
bool wyo_drm_format_add(struct wlr_drm_format *fmt, uint64_t modifier);
bool wyo_drm_format_copy(struct wlr_drm_format *dst, const struct wlr_drm_format *src);
bool wyo_drm_format_intersect(struct wlr_drm_format *dst, const struct wlr_drm_format *a, const struct wlr_drm_format *b);


static void handle_frame(struct wl_listener *listener, void *data) {
    Output *output = wl_container_of(listener, output, frame);
    (void)data;
    Server *server = output->server;
    if (server->shutting_down || !output->scene_output) return;
    int64_t now = animation_now_ms();
    bool active = false;
    View *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->output == output || view->closing_output == output) {
            if (view_frame_update(view, now)) {
                active = true;
            }
        }
    }
    if (output->wallpaper_fade_anim.active) {
        animation_update(&output->wallpaper_fade_anim, now);
        if (output->wallpaper_fade) {
            float fade_opacity = (float)output->wallpaper_fade_anim.current;
            if (fade_opacity < 0.0f) fade_opacity = 0.0f;
            if (fade_opacity > 1.0f) fade_opacity = 1.0f;
            wyo_scene_buffer_set_opacity(output->wallpaper_fade, fade_opacity);
        }
        if (animation_finished(&output->wallpaper_fade_anim)) {
            if (output->wallpaper_fade) {
                wyo_scene_node_destroy(&output->wallpaper_fade->node);
                output->wallpaper_fade = NULL;
            }
        }
        active = true;
    }
    if (output_try_direct_scanout(output)) {
        return;
    }
    if (active) {
        wyo_output_schedule_frame(output->wyo_output);
    }
    if (output_has_fullscreen_view(output)) {
        struct timespec ft_start;
        bool ft_active = wyo_scene_output_needs_frame(output->scene_output);
        if (ft_active) render_frame_timing_begin(&ft_start);
        wyo_scene_output_commit(output->scene_output, NULL);
        if (ft_active) render_frame_timing_end(&ft_start);
        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        wyo_scene_output_send_frame_done(output->scene_output, &now_ts);
    } else {
        output_render_custom(output);
    }
}

static void handle_destroy(struct wl_listener *listener, void *data) {
    Output *output = wl_container_of(listener, output, destroy);
    (void)data;
    output_destroy(output);
}

void output_update_geometry(Output *output) {
    Server *server = output->server;
    struct wlr_box box = {0};
    wyo_output_layout_get_box(server->output_layout, output->wyo_output, &box);
    if (box.width > 0 && box.height > 0) {
        output->x = box.x;
        output->y = box.y;
        output->width = box.width;
        output->height = box.height;
    } else {
        output->x = 0;
        output->y = 0;
        output->width = output->wyo_output->width;
        output->height = output->wyo_output->height;
    }
}

Output *output_at(Server *server, double lx, double ly) {
    if (!server || !server->output_layout) return NULL;
    struct wyo_output *wyo_output = wyo_output_layout_output_at(server->output_layout, lx, ly);
    if (!wyo_output) return NULL;
    Output *output;
    wl_list_for_each(output, &server->outputs, link) {
        if (output->wyo_output == wyo_output) {
            return output;
        }
    }
    return NULL;
}

Output *output_find_by_name(Server *server, const char *name) {
    if (!server || !name || !*name) return NULL;
    Output *output;
    wl_list_for_each(output, &server->outputs, link) {
        if (output->wyo_output && output->wyo_output->name[0]) {
            if (strcmp(output->wyo_output->name, name) == 0) {
                return output;
            }
        }
    }
    return NULL;
}

static bool output_try_state(struct wyo_output *wyo_output, struct wyo_output_mode *mode) {
    struct wyo_output_state state;
    wyo_output_state_init(&state);
    wyo_output_state_set_enabled(&state, true);
    if (mode) {
        wyo_output_state_set_mode(&state, mode);
    }
    bool ok = wyo_output_commit_state(wyo_output, &state);
    wyo_output_state_finish(&state);
    return ok;
}

static bool output_commit_enabled(struct wyo_output *wyo_output) {
    struct wyo_output_mode *preferred = wyo_output_preferred_mode(wyo_output);
    if (preferred && output_try_state(wyo_output, preferred)) {
        return true;
    }
    if (wyo_output->current_mode && output_try_state(wyo_output, wyo_output->current_mode)) {
        return true;
    }
    struct wyo_output_mode *mode;
    wl_list_for_each(mode, &wyo_output->modes, link) {
        if (mode == preferred || mode == wyo_output->current_mode) {
            continue;
        }
        if (output_try_state(wyo_output, mode)) {
            return true;
        }
    }
    return output_try_state(wyo_output, NULL);
}

Output *output_create(Server *server, struct wyo_output *wyo_output) {
    Output *output = calloc(1, sizeof(Output));
    if (!output) return NULL;
    output->server = server;
    output->wyo_output = wyo_output;
    wyo_output_init_render(wyo_output, server->allocator, server->renderer);

    bool rule_enabled = true;
    struct wyo_output_mode *rule_mode = NULL;
    bool rule_has_position = false;
    int rule_x = 0;
    int rule_y = 0;

    for (int i = 0; i < server->config.output_rule_count; i++) {
        const ConfigOutputRule *rule = &server->config.output_rules[i];
        if (strcmp(rule->name, wyo_output->name) == 0) {
            rule_enabled = rule->enabled;
            if (rule->enabled && !rule->use_preferred) {
                struct wyo_output_mode *mode;
                wl_list_for_each(mode, &wyo_output->modes, link) {
                    if (mode->width == rule->mode_width &&
                        mode->height == rule->mode_height) {
                        if (rule->mode_refresh == 0 ||
                            mode->refresh == rule->mode_refresh) {
                            rule_mode = mode;
                            break;
                        }
                    }
                }
            }
            rule_has_position = true;
            rule_x = rule->x;
            rule_y = rule->y;
            break;
        }
    }

    if (!rule_enabled) {
        struct wyo_output_state state;
        wyo_output_state_init(&state);
        wyo_output_state_set_enabled(&state, false);
        wyo_output_commit_state(wyo_output, &state);
        wyo_output_state_finish(&state);
        free(output);
        return NULL;
    }

    if (rule_mode) {
        struct wyo_output_state state;
        wyo_output_state_init(&state);
        wyo_output_state_set_enabled(&state, true);
        wyo_output_state_set_mode(&state, rule_mode);
        bool ok = wyo_output_commit_state(wyo_output, &state);
        wyo_output_state_finish(&state);
        if (!ok) {
            if (!output_commit_enabled(wyo_output)) {
                free(output);
                return NULL;
            }
        }
    } else {
        if (!output_commit_enabled(wyo_output)) {
            free(output);
            return NULL;
        }
    }

    if (rule_has_position) {
        output->layout_output = wyo_output_layout_add(
            server->output_layout, wyo_output, rule_x, rule_y);
    } else {
        output->layout_output = wyo_output_layout_add_auto(
            server->output_layout, wyo_output);
    }

    if (!output->layout_output) {
        free(output);
        return NULL;
    }

    output->scene_output = wyo_scene_output_create(server->scene, wyo_output);
    if (!output->scene_output) {
        wyo_output_layout_remove(server->output_layout, wyo_output);
        free(output);
        return NULL;
    }

    wyo_scene_output_layout_add_output(
        server->scene_layout,
        output->layout_output,
        output->scene_output
    );

    output->frame.notify = handle_frame;
    wl_signal_add(&wyo_output->events.frame, &output->frame);
    output->destroy.notify = handle_destroy;
    wl_signal_add(&wyo_output->events.destroy, &output->destroy);
    wl_list_insert(&server->outputs, &output->link);

    ext_workspace_output_add(server, output);

    Workspace *ws = workspace_first_free(server);
    if (!ws) {
        ws = workspace_find(server, 1);
    }
    output->active_workspace = ws;
    output->wallpaper_fade = NULL;
    animation_init(&output->wallpaper_fade_anim, 0.0);

    if (ws) {
        ws->output = output;
        ws->active = true;
    }

    output_update_geometry(output);
    wallpaper_configure_output(output);

    if (ws) {
        workspace_show(ws, output);
    }

    View *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->output || view->workspace) continue;
        view->output = output;
        if (!view->mapped) continue;
        if (output->active_workspace) {
            fprintf(stderr, "wyowm: view %p (%s) homed to workspace %d on output add\n",
                (void *)view, view_app_id(view), output->active_workspace->id);
            view->workspace = output->active_workspace;
            dwindle_add_view(&output->active_workspace->layout, view);
            view->tiled = true;
        }
    }

    if (!server->active_output) {
        server->active_output = output;
    }

    if (!server->shutting_down) {
        server_arrange(server);
        ipc_notify_workspaces(server);
        server_update_output_manager_config(server);
    }

    return output;
}

void output_destroy(Output *output) {
    if (!output) return;
    Server *server = output->server;
    bool shutting_down = server->shutting_down;

    View *v;
    wl_list_for_each(v, &server->views, link) {
        if (v->closing_output == output) {
            v->closing = false;
            v->closing_output = NULL;
            if (v->closing_scene) {
                wyo_scene_node_destroy(&v->closing_scene->node);
                v->closing_scene = NULL;
            }
            if (v->close_buffer) {
                wyo_buffer_unlock(v->close_buffer);
                v->close_buffer = NULL;
            }
        }
    }

    if (output->active_workspace) {
        workspace_hide(output->active_workspace);
        output->active_workspace = NULL;
    }

    Workspace *ws_cleanup;
    wl_list_for_each(ws_cleanup, &server->workspaces, link) {
        if (ws_cleanup->last_output == output) {
            ws_cleanup->last_output = NULL;
        }
    }

    if (!shutting_down) {
        Output *fallback = NULL;
        Output *candidate;
        wl_list_for_each(candidate, &server->outputs, link) {
            if (candidate != output) {
                fallback = candidate;
                break;
            }
        }
        if (server->active_output == output) {
            server->active_output = fallback;
        }
        if (server->focused_view &&
            (!server->focused_view->output || server->focused_view->output == output)) {
            View *next = NULL;
            if (fallback && fallback->active_workspace) {
                next = workspace_focused_view(fallback->active_workspace);
                if (!next) {
                    next = workspace_first_view(fallback->active_workspace);
                }
            }
            server_focus_view(server, next);
        }
    }

    listener_remove(&output->frame);
    listener_remove(&output->destroy);

    if (!wl_list_empty(&output->link)) {
        wl_list_remove(&output->link);
        wl_list_init(&output->link);
    }

    if (output->wallpaper_fade) {
        wyo_scene_node_destroy(&output->wallpaper_fade->node);
        output->wallpaper_fade = NULL;
    }

    if (output->wallpaper) {
        wyo_scene_node_destroy(&output->wallpaper->node);
        output->wallpaper = NULL;
        output->wallpaper_buffer = NULL;
    }

    render_output_cleanup(output);

    if (output->scene_output) {
        wyo_scene_output_destroy(output->scene_output);
        output->scene_output = NULL;
    }

    wyo_output_layout_remove(server->output_layout, output->wyo_output);

    free(output);

    if (!shutting_down) {
        server_arrange(server);
        ipc_notify_workspaces(server);
        server_update_output_manager_config(server);
    }
}

/*
 * xdg-output v1, ported in-tree from wlroots 0.20.2 (MIT).
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define OUTPUT_MANAGER_VERSION 3
#define OUTPUT_DONE_DEPRECATED_SINCE_VERSION 3
#define OUTPUT_DESCRIPTION_MUTABLE_SINCE_VERSION 3

static void output_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zxdg_output_v1_interface output_implementation = {
	.destroy = output_handle_destroy,
};

static void output_handle_resource_destroy(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
}

static void output_send_details(struct wyo_xdg_output_v1 *xdg_output,
		struct wl_resource *resource) {
	zxdg_output_v1_send_logical_position(resource,
		xdg_output->x, xdg_output->y);
	zxdg_output_v1_send_logical_size(resource,
		xdg_output->width, xdg_output->height);
	if (wl_resource_get_version(resource) < OUTPUT_DONE_DEPRECATED_SINCE_VERSION) {
		zxdg_output_v1_send_done(resource);
	}
}

static void output_update(struct wyo_xdg_output_v1 *xdg_output) {
	struct wyo_output_layout_output *layout_output = xdg_output->layout_output;
	bool updated = false;

	if (layout_output->x != xdg_output->x || layout_output->y != xdg_output->y) {
		xdg_output->x = layout_output->x;
		xdg_output->y = layout_output->y;
		updated = true;
	}

	int width, height;
	wyo_output_effective_resolution(layout_output->output, &width, &height);
	if (xdg_output->width != width || xdg_output->height != height) {
		xdg_output->width = width;
		xdg_output->height = height;
		updated = true;
	}

	if (updated) {
		struct wl_resource *resource;
		wl_resource_for_each(resource, &xdg_output->resources) {
			output_send_details(xdg_output, resource);
		}

		wyo_output_schedule_done(xdg_output->layout_output->output);
	}
}

static void xdo_output_destroy(struct wyo_xdg_output_v1 *output) {
	struct wl_resource *resource, *tmp;
	wl_resource_for_each_safe(resource, tmp, &output->resources) {
		wl_list_remove(wl_resource_get_link(resource));
		wl_list_init(wl_resource_get_link(resource));
	}
	wl_list_remove(&output->destroy.link);
	wl_list_remove(&output->description.link);
	wl_list_remove(&output->link);
	free(output);
}


static void output_manager_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zxdg_output_manager_v1_interface
	output_manager_implementation;

static void output_manager_handle_get_xdg_output(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *output_resource) {
	assert(wl_resource_instance_of(resource, &zxdg_output_manager_v1_interface,
		&output_manager_implementation));

	struct wyo_xdg_output_manager_v1 *manager =
		wl_resource_get_user_data(resource);
	struct wyo_output_layout *layout = manager->layout;
	struct wyo_output *output = wyo_output_from_resource(output_resource);

	struct wl_resource *xdg_output_resource = wl_resource_create(client,
			&zxdg_output_v1_interface, wl_resource_get_version(resource), id);
	if (!xdg_output_resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(xdg_output_resource, &output_implementation,
		NULL, output_handle_resource_destroy);

	if (output == NULL) {
		wl_list_init(wl_resource_get_link(xdg_output_resource));
		return;
	}

	struct wyo_output_layout_output *layout_output =
		wyo_output_layout_get(layout, output);
	assert(layout_output);

	struct wyo_xdg_output_v1 *_xdg_output, *xdg_output = NULL;
	wl_list_for_each(_xdg_output, &manager->outputs, link) {
		if (_xdg_output->layout_output == layout_output) {
			xdg_output = _xdg_output;
			break;
		}
	}
	assert(xdg_output);


	wl_list_insert(&xdg_output->resources,
		wl_resource_get_link(xdg_output_resource));

	// Name and description should only be sent once per output
	uint32_t xdg_version = wl_resource_get_version(xdg_output_resource);
	if (xdg_version >= ZXDG_OUTPUT_V1_NAME_SINCE_VERSION && output->name) {
		zxdg_output_v1_send_name(xdg_output_resource, output->name);
	}
	if (xdg_version >= ZXDG_OUTPUT_V1_DESCRIPTION_SINCE_VERSION &&
			output->description != NULL) {
		zxdg_output_v1_send_description(xdg_output_resource,
			output->description);
	}

	output_send_details(xdg_output, xdg_output_resource);

	uint32_t wl_version = wl_resource_get_version(output_resource);
	if (wl_version >= WL_OUTPUT_DONE_SINCE_VERSION &&
			xdg_version >= OUTPUT_DONE_DEPRECATED_SINCE_VERSION) {
		wl_output_send_done(output_resource);
	}
}

static const struct zxdg_output_manager_v1_interface
		output_manager_implementation = {
	.destroy = output_manager_handle_destroy,
	.get_xdg_output = output_manager_handle_get_xdg_output,
};

static void output_manager_bind(struct wl_client *wl_client, void *data,
		uint32_t version, uint32_t id) {
	struct wyo_xdg_output_manager_v1 *manager = data;

	struct wl_resource *resource = wl_resource_create(wl_client,
		&zxdg_output_manager_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}
	wl_resource_set_implementation(resource, &output_manager_implementation,
		manager, NULL);
}

static void handle_xdo_output_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xdg_output_v1 *output = wl_container_of(listener, output, destroy);
	xdo_output_destroy(output);
}

static void handle_output_description(struct wl_listener *listener,
		void *data) {
	struct wyo_xdg_output_v1 *xdg_output =
		wl_container_of(listener, xdg_output, description);
	struct wyo_output *output = xdg_output->layout_output->output;

	if (output->description == NULL) {
		return;
	}

	struct wl_resource *resource;
	wl_resource_for_each(resource, &xdg_output->resources) {
		if (wl_resource_get_version(resource) >=
				OUTPUT_DESCRIPTION_MUTABLE_SINCE_VERSION) {
			zxdg_output_v1_send_description(resource, output->description);
		}
	}
}

static void add_output(struct wyo_xdg_output_manager_v1 *manager,
		struct wyo_output_layout_output *layout_output) {
	struct wyo_xdg_output_v1 *output = calloc(1, sizeof(*output));
	if (output == NULL) {
		return;
	}
	wl_list_init(&output->resources);
	output->manager = manager;
	output->layout_output = layout_output;
	output->destroy.notify = handle_xdo_output_destroy;
	wl_signal_add(&layout_output->events.destroy, &output->destroy);
	output->description.notify = handle_output_description;
	wl_signal_add(&layout_output->output->events.description,
		&output->description);
	wl_list_insert(&manager->outputs, &output->link);
	output_update(output);
}

static void output_manager_send_details(
		struct wyo_xdg_output_manager_v1 *manager) {
	struct wyo_xdg_output_v1 *output;
	wl_list_for_each(output, &manager->outputs, link) {
		output_update(output);
	}
}

static void handle_layout_add(struct wl_listener *listener, void *data) {
	struct wyo_xdg_output_manager_v1 *manager =
		wl_container_of(listener, manager, layout_add);
	struct wyo_output_layout_output *layout_output = data;
	add_output(manager, layout_output);
}

static void handle_layout_change(struct wl_listener *listener, void *data) {
	struct wyo_xdg_output_manager_v1 *manager =
		wl_container_of(listener, manager, layout_change);
	output_manager_send_details(manager);
}

static void manager_destroy(struct wyo_xdg_output_manager_v1 *manager) {
	struct wyo_xdg_output_v1 *output, *tmp;
	wl_list_for_each_safe(output, tmp, &manager->outputs, link) {
		xdo_output_destroy(output);
	}

	wl_signal_emit_mutable(&manager->events.destroy, manager);

	assert(wl_list_empty(&manager->events.destroy.listener_list));

	wl_list_remove(&manager->display_destroy.link);
	wl_list_remove(&manager->layout_add.link);
	wl_list_remove(&manager->layout_change.link);
	wl_list_remove(&manager->layout_destroy.link);
	free(manager);
}

static void handle_layout_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xdg_output_manager_v1 *manager =
		wl_container_of(listener, manager, layout_destroy);
	manager_destroy(manager);
}

static void handle_display_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xdg_output_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	manager_destroy(manager);
}

struct wyo_xdg_output_manager_v1 *wyo_xdg_output_manager_v1_create(
		struct wl_display *display, struct wyo_output_layout *layout) {
	struct wyo_xdg_output_manager_v1 *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		return NULL;
	}
	manager->layout = layout;
	manager->global = wl_global_create(display,
		&zxdg_output_manager_v1_interface, OUTPUT_MANAGER_VERSION, manager,
		output_manager_bind);
	if (!manager->global) {
		free(manager);
		return NULL;
	}

	wl_list_init(&manager->outputs);
	struct wyo_output_layout_output *layout_output;
	wl_list_for_each(layout_output, &layout->outputs, link) {
		add_output(manager, layout_output);
	}

	wl_signal_init(&manager->events.destroy);

	manager->layout_add.notify = handle_layout_add;
	wl_signal_add(&layout->events.add, &manager->layout_add);
	manager->layout_change.notify = handle_layout_change;
	wl_signal_add(&layout->events.change, &manager->layout_change);
	manager->layout_destroy.notify = handle_layout_destroy;
	wl_signal_add(&layout->events.destroy, &manager->layout_destroy);

	manager->display_destroy.notify = handle_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

#pragma GCC diagnostic pop

/* Gamma control, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define GAMMA_CONTROL_MANAGER_V1_VERSION 1

static void gamma_control_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void gamma_control_destroy(struct wyo_gamma_control_v1 *gamma_control) {
	if (gamma_control == NULL) {
		return;
	}

	struct wyo_gamma_control_manager_v1 *manager = gamma_control->manager;
	struct wyo_output *output = gamma_control->output;

	wl_resource_set_user_data(gamma_control->resource, NULL);
	wl_list_remove(&gamma_control->output_destroy_listener.link);
	wl_list_remove(&gamma_control->link);
	free(gamma_control->table);
	free(gamma_control);

	struct wyo_gamma_control_manager_v1_set_gamma_event event = {
		.output = output,
	};
	wl_signal_emit_mutable(&manager->events.set_gamma, &event);
}

static const struct zwlr_gamma_control_v1_interface gamma_control_impl;

static struct wyo_gamma_control_v1 *gamma_control_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &zwlr_gamma_control_v1_interface,
		&gamma_control_impl));
	return wl_resource_get_user_data(resource);
}

static void gamma_control_handle_resource_destroy(struct wl_resource *resource) {
	struct wyo_gamma_control_v1 *gamma_control =
		gamma_control_from_resource(resource);
	gamma_control_destroy(gamma_control);
}

static void gamma_control_handle_output_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_gamma_control_v1 *gamma_control =
		wl_container_of(listener, gamma_control, output_destroy_listener);
	gamma_control_destroy(gamma_control);
}

static void gamma_control_handle_set_gamma(struct wl_client *client,
		struct wl_resource *gamma_control_resource, int fd) {
	struct wyo_gamma_control_v1 *gamma_control =
		gamma_control_from_resource(gamma_control_resource);
	if (gamma_control == NULL) {
		goto error_fd;
	}

	size_t table_size = gamma_control->ramp_size * 3 * sizeof(uint16_t);

	// Refuse to block when reading
	int fd_flags = fcntl(fd, F_GETFL, 0);
	if (fd_flags == -1) {
		fprintf(stderr, "failed to get FD flags");
		wyo_gamma_control_v1_send_failed_and_destroy(gamma_control);
		goto error_fd;
	}
	if (fcntl(fd, F_SETFL, fd_flags | O_NONBLOCK) == -1) {
		fprintf(stderr, "failed to set FD flags");
		wyo_gamma_control_v1_send_failed_and_destroy(gamma_control);
		goto error_fd;
	}

	// Use the heap since gamma tables can be large
	uint16_t *table = malloc(table_size);
	if (table == NULL) {
		wl_resource_post_no_memory(gamma_control_resource);
		goto error_fd;
	}

	ssize_t n_read = pread(fd, table, table_size, 0);
	if (n_read < 0) {
		fprintf(stderr, "failed to read gamma table");
		wyo_gamma_control_v1_send_failed_and_destroy(gamma_control);
		goto error_table;
	} else if ((size_t)n_read != table_size) {
		wl_resource_post_error(gamma_control_resource,
			ZWLR_GAMMA_CONTROL_V1_ERROR_INVALID_GAMMA,
			"The gamma ramps don't have the correct size");
		goto error_table;
	}
	close(fd);

	free(gamma_control->table);
	gamma_control->table = table;

	struct wyo_gamma_control_manager_v1_set_gamma_event event = {
		.output = gamma_control->output,
		.control = gamma_control,
	};
	wl_signal_emit_mutable(&gamma_control->manager->events.set_gamma, &event);

	return;

error_table:
	free(table);
error_fd:
	close(fd);
}

static const struct zwlr_gamma_control_v1_interface gamma_control_impl = {
	.destroy = gamma_control_handle_destroy,
	.set_gamma = gamma_control_handle_set_gamma,
};

static const struct zwlr_gamma_control_manager_v1_interface
	gamma_control_manager_impl;

static struct wyo_gamma_control_manager_v1 *gamma_control_manager_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwlr_gamma_control_manager_v1_interface, &gamma_control_manager_impl));
	return wl_resource_get_user_data(resource);
}

static void gamma_control_manager_get_gamma_control(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id,
		struct wl_resource *output_resource) {
	struct wyo_gamma_control_manager_v1 *manager =
		gamma_control_manager_from_resource(manager_resource);
	struct wyo_output *output = wyo_output_from_resource(output_resource);

	uint32_t version = wl_resource_get_version(manager_resource);
	struct wl_resource *resource = wl_resource_create(client,
		&zwlr_gamma_control_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &gamma_control_impl,
		NULL, gamma_control_handle_resource_destroy);

	if (output == NULL) {
		zwlr_gamma_control_v1_send_failed(resource);
		return;
	}

	size_t gamma_size = wyo_output_get_gamma_size(output);
	if (gamma_size == 0) {
		gamma_size = manager->fallback_gamma_size;
	}
	if (gamma_size == 0) {
		zwlr_gamma_control_v1_send_failed(resource);
		return;
	}

	if (wyo_gamma_control_manager_v1_get_control(manager, output) != NULL) {
		zwlr_gamma_control_v1_send_failed(resource);
		return;
	}

	struct wyo_gamma_control_v1 *gamma_control = calloc(1, sizeof(*gamma_control));
	if (gamma_control == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	gamma_control->output = output;
	gamma_control->manager = manager;
	gamma_control->resource = resource;
	gamma_control->ramp_size = gamma_size;
	wl_resource_set_user_data(resource, gamma_control);

	wl_signal_add(&output->events.destroy,
		&gamma_control->output_destroy_listener);
	gamma_control->output_destroy_listener.notify =
		gamma_control_handle_output_destroy;

	wl_list_insert(&manager->controls, &gamma_control->link);
	zwlr_gamma_control_v1_send_gamma_size(gamma_control->resource, gamma_size);
}

static void gamma_control_manager_destroy(struct wl_client *client,
		struct wl_resource *manager_resource) {
	wl_resource_destroy(manager_resource);
}

static const struct zwlr_gamma_control_manager_v1_interface
		gamma_control_manager_impl = {
	.get_gamma_control = gamma_control_manager_get_gamma_control,
	.destroy = gamma_control_manager_destroy,
};

static void gamma_control_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wyo_gamma_control_manager_v1 *manager = data;

	struct wl_resource *resource = wl_resource_create(client,
		&zwlr_gamma_control_manager_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &gamma_control_manager_impl,
		manager, NULL);
}

static void gc_handle_display_destroy(struct wl_listener *listener, void *data) {
	struct wyo_gamma_control_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	wl_signal_emit_mutable(&manager->events.destroy, manager);

	assert(wl_list_empty(&manager->events.destroy.listener_list));
	assert(wl_list_empty(&manager->events.set_gamma.listener_list));

	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

struct wyo_gamma_control_manager_v1 *wyo_gamma_control_manager_v1_create(
		struct wl_display *display) {
	struct wyo_gamma_control_manager_v1 *manager = calloc(1, sizeof(*manager));
	if (!manager) {
		return NULL;
	}

	manager->global = wl_global_create(display,
		&zwlr_gamma_control_manager_v1_interface,
		GAMMA_CONTROL_MANAGER_V1_VERSION, manager, gamma_control_manager_bind);
	if (manager->global == NULL) {
		free(manager);
		return NULL;
	}

	wl_signal_init(&manager->events.destroy);
	wl_signal_init(&manager->events.set_gamma);

	wl_list_init(&manager->controls);

	manager->display_destroy.notify = gc_handle_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

struct wyo_gamma_control_v1 *wyo_gamma_control_manager_v1_get_control(
		struct wyo_gamma_control_manager_v1 *manager, struct wyo_output *output) {
	struct wyo_gamma_control_v1 *gamma_control;
	wl_list_for_each(gamma_control, &manager->controls, link) {
		if (gamma_control->output == output) {
			return gamma_control;
		}
	}
	return NULL;
}

struct wlr_color_transform *wyo_gamma_control_v1_get_color_transform(
		struct wyo_gamma_control_v1 *gamma_control) {
	if (gamma_control == NULL || gamma_control->table == NULL) {
		return NULL;
	}

	const uint16_t *r = gamma_control->table;
	const uint16_t *g = gamma_control->table + gamma_control->ramp_size;
	const uint16_t *b = gamma_control->table + 2 * gamma_control->ramp_size;

	return wyo_color_transform_init_lut_3x1d(gamma_control->ramp_size, r, g, b);
}

bool wyo_gamma_control_v1_apply(struct wyo_gamma_control_v1 *gamma_control,
		struct wyo_output_state *output_state) {
	struct wlr_color_transform *tr = NULL;
	if (gamma_control != NULL && gamma_control->table != NULL) {
		tr = wyo_gamma_control_v1_get_color_transform(gamma_control);
		if (tr == NULL) {
			return false;
		}
	}

	wyo_output_state_set_color_transform(output_state, tr);
	return true;
}

void wyo_gamma_control_v1_send_failed_and_destroy(struct wyo_gamma_control_v1 *gamma_control) {
	if (gamma_control == NULL) {
		return;
	}
	zwlr_gamma_control_v1_send_failed(gamma_control->resource);
	gamma_control_destroy(gamma_control);
}

#pragma GCC diagnostic pop

/* Output management, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define OUTPUT_MANAGEMENT_VERSION 4

enum {
	HEAD_STATE_ENABLED = 1 << 0,
	HEAD_STATE_MODE = 1 << 1,
	HEAD_STATE_POSITION = 1 << 2,
	HEAD_STATE_TRANSFORM = 1 << 3,
	HEAD_STATE_SCALE = 1 << 4,
	HEAD_STATE_ADAPTIVE_SYNC = 1 << 5,
};

static const uint32_t HEAD_STATE_ALL = HEAD_STATE_ENABLED | HEAD_STATE_MODE |
	HEAD_STATE_POSITION | HEAD_STATE_TRANSFORM | HEAD_STATE_SCALE |
	HEAD_STATE_ADAPTIVE_SYNC;

static const struct zwlr_output_head_v1_interface head_impl;

// Can return NULL if the head is inert
static struct wyo_output_head_v1 *head_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwlr_output_head_v1_interface, &head_impl));
	return wl_resource_get_user_data(resource);
}

static const struct zwlr_output_mode_v1_interface output_mode_impl;

// Can return NULL if the mode is custom or inert
static struct wyo_output_mode *mode_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwlr_output_mode_v1_interface, &output_mode_impl));
	return wl_resource_get_user_data(resource);
}

static void head_destroy(struct wyo_output_head_v1 *head) {
	if (head == NULL) {
		return;
	}
	struct wl_resource *resource, *tmp;
	wl_resource_for_each_safe(resource, tmp, &head->mode_resources) {
		zwlr_output_mode_v1_send_finished(resource);
		wl_list_remove(wl_resource_get_link(resource));
		wl_list_init(wl_resource_get_link(resource));
		wl_resource_set_user_data(resource, NULL);
	}
	wl_resource_for_each_safe(resource, tmp, &head->resources) {
		zwlr_output_head_v1_send_finished(resource);
		wl_list_remove(wl_resource_get_link(resource));
		wl_list_init(wl_resource_get_link(resource));
		wl_resource_set_user_data(resource, NULL);
	}
	wl_list_remove(&head->link);
	wl_list_remove(&head->output_destroy.link);
	free(head);
}

static void head_handle_output_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_output_head_v1 *head =
		wl_container_of(listener, head, output_destroy);
	head->manager->current_configuration_dirty = true;
	head_destroy(head);
}

static struct wyo_output_head_v1 *head_create(
		struct wyo_output_manager_v1 *manager, struct wyo_output *output) {
	struct wyo_output_head_v1 *head = calloc(1, sizeof(*head));
	if (head == NULL) {
		return NULL;
	}
	head->manager = manager;
	head->state.output = output;
	wl_list_init(&head->resources);
	wl_list_init(&head->mode_resources);
	wl_list_insert(&manager->heads, &head->link);
	head->output_destroy.notify = head_handle_output_destroy;
	wl_signal_add(&output->events.destroy, &head->output_destroy);
	return head;
}

static void head_destroy_custom_mode_resources(struct wyo_output_head_v1 *head) {
	struct wl_resource *resource, *tmp;
	wl_resource_for_each_safe(resource, tmp, &head->mode_resources) {
		if (wl_resource_get_user_data(resource) != NULL) {
			continue;
		}
		zwlr_output_mode_v1_send_finished(resource);
		wl_list_remove(wl_resource_get_link(resource));
		wl_list_init(wl_resource_get_link(resource));
	}
}

static bool head_has_custom_mode_resources(const struct wyo_output_head_v1 *head) {
	struct wl_resource *resource;
	wl_resource_for_each(resource, &head->mode_resources) {
		if (wl_resource_get_user_data(resource) == NULL) {
			return true;
		}
	}
	return false;
}


static void config_head_destroy(
		struct wyo_output_configuration_head_v1 *config_head) {
	if (config_head == NULL) {
		return;
	}
	if (config_head->resource != NULL) {
		wl_resource_set_user_data(config_head->resource, NULL); // make inert
	}
	wl_list_remove(&config_head->link);
	wl_list_remove(&config_head->output_destroy.link);
	free(config_head);
}

static void config_head_handle_output_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_output_configuration_head_v1 *config_head =
		wl_container_of(listener, config_head, output_destroy);
	config_head_destroy(config_head);
}

static struct wyo_output_configuration_head_v1 *config_head_create(
		struct wyo_output_configuration_v1 *config, struct wyo_output *output) {
	struct wyo_output_configuration_head_v1 *config_head =
		calloc(1, sizeof(*config_head));
	if (config_head == NULL) {
		return NULL;
	}
	config_head->config = config;
	config_head->state.output = output;
	wl_list_insert(&config->heads, &config_head->link);
	config_head->output_destroy.notify = config_head_handle_output_destroy;
	wl_signal_add(&output->events.destroy, &config_head->output_destroy);
	return config_head;
}

struct wyo_output_configuration_head_v1 *
		wyo_output_configuration_head_v1_create(
		struct wyo_output_configuration_v1 *config, struct wyo_output *output) {
	struct wyo_output_configuration_head_v1 *config_head =
		config_head_create(config, output);
	if (config_head == NULL) {
		return NULL;
	}
	config_head->state.enabled = output->enabled;
	config_head->state.mode = output->current_mode;
	config_head->state.custom_mode.width = output->width;
	config_head->state.custom_mode.height = output->height;
	config_head->state.custom_mode.refresh = output->refresh;
	config_head->state.transform = output->transform;
	config_head->state.scale = output->scale;
	config_head->state.adaptive_sync_enabled =
		output->adaptive_sync_status == WYO_OUTPUT_ADAPTIVE_SYNC_ENABLED;
	return config_head;
}

static const struct zwlr_output_configuration_head_v1_interface config_head_impl;

// Can return NULL if the configuration head is inert
static struct wyo_output_configuration_head_v1 *config_head_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwlr_output_configuration_head_v1_interface, &config_head_impl));
	return wl_resource_get_user_data(resource);
}

static void config_head_handle_set_mode(struct wl_client *client,
		struct wl_resource *config_head_resource,
		struct wl_resource *mode_resource) {
	struct wyo_output_configuration_head_v1 *config_head =
		config_head_from_resource(config_head_resource);
	if (config_head == NULL) {
		return;
	}

	// Mode can be NULL if the output uses a custom mode (in which case we
	// expose a virtual mode with user data set to NULL).
	struct wyo_output_mode *mode = mode_from_resource(mode_resource);
	struct wyo_output *output = config_head->state.output;

	bool found = mode == NULL;
	struct wyo_output_mode *m;
	wl_list_for_each(m, &output->modes, link) {
		if (mode == m) {
			found = true;
			break;
		}
	}

	if (!found) {
		wl_resource_post_error(config_head_resource,
			ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_MODE,
			"mode doesn't belong to head");
		return;
	}

	config_head->state.mode = mode;
	if (mode != NULL) {
		config_head->state.custom_mode.width = 0;
		config_head->state.custom_mode.height = 0;
		config_head->state.custom_mode.refresh = 0;
	}
}

static void config_head_handle_set_custom_mode(struct wl_client *client,
		struct wl_resource *config_head_resource, int32_t width, int32_t height,
		int32_t refresh) {
	struct wyo_output_configuration_head_v1 *config_head =
		config_head_from_resource(config_head_resource);
	if (config_head == NULL) {
		return;
	}

	if (width <= 0 || height <= 0 || refresh < 0) {
		wl_resource_post_error(config_head_resource,
			ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_CUSTOM_MODE,
			"invalid custom mode");
		return;
	}

	config_head->state.mode = NULL;
	config_head->state.custom_mode.width = width;
	config_head->state.custom_mode.height = height;
	config_head->state.custom_mode.refresh = refresh;
}

static void config_head_handle_set_position(struct wl_client *client,
		struct wl_resource *config_head_resource, int32_t x, int32_t y) {
	struct wyo_output_configuration_head_v1 *config_head =
		config_head_from_resource(config_head_resource);
	if (config_head == NULL) {
		return;
	}

	config_head->state.x = x;
	config_head->state.y = y;
}

static void config_head_handle_set_transform(struct wl_client *client,
		struct wl_resource *config_head_resource, int32_t transform) {
	struct wyo_output_configuration_head_v1 *config_head =
		config_head_from_resource(config_head_resource);
	if (config_head == NULL) {
		return;
	}

	if (!wl_output_transform_is_valid(transform, 1)) {
		wl_resource_post_error(config_head_resource,
			ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_TRANSFORM,
			"invalid transform");
		return;
	}

	config_head->state.transform = transform;
}

static void config_head_handle_set_scale(struct wl_client *client,
		struct wl_resource *config_head_resource, wl_fixed_t scale_fixed) {
	struct wyo_output_configuration_head_v1 *config_head =
		config_head_from_resource(config_head_resource);
	if (config_head == NULL) {
		return;
	}

	float scale =  wl_fixed_to_double(scale_fixed);
	if (scale <= 0) {
		wl_resource_post_error(config_head_resource,
			ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_SCALE,
			"invalid scale");
		return;
	}

	config_head->state.scale = scale;
}

static void config_head_handle_set_adaptive_sync(struct wl_client *client,
		struct wl_resource *config_head_resource, uint32_t state) {
	struct wyo_output_configuration_head_v1 *config_head =
		config_head_from_resource(config_head_resource);
	if (config_head == NULL) {
		return;
	}

	switch (state) {
	case ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_ENABLED:
		config_head->state.adaptive_sync_enabled = true;
		break;
	case ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_DISABLED:
		config_head->state.adaptive_sync_enabled = false;
		break;
	default:
		wl_resource_post_error(config_head_resource,
			ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_ADAPTIVE_SYNC_STATE,
			"client requested invalid adaptive sync state %ul", state);
		break;
	}
}

static const struct zwlr_output_configuration_head_v1_interface config_head_impl = {
	.set_mode = config_head_handle_set_mode,
	.set_custom_mode = config_head_handle_set_custom_mode,
	.set_position = config_head_handle_set_position,
	.set_transform = config_head_handle_set_transform,
	.set_scale = config_head_handle_set_scale,
	.set_adaptive_sync = config_head_handle_set_adaptive_sync,
};

static void config_head_handle_resource_destroy(struct wl_resource *resource) {
	struct wyo_output_configuration_head_v1 *config_head =
		config_head_from_resource(resource);
	config_head_destroy(config_head);
}


static const struct zwlr_output_configuration_v1_interface config_impl;

// Can return NULL if the config has been used
static struct wyo_output_configuration_v1 *config_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwlr_output_configuration_v1_interface, &config_impl));
	return wl_resource_get_user_data(resource);
}

// Checks that the head is unconfigured (ie. no enable_head/disable_head request
// has yet been sent for this head), if not sends a protocol error.
static bool config_check_head_is_unconfigured(
		struct wyo_output_configuration_v1 *config, struct wyo_output *output) {
	struct wyo_output_configuration_head_v1 *head;
	wl_list_for_each(head, &config->heads, link) {
		if (head->state.output == output) {
			wl_resource_post_error(config->resource,
				ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_CONFIGURED_HEAD,
				"head has already been configured");
			return false;
		}
	}
	return true;
}

static void config_handle_enable_head(struct wl_client *client,
		struct wl_resource *config_resource, uint32_t id,
		struct wl_resource *head_resource) {
	struct wyo_output_configuration_v1 *config =
		config_from_resource(config_resource);
	if (config == NULL || config->finalized) {
		wl_resource_post_error(config_resource,
			ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_USED,
			"configuration object has already been used");
		return;
	}
	struct wyo_output_head_v1 *head = head_from_resource(head_resource);

	// Create an inert resource if the head no longer exists
	struct wyo_output_configuration_head_v1 *config_head = NULL;
	if (head != NULL) {
		if (!config_check_head_is_unconfigured(config, head->state.output)) {
			return;
		}
		config_head = config_head_create(config, head->state.output);
		if (config_head == NULL) {
			wl_resource_post_no_memory(config_resource);
			return;
		}
		config_head->state = head->state;
	}

	uint32_t version = wl_resource_get_version(config_resource);
	struct wl_resource *resource = wl_resource_create(client,
		&zwlr_output_configuration_head_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &config_head_impl,
		config_head, config_head_handle_resource_destroy);

	if (config_head != NULL) {
		config_head->resource = resource;
		config_head->state.enabled = true;
	}
}

static void config_handle_disable_head(struct wl_client *client,
		struct wl_resource *config_resource,
		struct wl_resource *head_resource) {
	struct wyo_output_configuration_v1 *config =
		config_from_resource(config_resource);
	if (config == NULL || config->finalized) {
		wl_resource_post_error(config_resource,
			ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_USED,
			"configuration object has already been used");
		return;
	}
	struct wyo_output_head_v1 *head = head_from_resource(head_resource);
	if (head == NULL) {
		return;
	}

	if (!config_check_head_is_unconfigured(config, head->state.output)) {
		return;
	}
	struct wyo_output_configuration_head_v1 *config_head =
		config_head_create(config, head->state.output);
	if (config_head == NULL) {
		wl_resource_post_no_memory(config_resource);
		return;
	}

	config_head->state.enabled = false;
}

// Finalizes a configuration. This prevents the same config from being used
// multiple times.
static void config_finalize(struct wyo_output_configuration_v1 *config) {
	if (config->finalized) {
		return;
	}

	// Destroy config head resources now, the client is forbidden to use them at
	// this point anyway
	struct wyo_output_configuration_head_v1 *config_head, *tmp;
	wl_list_for_each_safe(config_head, tmp, &config->heads, link) {
		// Resource is NULL if head has been disabled
		if (config_head->resource != NULL) {
			wl_resource_set_user_data(config_head->resource, NULL);
			wl_resource_destroy(config_head->resource);
			config_head->resource = NULL;
		}
	}

	config->finalized = true;
}

// Destroys the config if serial is invalid
static bool config_validate_serial(struct wyo_output_configuration_v1 *config) {
	if (config->serial != config->manager->serial) {
		fprintf(stderr, "Ignored configuration request: invalid serial");
		zwlr_output_configuration_v1_send_cancelled(config->resource);
		wyo_output_configuration_v1_destroy(config);
		return false;
	}
	return true;
}

static void config_handle_apply(struct wl_client *client,
		struct wl_resource *config_resource) {
	struct wyo_output_configuration_v1 *config =
		config_from_resource(config_resource);
	if (config == NULL || config->finalized) {
		wl_resource_post_error(config_resource,
			ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_USED,
			"configuration object has already been used");
		return;
	}

	config_finalize(config);
	if (!config_validate_serial(config)) {
		return;
	}

	wl_signal_emit_mutable(&config->manager->events.apply, config);
}

static void config_handle_test(struct wl_client *client,
		struct wl_resource *config_resource) {
	struct wyo_output_configuration_v1 *config =
		config_from_resource(config_resource);
	if (config == NULL || config->finalized) {
		wl_resource_post_error(config_resource,
			ZWLR_OUTPUT_CONFIGURATION_V1_ERROR_ALREADY_USED,
			"configuration object has already been used");
		return;
	}

	config_finalize(config);
	if (!config_validate_serial(config)) {
		return;
	}

	wl_signal_emit_mutable(&config->manager->events.test, config);
}

static void config_handle_destroy(struct wl_client *client,
		struct wl_resource *config_resource) {
	wl_resource_destroy(config_resource);
}

static const struct zwlr_output_configuration_v1_interface config_impl = {
	.enable_head = config_handle_enable_head,
	.disable_head = config_handle_disable_head,
	.apply = config_handle_apply,
	.test = config_handle_test,
	.destroy = config_handle_destroy,
};

static struct wyo_output_configuration_v1 *config_create(bool finalized) {
	struct wyo_output_configuration_v1 *config = calloc(1, sizeof(*config));
	if (config == NULL) {
		return NULL;
	}
	wl_list_init(&config->heads);
	config->finalized = finalized;
	return config;
}

struct wyo_output_configuration_v1 *wyo_output_configuration_v1_create(void) {
	return config_create(true);
}

void wyo_output_configuration_v1_destroy(
		struct wyo_output_configuration_v1 *config) {
	if (config == NULL) {
		return;
	}
	config_finalize(config);
	if (config->resource != NULL) {
		wl_resource_set_user_data(config->resource, NULL); // make inert
	}
	struct wyo_output_configuration_head_v1 *config_head, *tmp;
	wl_list_for_each_safe(config_head, tmp, &config->heads, link) {
		config_head_destroy(config_head);
	}
	free(config);
}

static void config_handle_resource_destroy(struct wl_resource *resource) {
	struct wyo_output_configuration_v1 *config = config_from_resource(resource);
	if (config == NULL) {
		return;
	}
	if (config->finalized) {
		config->resource = NULL; // we no longer own the config
	} else {
		wyo_output_configuration_v1_destroy(config);
	}
}

void wyo_output_configuration_v1_send_succeeded(
		struct wyo_output_configuration_v1 *config) {
	assert(!config->finished);
	if (config->resource == NULL) {
		return; // client destroyed the resource early
	}
	zwlr_output_configuration_v1_send_succeeded(config->resource);
	config->finished = true;
}

void wyo_output_configuration_v1_send_failed(
		struct wyo_output_configuration_v1 *config) {
	assert(!config->finished);
	if (config->resource == NULL) {
		return; // client destroyed the resource early
	}
	zwlr_output_configuration_v1_send_failed(config->resource);
	config->finished = true;
}


static const struct zwlr_output_manager_v1_interface manager_impl;

static struct wyo_output_manager_v1 *manager_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwlr_output_manager_v1_interface, &manager_impl));
	return wl_resource_get_user_data(resource);
}

static void manager_handle_create_configuration(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id, uint32_t serial) {
	struct wyo_output_manager_v1 *manager =
		manager_from_resource(manager_resource);

	struct wyo_output_configuration_v1 *config = config_create(false);
	if (config == NULL) {
		wl_resource_post_no_memory(manager_resource);
		return;
	}
	config->manager = manager;
	config->serial = serial;

	uint32_t version = wl_resource_get_version(manager_resource);
	config->resource = wl_resource_create(client,
		&zwlr_output_configuration_v1_interface, version, id);
	if (config->resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(config->resource, &config_impl,
		config, config_handle_resource_destroy);
}

static void manager_handle_stop(struct wl_client *client,
		struct wl_resource *manager_resource) {
	zwlr_output_manager_v1_send_finished(manager_resource);
	wl_resource_destroy(manager_resource);
}

static const struct zwlr_output_manager_v1_interface manager_impl = {
	.create_configuration = manager_handle_create_configuration,
	.stop = manager_handle_stop,
};

static void manager_handle_resource_destroy(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
}

static void manager_send_head(struct wyo_output_manager_v1 *manager,
	struct wyo_output_head_v1 *head, struct wl_resource *manager_resource);

static void manager_bind(struct wl_client *client, void *data, uint32_t version,
		uint32_t id) {
	struct wyo_output_manager_v1 *manager = data;

	struct wl_resource *resource = wl_resource_create(client,
		&zwlr_output_manager_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &manager_impl, manager,
		manager_handle_resource_destroy);

	wl_list_insert(&manager->resources, wl_resource_get_link(resource));

	struct wyo_output_head_v1 *head;
	wl_list_for_each(head, &manager->heads, link) {
		manager_send_head(manager, head, resource);
	}

	zwlr_output_manager_v1_send_done(resource, manager->serial);
}

static void manager_om_handle_display_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_output_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	wl_signal_emit_mutable(&manager->events.destroy, manager);

	assert(wl_list_empty(&manager->events.destroy.listener_list));
	assert(wl_list_empty(&manager->events.apply.listener_list));
	assert(wl_list_empty(&manager->events.test.listener_list));

	wl_list_remove(&manager->display_destroy.link);
	struct wyo_output_head_v1 *head, *tmp;
	wl_list_for_each_safe(head, tmp, &manager->heads, link) {
		head_destroy(head);
	}
	wl_global_destroy(manager->global);
	free(manager);
}

struct wyo_output_manager_v1 *wyo_output_manager_v1_create(
		struct wl_display *display) {
	struct wyo_output_manager_v1 *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		return NULL;
	}
	manager->display = display;

	wl_list_init(&manager->resources);
	wl_list_init(&manager->heads);

	wl_signal_init(&manager->events.destroy);
	wl_signal_init(&manager->events.apply);
	wl_signal_init(&manager->events.test);

	manager->global = wl_global_create(display,
		&zwlr_output_manager_v1_interface, OUTPUT_MANAGEMENT_VERSION,
		manager, manager_bind);
	if (manager->global == NULL) {
		free(manager);
		return NULL;
	}

	manager->display_destroy.notify = manager_om_handle_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

static struct wyo_output_configuration_head_v1 *configuration_get_head(
		struct wyo_output_configuration_v1 *config, struct wyo_output *output) {
	struct wyo_output_configuration_head_v1 *head;
	wl_list_for_each(head, &config->heads, link) {
		if (head->state.output == output) {
			return head;
		}
	}
	return NULL;
}

static void send_mode_state(struct wl_resource *mode_resource,
		struct wyo_output_mode *mode) {
	zwlr_output_mode_v1_send_size(mode_resource, mode->width, mode->height);
	if (mode->refresh > 0) {
		zwlr_output_mode_v1_send_refresh(mode_resource, mode->refresh);
	}
	if (mode->preferred) {
		zwlr_output_mode_v1_send_preferred(mode_resource);
	}
}

static void output_mode_handle_resource_destroy(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
}

static void output_mode_handle_release(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zwlr_output_mode_v1_interface output_mode_impl = {
	.release = output_mode_handle_release,
};

static struct wl_resource *head_send_mode(struct wyo_output_head_v1 *head,
		struct wl_resource *head_resource, struct wyo_output_mode *mode) {
	struct wl_client *client = wl_resource_get_client(head_resource);
	uint32_t version = wl_resource_get_version(head_resource);
	struct wl_resource *mode_resource =
		wl_resource_create(client, &zwlr_output_mode_v1_interface, version, 0);
	if (mode_resource == NULL) {
		wl_resource_post_no_memory(head_resource);
		return NULL;
	}
	wl_resource_set_implementation(mode_resource, &output_mode_impl, mode,
		output_mode_handle_resource_destroy);
	wl_list_insert(&head->mode_resources, wl_resource_get_link(mode_resource));

	zwlr_output_head_v1_send_mode(head_resource, mode_resource);

	if (mode != NULL) {
		send_mode_state(mode_resource, mode);
	}

	return mode_resource;
}

// Sends new head state to a client.
static void head_send_state(struct wyo_output_head_v1 *head,
		struct wl_resource *head_resource, uint32_t state) {
	struct wl_client *client = wl_resource_get_client(head_resource);

	if (state & HEAD_STATE_ENABLED) {
		zwlr_output_head_v1_send_enabled(head_resource, head->state.enabled);
		// On enabling we send all current data since clients have not been
		// notified about potential data changes while the head was disabled.
		state = HEAD_STATE_ALL;
	}

	if (!head->state.enabled) {
		return;
	}

	if (state & HEAD_STATE_MODE) {
		bool found = false;
		struct wl_resource *mode_resource;
		wl_resource_for_each(mode_resource, &head->mode_resources) {
			if (wl_resource_get_client(mode_resource) == client &&
					mode_from_resource(mode_resource) == head->state.mode) {
				found = true;
				break;
			}
		}
		assert(found);

		if (head->state.mode == NULL) {
			// Fake a single output mode if output doesn't support modes
			struct wyo_output_mode virtual_mode = {
				.width = head->state.custom_mode.width,
				.height = head->state.custom_mode.height,
				.refresh = head->state.custom_mode.refresh,
			};
			send_mode_state(mode_resource, &virtual_mode);
		}

		zwlr_output_head_v1_send_current_mode(head_resource, mode_resource);
	}

	if (state & HEAD_STATE_POSITION) {
		zwlr_output_head_v1_send_position(head_resource,
			head->state.x, head->state.y);
	}

	if (state & HEAD_STATE_TRANSFORM) {
		zwlr_output_head_v1_send_transform(head_resource,
			head->state.transform);
	}

	if (state & HEAD_STATE_SCALE) {
		zwlr_output_head_v1_send_scale(head_resource,
			wl_fixed_from_double(head->state.scale));
	}

	if ((state & HEAD_STATE_ADAPTIVE_SYNC) &&
			wl_resource_get_version(head_resource) >=
			ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_SINCE_VERSION) {
		if (head->state.adaptive_sync_enabled) {
			zwlr_output_head_v1_send_adaptive_sync(head_resource,
				ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_ENABLED);
		} else {
			zwlr_output_head_v1_send_adaptive_sync(head_resource,
				ZWLR_OUTPUT_HEAD_V1_ADAPTIVE_SYNC_STATE_DISABLED);
		}
	}
}

static void head_handle_resource_destroy(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
}

static void head_handle_release(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zwlr_output_head_v1_interface head_impl = {
	.release = head_handle_release,
};

static void manager_send_head(struct wyo_output_manager_v1 *manager,
		struct wyo_output_head_v1 *head, struct wl_resource *manager_resource) {
	struct wyo_output *output = head->state.output;

	struct wl_client *client = wl_resource_get_client(manager_resource);
	uint32_t version = wl_resource_get_version(manager_resource);
	struct wl_resource *head_resource = wl_resource_create(client,
		&zwlr_output_head_v1_interface, version, 0);
	if (head_resource == NULL) {
		wl_resource_post_no_memory(manager_resource);
		return;
	}
	wl_resource_set_implementation(head_resource, &head_impl, head,
		head_handle_resource_destroy);
	wl_list_insert(&head->resources, wl_resource_get_link(head_resource));

	zwlr_output_manager_v1_send_head(manager_resource, head_resource);

	if (output->name) {
		zwlr_output_head_v1_send_name(head_resource, output->name);
	}
	zwlr_output_head_v1_send_description(head_resource,
		output->description ? output->description : "Unknown");

	if (output->phys_width > 0 && output->phys_height > 0) {
		zwlr_output_head_v1_send_physical_size(head_resource,
			output->phys_width, output->phys_height);
	}

	if (version >= ZWLR_OUTPUT_HEAD_V1_MAKE_SINCE_VERSION && output->make != NULL) {
		zwlr_output_head_v1_send_make(head_resource, output->make);
	}
	if (version >= ZWLR_OUTPUT_HEAD_V1_MODEL_SINCE_VERSION && output->model != NULL) {
		zwlr_output_head_v1_send_model(head_resource, output->model);
	}
	if (version >= ZWLR_OUTPUT_HEAD_V1_SERIAL_NUMBER_SINCE_VERSION && output->serial != NULL) {
		zwlr_output_head_v1_send_serial_number(head_resource, output->serial);
	}

	struct wyo_output_mode *mode;
	wl_list_for_each(mode, &output->modes, link) {
		head_send_mode(head, head_resource, mode);
	}

	if (head->state.mode == NULL && head->state.enabled) {
		// Output doesn't have a fixed mode set. Send a virtual one.
		head_send_mode(head, head_resource, NULL);
	}

	head_send_state(head, head_resource, HEAD_STATE_ALL);
}

// Compute state that has changed and sends it to all clients. Then writes the
// new state to the head.
static bool manager_update_head(struct wyo_output_manager_v1 *manager,
		struct wyo_output_head_v1 *head,
		struct wyo_output_head_v1_state *next) {
	struct wyo_output_head_v1_state *current = &head->state;

	uint32_t state = 0;
	if (current->enabled != next->enabled) {
		state |= HEAD_STATE_ENABLED;
	}
	if (current->mode != next->mode) {
		state |= HEAD_STATE_MODE;
	}
	if (current->custom_mode.width != next->custom_mode.width ||
			current->custom_mode.height != next->custom_mode.height ||
			current->custom_mode.refresh != next->custom_mode.refresh) {
		state |= HEAD_STATE_MODE;
	}
	if (current->x != next->x || current->y != next->y) {
		state |= HEAD_STATE_POSITION;
	}
	if (current->transform != next->transform) {
		state |= HEAD_STATE_TRANSFORM;
	}
	if (current->scale != next->scale) {
		state |= HEAD_STATE_SCALE;
	}
	if (current->adaptive_sync_enabled != next->adaptive_sync_enabled) {
		state |= HEAD_STATE_ADAPTIVE_SYNC;
	}

	// If  a mode was added to wyo_output.modes we need to add the new mode
	// to the wyo_output_head
	struct wyo_output_mode *mode;
	wl_list_for_each(mode, &head->state.output->modes, link) {
		bool found = false;
		struct wl_resource *mode_resource;
		wl_resource_for_each(mode_resource, &head->mode_resources) {
			if (mode_from_resource(mode_resource) == mode) {
				found = true;
				break;
			}
		}
		if (!found) {
			struct wl_resource *resource;
			wl_resource_for_each(resource, &head->resources) {
				head_send_mode(head, resource, mode);
			}
		}
	}

	if (next->mode == NULL && next->enabled && !head_has_custom_mode_resources(head)) {
		struct wl_resource *resource;
		wl_resource_for_each(resource, &head->resources) {
			head_send_mode(head, resource, NULL);
		}
	} else if (next->mode != NULL) {
		head_destroy_custom_mode_resources(head);
	}

	if (state != 0) {
		*current = *next;

		struct wl_resource *resource;
		wl_resource_for_each(resource, &head->resources) {
			head_send_state(head, resource, state);
		}
	}

	return state != 0;
}

void wyo_output_manager_v1_set_configuration(
		struct wyo_output_manager_v1 *manager,
		struct wyo_output_configuration_v1 *config) {
	bool changed = manager->current_configuration_dirty;

	// Either update or destroy existing heads
	struct wyo_output_head_v1 *existing_head, *head_tmp;
	wl_list_for_each_safe(existing_head, head_tmp, &manager->heads, link) {
		struct wyo_output_configuration_head_v1 *updated_head =
			configuration_get_head(config, existing_head->state.output);
		if (updated_head != NULL) {
			changed |= manager_update_head(manager,
				existing_head, &updated_head->state);
			config_head_destroy(updated_head);
		} else {
			head_destroy(existing_head);
			changed = true;
		}
	}

	// Heads remaining in `config` are new heads

	// Move new heads to current config
	struct wyo_output_configuration_head_v1 *config_head, *config_head_tmp;
	wl_list_for_each_safe(config_head, config_head_tmp, &config->heads, link) {
		struct wyo_output_head_v1 *head =
			head_create(manager, config_head->state.output);
		if (head == NULL) {
			fprintf(stderr, "Allocation failed");
			continue;
		}

		head->state = config_head->state;

		struct wl_resource *manager_resource;
		wl_resource_for_each(manager_resource, &manager->resources) {
			manager_send_head(manager, head, manager_resource);
		}

		changed = true;
	}

	wyo_output_configuration_v1_destroy(config);

	if (!changed) {
		return;
	}

	manager->serial = wl_display_next_serial(manager->display);
	struct wl_resource *manager_resource;
	wl_resource_for_each(manager_resource, &manager->resources) {
		zwlr_output_manager_v1_send_done(manager_resource,
			manager->serial);
	}
	manager->current_configuration_dirty = false;
}

void wyo_output_head_v1_state_apply(
		const struct wyo_output_head_v1_state *head_state,
		struct wyo_output_state *output_state) {
	wyo_output_state_set_enabled(output_state, head_state->enabled);

	if (!head_state->enabled) {
		return;
	}

	if (head_state->mode != NULL) {
		wyo_output_state_set_mode(output_state, head_state->mode);
	} else {
		wyo_output_state_set_custom_mode(output_state,
			head_state->custom_mode.width,
			head_state->custom_mode.height,
			head_state->custom_mode.refresh);
	}

	wyo_output_state_set_scale(output_state, head_state->scale);
	wyo_output_state_set_transform(output_state, head_state->transform);
	wyo_output_state_set_adaptive_sync_enabled(output_state,
		head_state->adaptive_sync_enabled);
}

struct wlr_backend_output_state *wyo_output_configuration_v1_build_state(
		const struct wyo_output_configuration_v1 *config, size_t *states_len) {
	*states_len = wl_list_length(&config->heads);
	struct wlr_backend_output_state *states = calloc(*states_len, sizeof(states[0]));
	if (states == NULL) {
		return NULL;
	}

	size_t i = 0;
	const struct wyo_output_configuration_head_v1 *config_head;
	wl_list_for_each(config_head, &config->heads, link) {
		struct wlr_backend_output_state *state = &states[i];
		i++;

		state->output = (struct wlr_output *)config_head->state.output;
		wyo_output_state_init((struct wyo_output_state *)&state->base);
		wyo_output_head_v1_state_apply(&config_head->state, (struct wyo_output_state *)&state->base);
	}

	return states;
}

#pragma GCC diagnostic pop

/* Output core, layout and cursor, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define OUTPUT_VERSION 4

static void send_geometry(struct wl_resource *resource) {
	struct wyo_output *output = wyo_output_from_resource(resource);
	wl_output_send_geometry(resource, 0, 0,
		output->phys_width, output->phys_height, output->subpixel,
		"Unknown", "Unknown", output->transform);
}

static void send_current_mode(struct wl_resource *resource) {
	struct wyo_output *output = wyo_output_from_resource(resource);
	if (output->current_mode != NULL) {
		struct wyo_output_mode *mode = output->current_mode;
		wl_output_send_mode(resource, WL_OUTPUT_MODE_CURRENT,
			mode->width, mode->height, mode->refresh);
	} else {
		// Output has no mode
		wl_output_send_mode(resource, WL_OUTPUT_MODE_CURRENT, output->width,
			output->height, output->refresh);
	}
}

static void send_scale(struct wl_resource *resource) {
	struct wyo_output *output = wyo_output_from_resource(resource);
	uint32_t version = wl_resource_get_version(resource);
	if (version >= WL_OUTPUT_SCALE_SINCE_VERSION) {
		wl_output_send_scale(resource, (uint32_t)ceil(output->scale));
	}
}

static void send_name(struct wl_resource *resource) {
	struct wyo_output *output = wyo_output_from_resource(resource);
	uint32_t version = wl_resource_get_version(resource);
	if (version >= WL_OUTPUT_NAME_SINCE_VERSION && output->name) {
		wl_output_send_name(resource, output->name);
	}
}

static void send_description(struct wl_resource *resource) {
	struct wyo_output *output = wyo_output_from_resource(resource);
	uint32_t version = wl_resource_get_version(resource);
	if (output->description != NULL &&
			version >= WL_OUTPUT_DESCRIPTION_SINCE_VERSION) {
		wl_output_send_description(resource, output->description);
	}
}

static void send_done(struct wl_resource *resource) {
	uint32_t version = wl_resource_get_version(resource);
	if (version >= WL_OUTPUT_DONE_SINCE_VERSION) {
		wl_output_send_done(resource);
	}
}

static void output_handle_resource_destroy_core(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
}

static void output_handle_release(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wl_output_interface output_impl = {
	.release = output_handle_release,
};

static void output_bind(struct wl_client *wl_client, void *data,
		uint32_t version, uint32_t id) {
	// `output` can be NULL if the output global is being destroyed
	struct wyo_output *output = data;

	struct wl_resource *resource = wl_resource_create(wl_client,
		&wl_output_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}
	wl_resource_set_implementation(resource, &output_impl, output,
		output_handle_resource_destroy_core);

	if (output == NULL) {
		wl_list_init(wl_resource_get_link(resource));
		return;
	}

	wl_list_insert(&output->resources, wl_resource_get_link(resource));

	send_geometry(resource);
	send_current_mode(resource);
	send_scale(resource);
	send_name(resource);
	send_description(resource);
	send_done(resource);

	struct wyo_output_event_bind evt = {
		.output = output,
		.resource = resource,
	};

	wl_signal_emit_mutable(&output->events.bind, &evt);
}

static void handle_display_destroy_core(struct wl_listener *listener, void *data) {
	struct wyo_output *output = wl_container_of(listener, output, display_destroy);
	wyo_output_destroy_global(output);
}

void wyo_output_create_global(struct wyo_output *output, struct wl_display *display) {
	if (output->global != NULL) {
		return;
	}

	output->global = wl_global_create(display,
		&wl_output_interface, OUTPUT_VERSION, output, output_bind);
	if (output->global == NULL) {
		fprintf(stderr, "Failed to allocate wl_output global");
		return;
	}

	wl_list_remove(&output->display_destroy.link);
	wl_display_add_destroy_listener(display, &output->display_destroy);
}

void wyo_output_destroy_global(struct wyo_output *output) {
	if (output->global == NULL) {
		return;
	}

	// Make all output resources inert
	struct wl_resource *resource, *tmp;
	wl_resource_for_each_safe(resource, tmp, &output->resources) {
		wl_resource_set_user_data(resource, NULL);
		wl_list_remove(wl_resource_get_link(resource));
		wl_list_init(wl_resource_get_link(resource));
	}

	wl_list_remove(&output->display_destroy.link);
	wl_list_init(&output->display_destroy.link);

	wyo_global_destroy_safe(output->global);
	output->global = NULL;
}

static void schedule_done_handle_idle_timer(void *data) {
	struct wyo_output *output = data;
	output->idle_done = NULL;

	struct wl_resource *resource;
	wl_resource_for_each(resource, &output->resources) {
		send_done(resource);
	}
}

void wyo_output_schedule_done(struct wyo_output *output) {
	if (output->idle_done != NULL) {
		return; // Already scheduled
	}

	output->idle_done = wl_event_loop_add_idle(output->event_loop,
		schedule_done_handle_idle_timer, output);
}

struct wyo_output *wyo_output_from_resource(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wl_output_interface,
		&output_impl));
	return wl_resource_get_user_data(resource);
}

void wyo_output_set_name(struct wyo_output *output, const char *name) {
	assert(output->global == NULL);

	char *copy = name ? strdup(name) : NULL;
	if (name && !copy) {
		return;
	}
	free(output->name);
	output->name = copy;
}

void wyo_output_set_description(struct wyo_output *output, const char *desc) {
	if (output->description != NULL && desc != NULL &&
			strcmp(output->description, desc) == 0) {
		return;
	}

	char *copy = NULL;
	if (desc != NULL) {
		copy = strdup(desc);
		if (!copy) {
			return;
		}
	}
	free(output->description);
	output->description = copy;

	struct wl_resource *resource;
	wl_resource_for_each(resource, &output->resources) {
		send_description(resource);
	}
	wyo_output_schedule_done(output);

	wl_signal_emit_mutable(&output->events.description, output);
}

static void output_apply_state(struct wyo_output *output,
		const struct wyo_output_state *state) {
	if (state->committed & WYO_OUTPUT_STATE_RENDER_FORMAT) {
		output->render_format = state->render_format;
	}

	if (state->committed & WYO_OUTPUT_STATE_SUBPIXEL) {
		output->subpixel = state->subpixel;
	}

	if (state->committed & WYO_OUTPUT_STATE_ENABLED) {
		output->enabled = state->enabled;
	}

	bool scale_updated = state->committed & WYO_OUTPUT_STATE_SCALE;
	if (scale_updated) {
		output->scale = state->scale;
	}

	if (state->committed & WYO_OUTPUT_STATE_TRANSFORM) {
		output->transform = state->transform;
	}

	if (state->committed & WYO_OUTPUT_STATE_IMAGE_DESCRIPTION) {
		if (state->image_description != NULL) {
			output->image_description_value = *state->image_description;
			output->image_description = &output->image_description_value;
		} else {
			output->image_description = NULL;
		}

		struct wyo_output_cursor *output_cursor;
		wl_list_for_each(output_cursor, &output->cursors, link) {
			output_cursor_refresh_color_transform(output_cursor, output->image_description);
		}
	}

	if (state->committed & WYO_OUTPUT_STATE_COLOR_TRANSFORM) {
		wyo_color_transform_unref(output->color_transform);
		if (state->color_transform != NULL) {
			output->color_transform = wyo_color_transform_ref(state->color_transform);
		} else {
			output->color_transform = NULL;
		}
	}

	bool geometry_updated = state->committed &
		(WYO_OUTPUT_STATE_MODE | WYO_OUTPUT_STATE_TRANSFORM |
		WYO_OUTPUT_STATE_SUBPIXEL);

	// Destroy the swapchains when an output is disabled
	if ((state->committed & WYO_OUTPUT_STATE_ENABLED) && !state->enabled) {
		wyo_swapchain_destroy(output->swapchain);
		output->swapchain = NULL;
		wyo_swapchain_destroy(output->cursor_swapchain);
		output->cursor_swapchain = NULL;
	}

	if (state->committed & WYO_OUTPUT_STATE_LAYERS) {
		for (size_t i = 0; i < state->layers_len; i++) {
			struct wyo_output_layer_state *layer_state = &state->layers[i];
			struct wyo_output_layer *layer = layer_state->layer;

			// Commit layer ordering
			wl_list_remove(&layer->link);
			wl_list_insert(output->layers.prev, &layer->link);

			// Commit layer state
			layer->src_box = layer_state->src_box;
			layer->dst_box = layer_state->dst_box;
		}
	}

	bool mode_updated = false;
	if (state->committed & WYO_OUTPUT_STATE_MODE) {
		int width = 0, height = 0, refresh = 0;
		switch (state->mode_type) {
		case WYO_OUTPUT_STATE_MODE_FIXED:;
			struct wyo_output_mode *mode = state->mode;
			output->current_mode = mode;
			if (mode != NULL) {
				width = mode->width;
				height = mode->height;
				refresh = mode->refresh;
			}
			break;
		case WYO_OUTPUT_STATE_MODE_CUSTOM:
			output->current_mode = NULL;
			width = state->custom_mode.width;
			height = state->custom_mode.height;
			refresh = state->custom_mode.refresh;
			break;
		}

		if (output->width != width || output->height != height ||
				output->refresh != refresh) {
			output->width = width;
			output->height = height;

			output->refresh = refresh;

			if (output->swapchain != NULL &&
					(output->swapchain->width != output->width ||
					output->swapchain->height != output->height)) {
				wyo_swapchain_destroy(output->swapchain);
				output->swapchain = NULL;
			}

			mode_updated = true;
		}
	}

	if (geometry_updated || scale_updated || mode_updated) {
		struct wl_resource *resource;
		wl_resource_for_each(resource, &output->resources) {
			if (mode_updated) {
				send_current_mode(resource);
			}
			if (geometry_updated) {
				send_geometry(resource);
			}
			if (scale_updated) {
				send_scale(resource);
			}
		}
		wyo_output_schedule_done(output);
	}
}

void wyo_output_init(struct wyo_output *output, struct wlr_backend *backend,
		const struct wyo_output_impl *impl, struct wl_event_loop *event_loop,
		const struct wyo_output_state *state) {
	assert(impl->commit);
	if (impl->set_cursor || impl->move_cursor) {
		assert(impl->set_cursor && impl->move_cursor);
	}

	*output = (struct wyo_output){
		.backend = backend,
		.impl = impl,
		.event_loop = event_loop,
		.render_format = DRM_FORMAT_XRGB8888,
		.transform = WL_OUTPUT_TRANSFORM_NORMAL,
		.scale = 1,
		.commit_seq = 0,
	};

	wl_list_init(&output->modes);
	wl_list_init(&output->cursors);
	wl_list_init(&output->layers);
	wl_list_init(&output->resources);

	wl_signal_init(&output->events.frame);
	wl_signal_init(&output->events.damage);
	wl_signal_init(&output->events.needs_frame);
	wl_signal_init(&output->events.precommit);
	wl_signal_init(&output->events.commit);
	wl_signal_init(&output->events.present);
	wl_signal_init(&output->events.bind);
	wl_signal_init(&output->events.description);
	wl_signal_init(&output->events.request_state);
	wl_signal_init(&output->events.destroy);

	output->software_cursor_locks = wyo_output_env_parse_bool("WLR_NO_HARDWARE_CURSORS");
	if (output->software_cursor_locks) {
		fprintf(stderr, "WLR_NO_HARDWARE_CURSORS set, forcing software cursors");
	}

	wyo_addon_set_init(&output->addons);

	wl_list_init(&output->display_destroy.link);
	output->display_destroy.notify = handle_display_destroy_core;

	if (state) {
		output_apply_state(output, state);
	}
}

void wyo_output_finish(struct wyo_output *output) {
	wl_signal_emit_mutable(&output->events.destroy, output);
	wyo_addon_set_finish(&output->addons);

	assert(wl_list_empty(&output->events.frame.listener_list));
	assert(wl_list_empty(&output->events.damage.listener_list));
	assert(wl_list_empty(&output->events.needs_frame.listener_list));
	assert(wl_list_empty(&output->events.precommit.listener_list));
	assert(wl_list_empty(&output->events.commit.listener_list));
	assert(wl_list_empty(&output->events.present.listener_list));
	assert(wl_list_empty(&output->events.bind.listener_list));
	assert(wl_list_empty(&output->events.description.listener_list));
	assert(wl_list_empty(&output->events.request_state.listener_list));
	assert(wl_list_empty(&output->events.destroy.listener_list));

	wyo_output_destroy_global(output);

	wl_list_remove(&output->display_destroy.link);

	// The backend is responsible for free-ing the list of modes

	struct wyo_output_cursor *cursor, *tmp_cursor;
	wl_list_for_each_safe(cursor, tmp_cursor, &output->cursors, link) {
		wyo_output_cursor_destroy(cursor);
	}

	struct wyo_output_layer *layer, *tmp_layer;
	wl_list_for_each_safe(layer, tmp_layer, &output->layers, link) {
		wyo_output_layer_destroy(layer);
	}

	wyo_swapchain_destroy(output->cursor_swapchain);
	wyo_buffer_unlock(output->cursor_front_buffer);
	wyo_color_transform_unref(output->color_transform);

	wyo_swapchain_destroy(output->swapchain);

	if (output->idle_frame != NULL) {
		wl_event_source_remove(output->idle_frame);
	}

	if (output->idle_done != NULL) {
		wl_event_source_remove(output->idle_done);
	}

	free(output->name);
	free(output->description);
	free(output->make);
	free(output->model);
	free(output->serial);
}

void wyo_output_destroy(struct wyo_output *output) {
	if (!output) {
		return;
	}

	if (output->impl && output->impl->destroy) {
		output->impl->destroy(output);
	} else {
		wyo_output_finish(output);
		free(output);
	}
}

void wyo_output_transformed_resolution(struct wyo_output *output,
		int *width, int *height) {
	if (output->transform % 2 == 0) {
		*width = output->width;
		*height = output->height;
	} else {
		*width = output->height;
		*height = output->width;
	}
}

void wyo_output_effective_resolution(struct wyo_output *output,
		int *width, int *height) {
	wyo_output_transformed_resolution(output, width, height);
	*width /= output->scale;
	*height /= output->scale;
}

struct wyo_output_mode *wyo_output_preferred_mode(struct wyo_output *output) {
	if (wl_list_empty(&output->modes)) {
		return NULL;
	}

	struct wyo_output_mode *mode;
	wl_list_for_each(mode, &output->modes, link) {
		if (mode->preferred) {
			return mode;
		}
	}

	// No preferred mode, choose the first one
	return wl_container_of(output->modes.next, mode, link);
}

void output_pending_resolution(struct wyo_output *output,
		const struct wyo_output_state *state, int *width, int *height) {
	if (state->committed & WYO_OUTPUT_STATE_MODE) {
		switch (state->mode_type) {
		case WYO_OUTPUT_STATE_MODE_FIXED:
			*width = state->mode->width;
			*height = state->mode->height;
			return;
		case WYO_OUTPUT_STATE_MODE_CUSTOM:
			*width = state->custom_mode.width;
			*height = state->custom_mode.height;
			return;
		}
		// Corrupted state (mode_type out of range): fall back to the
		// output size instead of aborting the compositor.
		static bool warned;
		if (!warned) {
			warned = true;
			fprintf(stderr, "wyoWM: invalid mode_type %d in output state, using output size\n",
				(int)state->mode_type);
		}
		*width = output->width;
		*height = output->height;
		return;
	} else {
		*width = output->width;
		*height = output->height;
	}
}

bool output_pending_enabled(struct wyo_output *output,
		const struct wyo_output_state *state) {
	if (state->committed & WYO_OUTPUT_STATE_ENABLED) {
		return state->enabled;
	}
	return output->enabled;
}

const struct wyo_output_image_description *output_pending_image_description(
		struct wyo_output *output, const struct wyo_output_state *state) {
	if (state->committed & WYO_OUTPUT_STATE_IMAGE_DESCRIPTION) {
		return state->image_description;
	}
	return output->image_description;
}

/**
 * Compare a struct wyo_output_state with the current state of a struct
 * wyo_output.
 *
 * Returns a bitfield of the unchanged fields.
 *
 * Some fields are not checked: damage always changes in-between frames, the
 * contents of the buffer might have changed, etc.
 */
static uint32_t output_compare_state(struct wyo_output *output,
		const struct wyo_output_state *state) {
	uint32_t fields = 0;
	if (state->committed & WYO_OUTPUT_STATE_MODE) {
		bool unchanged = false;
		switch (state->mode_type) {
		case WYO_OUTPUT_STATE_MODE_FIXED:
			unchanged = output->current_mode == state->mode;
			break;
		case WYO_OUTPUT_STATE_MODE_CUSTOM:
			unchanged = output->width == state->custom_mode.width &&
				output->height == state->custom_mode.height &&
				output->refresh == state->custom_mode.refresh;
			break;
		}
		if (unchanged) {
			fields |= WYO_OUTPUT_STATE_MODE;
		}
	}
	if ((state->committed & WYO_OUTPUT_STATE_ENABLED) && output->enabled == state->enabled) {
		fields |= WYO_OUTPUT_STATE_ENABLED;
	}
	if ((state->committed & WYO_OUTPUT_STATE_SCALE) && output->scale == state->scale) {
		fields |= WYO_OUTPUT_STATE_SCALE;
	}
	if ((state->committed & WYO_OUTPUT_STATE_TRANSFORM) &&
			output->transform == state->transform) {
		fields |= WYO_OUTPUT_STATE_TRANSFORM;
	}
	if (state->committed & WYO_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED) {
		bool enabled =
			output->adaptive_sync_status != WYO_OUTPUT_ADAPTIVE_SYNC_DISABLED;
		if (enabled == state->adaptive_sync_enabled) {
			fields |= WYO_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED;
		}
	}
	if ((state->committed & WYO_OUTPUT_STATE_RENDER_FORMAT) &&
			output->render_format == state->render_format) {
		fields |= WYO_OUTPUT_STATE_RENDER_FORMAT;
	}
	if ((state->committed & WYO_OUTPUT_STATE_SUBPIXEL) &&
			output->subpixel == state->subpixel) {
		fields |= WYO_OUTPUT_STATE_SUBPIXEL;
	}
	if ((state->committed & WYO_OUTPUT_STATE_COLOR_TRANSFORM) &&
			output->color_transform == state->color_transform) {
		fields |= WYO_OUTPUT_STATE_COLOR_TRANSFORM;
	}
	return fields;
}

static bool output_basic_test(struct wyo_output *output,
		const struct wyo_output_state *state) {
	if (state->committed & WYO_OUTPUT_STATE_BUFFER) {
		struct wlr_fbox src_box;
		output_state_get_buffer_src_box(state, &src_box);

		// Source box must be contained within the buffer
		if (src_box.x < 0.0 || src_box.y < 0.0 ||
				src_box.x + src_box.width > state->buffer->width ||
				src_box.y + src_box.height > state->buffer->height) {
			fprintf(stderr, "Tried to commit with invalid buffer_src_box");
			return false;
		}

		// Source box must not be empty (but it can be smaller than 1 pixel,
		// some DRM devices support sub-pixel crops)
		if (wyo_fbox_empty(&src_box)) {
			fprintf(stderr, "Tried to commit with an empty buffer_src_box");
			return false;
		}

		// Destination box cannot be entirely off-screen (but it also doesn't
		// have to be entirely on-screen).  This also checks the dst box is
		// not empty.
		int pending_width, pending_height;
		output_pending_resolution(output, state, &pending_width, &pending_height);
		struct wlr_box output_box = {
			.width = pending_width,
			.height = pending_height
		};
		struct wlr_box dst_box;
		output_state_get_buffer_dst_box(state, &dst_box);
		if (!wyo_box_intersection(&output_box, &output_box, &dst_box)) {
			fprintf(stderr, "Primary buffer is entirely off-screen or 0-sized");
			return false;
		}
	} else {
		if (state->tearing_page_flip) {
			fprintf(stderr, "Tried to commit a tearing page flip without a buffer");
			return false;
		}
		if (state->committed & WYO_OUTPUT_STATE_WAIT_TIMELINE) {
			fprintf(stderr, "Tried to set wait timeline without a buffer");
			return false;
		}
		if (state->committed & WYO_OUTPUT_STATE_SIGNAL_TIMELINE) {
			fprintf(stderr, "Tried to set signal timeline without a buffer");
			return false;
		}
	}

	if (state->committed & WYO_OUTPUT_STATE_RENDER_FORMAT) {
		struct wlr_allocator *allocator = output->allocator;
		assert(allocator != NULL);

		const struct wlr_drm_format_set *display_formats =
			wyo_output_get_primary_formats(output, allocator->buffer_caps);
		struct wlr_drm_format format = {0};
		if (!output_pick_format(output, display_formats, &format, state->render_format)) {
			fprintf(stderr, "Failed to pick primary buffer format for output");
			return false;
		}

		wyo_drm_format_finish(&format);
	}

	bool enabled = output_pending_enabled(output, state);

	if (enabled && (state->committed & (WYO_OUTPUT_STATE_ENABLED |
			WYO_OUTPUT_STATE_MODE))) {
		int pending_width, pending_height;
		output_pending_resolution(output, state,
			&pending_width, &pending_height);
		if (pending_width == 0 || pending_height == 0) {
			fprintf(stderr, "Tried to enable an output with a zero mode");
			return false;
		}
	}

	const struct {
		enum wyo_output_state_field field;
		const char *name;
	} needs_enabled[] = {
		{ WYO_OUTPUT_STATE_BUFFER, "buffer" },
		{ WYO_OUTPUT_STATE_MODE, "mode" },
		{ WYO_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED, "adaptive sync" },
		{ WYO_OUTPUT_STATE_RENDER_FORMAT, "render format" },
		{ WYO_OUTPUT_STATE_SUBPIXEL, "subpixel" },
		{ WYO_OUTPUT_STATE_COLOR_TRANSFORM, "color transform" },
		{ WYO_OUTPUT_STATE_IMAGE_DESCRIPTION, "image description" },
	};
	if (!enabled) {
		for (size_t i = 0; i < sizeof(needs_enabled) / sizeof(needs_enabled[0]); i++) {
			if (state->committed & needs_enabled[i].field) {
				fprintf(stderr, "Tried to set %s on a disabled output", needs_enabled[i].name);
				return false;
			}
		}
	}

	if (state->committed & WYO_OUTPUT_STATE_LAYERS) {
		if (state->layers_len != (size_t)wl_list_length(&output->layers)) {
			fprintf(stderr, "All output layers must be specified in wyo_output_state.layers");
			return false;
		}

		for (size_t i = 0; i < state->layers_len; i++) {
			state->layers[i].accepted = false;
		}
	}

	if ((state->committed & (WYO_OUTPUT_STATE_WAIT_TIMELINE | WYO_OUTPUT_STATE_SIGNAL_TIMELINE)) &&
			!output->backend->features.timeline) {
		fprintf(stderr, "Wait/signal timelines are not supported for this output");
		return false;
	}

	if ((state->committed & WYO_OUTPUT_STATE_IMAGE_DESCRIPTION) &&
			state->image_description != NULL) {
		if (!(output->supported_primaries & state->image_description->primaries)) {
			fprintf(stderr, "Unsupported image description primaries");
			return false;
		}
		if (!(output->supported_transfer_functions & state->image_description->transfer_function)) {
			fprintf(stderr, "Unsupported image description transfer function");
			return false;
		}
	}

	return true;
}

bool wyo_output_test_state(struct wyo_output *output,
		const struct wyo_output_state *state) {
	uint32_t unchanged = output_compare_state(output, state);

	// Create a shallow copy of the state with only the fields which have been
	// changed and potentially a new buffer.
	struct wyo_output_state copy = *state;
	copy.committed &= ~unchanged;

	if (!output_basic_test(output, &copy)) {
		return false;
	}
	if (!output->impl->test) {
		return true;
	}

	bool new_back_buffer = false;
	if (!output_ensure_buffer(output, &copy, &new_back_buffer)) {
		return false;
	}

	bool success = output->impl->test(output, &copy);
	if (new_back_buffer) {
		wyo_buffer_unlock(copy.buffer);
	}
	return success;
}

bool output_prepare_commit(struct wyo_output *output, const struct wyo_output_state *state) {
	if (!output_basic_test(output, state)) {
		fprintf(stderr, "Basic output test failed for %s", output->name);
		return false;
	}

	if ((state->committed & WYO_OUTPUT_STATE_BUFFER) &&
			output->idle_frame != NULL) {
		wl_event_source_remove(output->idle_frame);
		output->idle_frame = NULL;
	}

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);

	struct wyo_output_event_precommit pre_event = {
		.output = output,
		.when = now,
		.state = state,
	};
	wl_signal_emit_mutable(&output->events.precommit, &pre_event);

	return true;
}

void output_apply_commit(struct wyo_output *output, const struct wyo_output_state *state) {
	output->commit_seq++;

	if (output_pending_enabled(output, state)) {
		output->frame_pending = true;
		output->needs_frame = false;
	}

	output_apply_state(output, state);
}

void output_send_commit_event(struct wyo_output *output, const struct wyo_output_state *state) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	struct wyo_output_event_commit event = {
		.output = output,
		.when = now,
		.state = state,
	};
	wl_signal_emit_mutable(&output->events.commit, &event);
}

bool wyo_output_commit_state(struct wyo_output *output,
		const struct wyo_output_state *state) {
	uint32_t unchanged = output_compare_state(output, state);

	// Create a shallow copy of the state with only the fields which have been
	// changed and potentially a new buffer.
	struct wyo_output_state pending = *state;
	pending.committed &= ~unchanged;

	if (!output_basic_test(output, &pending)) {
		fprintf(stderr, "Basic output test failed for %s", output->name);
		return false;
	}

	bool new_back_buffer = false;
	if (!output_ensure_buffer(output, &pending, &new_back_buffer)) {
		return false;
	}

	if (!output_prepare_commit(output, &pending)) {
		return false;
	}

	if (!output->impl->commit(output, &pending)) {
		if (new_back_buffer) {
			wyo_buffer_unlock(pending.buffer);
		}
		return false;
	}

	output_apply_commit(output, &pending);
	output_send_commit_event(output, &pending);

	if (new_back_buffer) {
		wyo_buffer_unlock(pending.buffer);
	}

	return true;
}

void wyo_output_send_frame(struct wyo_output *output) {
	output->frame_pending = false;
	if (output->enabled) {
		wl_signal_emit_mutable(&output->events.frame, output);
	}
}

static void schedule_frame_handle_idle_timer(void *data) {
	struct wyo_output *output = data;
	output->idle_frame = NULL;
	if (!output->frame_pending) {
		wyo_output_send_frame(output);
	}
}

void wyo_output_schedule_frame(struct wyo_output *output) {
	// Make sure the compositor commits a new frame. This is necessary to make
	// clients which ask for frame callbacks without submitting a new buffer
	// work.
	wyo_output_update_needs_frame(output);

	if (output->frame_pending || output->idle_frame != NULL) {
		return;
	}

	// We're using an idle timer here in case a buffer swap happens right after
	// this function is called
	output->idle_frame = wl_event_loop_add_idle(output->event_loop,
		schedule_frame_handle_idle_timer, output);
}

void wyo_output_send_present(struct wyo_output *output,
		struct wyo_output_event_present *event) {
	assert(event);
	event->output = output;

	if (event->presented && (event->when.tv_sec == 0 && event->when.tv_nsec == 0)) {
		if (clock_gettime(CLOCK_MONOTONIC, &event->when) != 0) {
			fprintf(stderr, "failed to send output present event: "
				"failed to read clock");
			return;
		}
	}

	wl_signal_emit_mutable(&output->events.present, event);
}

struct deferred_present_event {
	struct wyo_output *output;
	struct wl_event_source *idle_source;
	struct wyo_output_event_present event;
	struct wl_listener output_destroy;
};

static void deferred_present_event_destroy(struct deferred_present_event *deferred) {
	wl_list_remove(&deferred->output_destroy.link);
	free(deferred);
}

static void deferred_present_event_handle_idle(void *data) {
	struct deferred_present_event *deferred = data;
	wyo_output_send_present(deferred->output, &deferred->event);
	deferred_present_event_destroy(deferred);
}

static void deferred_present_event_handle_output_destroy(struct wl_listener *listener, void *data) {
	struct deferred_present_event *deferred = wl_container_of(listener, deferred, output_destroy);
	wl_event_source_remove(deferred->idle_source);
	deferred_present_event_destroy(deferred);
}

void output_defer_present(struct wyo_output *output, struct wyo_output_event_present event) {
	struct deferred_present_event *deferred = calloc(1, sizeof(*deferred));
	if (!deferred) {
		return;
	}
	*deferred = (struct deferred_present_event){
		.output = output,
		.event = event,
	};
	deferred->output_destroy.notify = deferred_present_event_handle_output_destroy;
	wl_signal_add(&output->events.destroy, &deferred->output_destroy);

	deferred->idle_source = wl_event_loop_add_idle(output->event_loop,
		deferred_present_event_handle_idle, deferred);
}

void output_state_get_buffer_src_box(const struct wyo_output_state *state,
		struct wlr_fbox *out) {
	out->x = state->buffer_src_box.x;
	out->y = state->buffer_src_box.y;
	// If the source box is unset then default to the whole buffer.
	if (state->buffer_src_box.width == 0.0 &&
			state->buffer_src_box.height == 0.0) {
		out->width = (double)state->buffer->width;
		out->height = (double)state->buffer->height;
	} else {
		out->width = state->buffer_src_box.width;
		out->height = state->buffer_src_box.height;
	}
}

void output_state_get_buffer_dst_box(const struct wyo_output_state *state,
		struct wlr_box *out) {
	out->x = state->buffer_dst_box.x;
	out->y = state->buffer_dst_box.y;
	// If the dst box is unset then default to source crop size (which itself
	// defaults to the whole buffer size if unset)
	if (state->buffer_dst_box.width == 0 &&
			state->buffer_dst_box.height == 0) {
		struct wlr_fbox src_box;
		output_state_get_buffer_src_box(state, &src_box);
		out->width = (int)src_box.width;
		out->height = (int)src_box.height;
	} else {
		out->width = state->buffer_dst_box.width;
		out->height = state->buffer_dst_box.height;
	}
}

void wyo_output_send_request_state(struct wyo_output *output,
		const struct wyo_output_state *state) {
	uint32_t unchanged = output_compare_state(output, state);
	struct wyo_output_state copy = *state;
	copy.committed &= ~unchanged;
	if (copy.committed == 0) {
		return;
	}

	struct wyo_output_event_request_state event = {
		.output = output,
		.state = &copy,
	};
	wl_signal_emit_mutable(&output->events.request_state, &event);
}

size_t wyo_output_get_gamma_size(struct wyo_output *output) {
	if (!output->impl->get_gamma_size) {
		return 0;
	}
	return output->impl->get_gamma_size(output);
}

void wyo_output_update_needs_frame(struct wyo_output *output) {
	if (output->needs_frame) {
		return;
	}
	output->needs_frame = true;
	wl_signal_emit_mutable(&output->events.needs_frame, output);
}

const struct wlr_drm_format_set *wyo_output_get_primary_formats(
		struct wyo_output *output, uint32_t buffer_caps) {
	if (!output->impl->get_primary_formats) {
		return NULL;
	}

	const struct wlr_drm_format_set *formats =
		output->impl->get_primary_formats(output, buffer_caps);
	if (formats == NULL) {
		fprintf(stderr, "Failed to get primary display formats");

		static const struct wlr_drm_format_set empty_format_set = {0};
		return &empty_format_set;
	}

	return formats;
}

bool wyo_output_is_direct_scanout_allowed(struct wyo_output *output) {
	if (output->attach_render_locks > 0) {
		fprintf(stderr, "Direct scan-out disabled by lock");
		return false;
	}

	// If the output has at least one software cursor, reject direct scan-out
	struct wyo_output_cursor *cursor;
	wl_list_for_each(cursor, &output->cursors, link) {
		if (cursor->enabled && cursor->visible &&
				cursor != output->hardware_cursor) {
			fprintf(stderr,
				"Direct scan-out disabled by software cursor");
			return false;
		}
	}

	return true;
}

bool wyo_output_init_render(struct wyo_output *output,
		struct wlr_allocator *allocator, struct wlr_renderer *renderer) {
	assert(allocator != NULL && renderer != NULL);

	if (!(output->backend->buffer_caps & allocator->buffer_caps)) {
		fprintf(stderr, "output backend and allocator buffer capabilities "
			"don't match");
		return false;
	} else if (!(renderer->render_buffer_caps & allocator->buffer_caps)) {
		fprintf(stderr, "renderer and allocator buffer capabilities "
			"don't match");
		return false;
	}

	wyo_swapchain_destroy(output->swapchain);
	output->swapchain = NULL;

	wyo_swapchain_destroy(output->cursor_swapchain);
	output->cursor_swapchain = NULL;

	output->allocator = allocator;
	output->renderer = renderer;

	return true;
}

static struct wlr_buffer *output_acquire_empty_buffer(struct wyo_output *output,
		const struct wyo_output_state *state) {
	assert(!(state->committed & WYO_OUTPUT_STATE_BUFFER));

	// wyo_output_configure_primary_swapchain() function will call
	// wyo_output_test_state(), which can call us again. This is dangerous: we
	// risk infinite recursion. However, a buffer will always be supplied in
	// wyo_output_test_state(), which will prevent us from being called.
	if (!wyo_output_configure_primary_swapchain(output, state,
			&output->swapchain)) {
		return NULL;
	}

	struct wlr_buffer *buffer = wyo_swapchain_acquire(output->swapchain);
	if (buffer == NULL) {
		return NULL;
	}

	struct wlr_render_pass *pass =
		wyo_renderer_begin_buffer_pass(output->renderer, buffer, NULL);
	if (pass == NULL) {
		wyo_buffer_unlock(buffer);
		return NULL;
	}

	wyo_render_pass_add_rect(pass, &(struct wlr_render_rect_options){
		.color = { 0, 0, 0, 0 },
		.blend_mode = WLR_RENDER_BLEND_MODE_NONE,
	});

	if (!wyo_render_pass_submit(pass)) {
		wyo_buffer_unlock(buffer);
		return NULL;
	}

	return buffer;
}

// This function may attach a new, empty buffer if necessary.
// If so, the new_back_buffer out parameter will be set to true.
bool output_ensure_buffer(struct wyo_output *output,
		struct wyo_output_state *state, bool *new_buffer) {
	assert(*new_buffer == false);

	// If we already have a buffer, we don't need to allocate a new one
	if (state->committed & WYO_OUTPUT_STATE_BUFFER) {
		return true;
	}

	// If the compositor hasn't called wyo_output_init_render(), they will use
	// their own logic to attach buffers
	if (output->renderer == NULL) {
		return true;
	}

	bool enabled = output->enabled;
	if (state->committed & WYO_OUTPUT_STATE_ENABLED) {
		enabled = state->enabled;
	}

	// If we're lighting up an output or changing its mode, make sure to
	// provide a new buffer
	bool needs_new_buffer = false;
	if ((state->committed & WYO_OUTPUT_STATE_ENABLED) && state->enabled) {
		needs_new_buffer = true;
	}
	if (state->committed & WYO_OUTPUT_STATE_MODE) {
		needs_new_buffer = true;
	}
	if (state->committed & WYO_OUTPUT_STATE_RENDER_FORMAT) {
		needs_new_buffer = true;
	}
	if (state->allow_reconfiguration && output->commit_seq == 0 && enabled) {
		// On first commit, require a new buffer if the compositor called a
		// mode-setting function, even if the mode won't change. This makes it
		// so the swapchain is created now.
		needs_new_buffer = true;
	}
	if (!needs_new_buffer) {
		return true;
	}

	fprintf(stderr, "Attaching empty buffer to output for modeset");
	struct wlr_buffer *buffer = output_acquire_empty_buffer(output, state);
	if (buffer == NULL) {
		return false;
	}

	*new_buffer = true;
	wyo_output_state_set_buffer(state, buffer);
	wyo_buffer_unlock(buffer);
	return true;
}

void wyo_output_lock_attach_render(struct wyo_output *output, bool lock) {
	if (lock) {
		++output->attach_render_locks;
	} else {
		assert(output->attach_render_locks > 0);
		--output->attach_render_locks;
	}
	fprintf(stderr, "%s direct scan-out on output '%s' (locks: %d)",
		lock ? "Disabling" : "Enabling", output->name,
		output->attach_render_locks);
}

bool output_pick_format(struct wyo_output *output,
		const struct wlr_drm_format_set *display_formats,
		struct wlr_drm_format *format, uint32_t fmt) {
	struct wlr_renderer *renderer = output->renderer;
	struct wlr_allocator *allocator = output->allocator;
	assert(renderer != NULL && allocator != NULL);

	const struct wlr_drm_format_set *render_formats =
		wyo_renderer_get_render_formats(renderer);
	if (render_formats == NULL) {
		fprintf(stderr, "Failed to get render formats");
		return false;
	}

	const struct wlr_drm_format *render_format =
		wyo_drm_format_set_get(render_formats, fmt);
	if (render_format == NULL) {
		fprintf(stderr, "Renderer doesn't support format 0x%"PRIX32, fmt);
		return false;
	}

	if (display_formats != NULL) {
		const struct wlr_drm_format *display_format =
			wyo_drm_format_set_get(display_formats, fmt);
		if (display_format == NULL) {
			fprintf(stderr, "Output doesn't support format 0x%"PRIX32, fmt);
			return false;
		}
		if (!wyo_drm_format_intersect(format, display_format, render_format)) {
			fprintf(stderr, "Failed to intersect display and render "
				"modifiers for format 0x%"PRIX32 " on output %s",
				fmt, output->name);
			return false;
		}
	} else {
		// The output can display any format
		if (!wyo_drm_format_copy(format, render_format)) {
			return false;
		}
	}

	if (format->len == 0) {
		wyo_drm_format_finish(format);
		fprintf(stderr, "Failed to pick output format");
		return false;
	}

	return true;
}

struct wlr_render_pass *wyo_output_begin_render_pass(struct wyo_output *output,
		struct wyo_output_state *state, struct wlr_buffer_pass_options *render_options) {
	if (!wyo_output_configure_primary_swapchain(output, state, &output->swapchain)) {
		return NULL;
	}

	struct wlr_buffer *buffer = wyo_swapchain_acquire(output->swapchain);
	if (buffer == NULL) {
		return NULL;
	}

	struct wlr_renderer *renderer = output->renderer;
	assert(renderer != NULL);
	struct wlr_render_pass *pass = wyo_renderer_begin_buffer_pass(renderer, buffer, render_options);
	if (pass == NULL) {
		return NULL;
	}

	wyo_output_state_set_buffer(state, buffer);
	wyo_buffer_unlock(buffer);
	return pass;
}

void wyo_output_state_init(struct wyo_output_state *state) {
	// Guard against a stray DF=1 (ABI violation by a driver/library):
	// the struct zeroing below compiles to rep stos, which would write
	// downwards and leave the state holding stale stack garbage.
	asm volatile("cld" ::: "memory");
	*state = (struct wyo_output_state){0};
	pixman_region32_init(&state->damage);
}

void wyo_output_state_finish(struct wyo_output_state *state) {
	wyo_buffer_unlock(state->buffer);
	// struct wlr_buffer is ref'counted, so the pointer may remain valid after
	// wyo_buffer_unlock(). Reset the field to NULL to ensure nobody mistakenly
	// reads it after output_state_finish().
	state->buffer = NULL;
	pixman_region32_fini(&state->damage);
	wyo_drm_syncobj_timeline_unref(state->wait_timeline);
	wyo_drm_syncobj_timeline_unref(state->signal_timeline);
	wyo_color_transform_unref(state->color_transform);
	free(state->image_description);
}

void wyo_output_state_set_enabled(struct wyo_output_state *state,
		bool enabled) {
	state->committed |= WYO_OUTPUT_STATE_ENABLED;
	state->enabled = enabled;
	state->allow_reconfiguration = true;
}

void wyo_output_state_set_mode(struct wyo_output_state *state,
		struct wyo_output_mode *mode) {
	state->committed |= WYO_OUTPUT_STATE_MODE;
	state->mode_type = WYO_OUTPUT_STATE_MODE_FIXED;
	state->mode = mode;
	state->allow_reconfiguration = true;
}

void wyo_output_state_set_custom_mode(struct wyo_output_state *state,
		int32_t width, int32_t height, int32_t refresh) {
	state->committed |= WYO_OUTPUT_STATE_MODE;
	state->mode_type = WYO_OUTPUT_STATE_MODE_CUSTOM;
	state->custom_mode.width = width;
	state->custom_mode.height = height;
	state->custom_mode.refresh = refresh;
	state->allow_reconfiguration = true;
}

void wyo_output_state_set_scale(struct wyo_output_state *state, float scale) {
	state->committed |= WYO_OUTPUT_STATE_SCALE;
	state->scale = scale;
}

void wyo_output_state_set_transform(struct wyo_output_state *state,
		enum wl_output_transform transform) {
	state->committed |= WYO_OUTPUT_STATE_TRANSFORM;
	state->transform = transform;
}

void wyo_output_state_set_adaptive_sync_enabled(struct wyo_output_state *state,
		bool enabled) {
	state->committed |= WYO_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED;
	state->adaptive_sync_enabled = enabled;
}

void wyo_output_state_set_render_format(struct wyo_output_state *state,
		uint32_t format) {
	state->committed |= WYO_OUTPUT_STATE_RENDER_FORMAT;
	state->render_format = format;
}

void wyo_output_state_set_subpixel(struct wyo_output_state *state,
		enum wl_output_subpixel subpixel) {
	state->committed |= WYO_OUTPUT_STATE_SUBPIXEL;
	state->subpixel = subpixel;
}

void wyo_output_state_set_buffer(struct wyo_output_state *state,
		struct wlr_buffer *buffer) {
	state->committed |= WYO_OUTPUT_STATE_BUFFER;
	wyo_buffer_unlock(state->buffer);
	state->buffer = wyo_buffer_lock(buffer);
}

void wyo_output_state_set_damage(struct wyo_output_state *state,
		const pixman_region32_t *damage) {
	state->committed |= WYO_OUTPUT_STATE_DAMAGE;
	pixman_region32_copy(&state->damage, damage);
}

void wyo_output_state_set_layers(struct wyo_output_state *state,
		struct wyo_output_layer_state *layers, size_t layers_len) {
	state->committed |= WYO_OUTPUT_STATE_LAYERS;
	state->layers = layers;
	state->layers_len = layers_len;
}

void wyo_output_state_set_wait_timeline(struct wyo_output_state *state,
		struct wlr_drm_syncobj_timeline *timeline, uint64_t src_point) {
	state->committed |= WYO_OUTPUT_STATE_WAIT_TIMELINE;
	wyo_drm_syncobj_timeline_unref(state->wait_timeline);
	state->wait_timeline = wyo_drm_syncobj_timeline_ref(timeline);
	state->wait_point = src_point;
}

void wyo_output_state_set_signal_timeline(struct wyo_output_state *state,
		struct wlr_drm_syncobj_timeline *timeline, uint64_t dst_point) {
	state->committed |= WYO_OUTPUT_STATE_SIGNAL_TIMELINE;
	wyo_drm_syncobj_timeline_unref(state->signal_timeline);
	state->signal_timeline = wyo_drm_syncobj_timeline_ref(timeline);
	state->signal_point = dst_point;
}

void wyo_output_state_set_color_transform(struct wyo_output_state *state,
		struct wlr_color_transform *tr) {
	state->committed |= WYO_OUTPUT_STATE_COLOR_TRANSFORM;
	wyo_color_transform_unref(state->color_transform);
	if (tr) {
		state->color_transform = wyo_color_transform_ref(tr);
	} else {
		state->color_transform = NULL;
	}
}

bool wyo_output_state_set_image_description(struct wyo_output_state *state,
		const struct wyo_output_image_description *image_desc) {
	struct wyo_output_image_description *copy = NULL;
	if (image_desc != NULL) {
		copy = malloc(sizeof(*copy));
		if (copy == NULL) {
			return false;
		}
		*copy = *image_desc;
	}

	state->committed |= WYO_OUTPUT_STATE_IMAGE_DESCRIPTION;
	free(state->image_description);
	state->image_description = copy;
	return true;
}

bool wyo_output_state_copy(struct wyo_output_state *dst,
		const struct wyo_output_state *src) {
	struct wyo_output_state copy = *src;
	copy.committed &= ~(WYO_OUTPUT_STATE_BUFFER |
		WYO_OUTPUT_STATE_DAMAGE |
		WYO_OUTPUT_STATE_WAIT_TIMELINE |
		WYO_OUTPUT_STATE_SIGNAL_TIMELINE |
		WYO_OUTPUT_STATE_COLOR_TRANSFORM |
		WYO_OUTPUT_STATE_IMAGE_DESCRIPTION);
	copy.buffer = NULL;
	copy.buffer_src_box = (struct wlr_fbox){0};
	copy.buffer_dst_box = (struct wlr_box){0};
	pixman_region32_init(&copy.damage);
	copy.wait_timeline = NULL;
	copy.signal_timeline = NULL;
	copy.color_transform = NULL;
	copy.image_description = NULL;

	if (src->committed & WYO_OUTPUT_STATE_BUFFER) {
		wyo_output_state_set_buffer(&copy, src->buffer);
		copy.buffer_src_box = src->buffer_src_box;
		copy.buffer_dst_box = src->buffer_dst_box;
	}

	if (src->committed & WYO_OUTPUT_STATE_DAMAGE) {
		wyo_output_state_set_damage(&copy, &src->damage);
	}

	if (src->committed & WYO_OUTPUT_STATE_WAIT_TIMELINE) {
		wyo_output_state_set_wait_timeline(&copy, src->wait_timeline,
			src->wait_point);
	}
	if (src->committed & WYO_OUTPUT_STATE_SIGNAL_TIMELINE) {
		wyo_output_state_set_signal_timeline(&copy, src->signal_timeline,
			src->signal_point);
	}

	if (src->committed & WYO_OUTPUT_STATE_COLOR_TRANSFORM) {
		wyo_output_state_set_color_transform(&copy, src->color_transform);
	}
	if (src->committed & WYO_OUTPUT_STATE_IMAGE_DESCRIPTION) {
		if (!wyo_output_state_set_image_description(&copy, src->image_description)) {
			goto err;
		}
	}

	wyo_output_state_finish(dst);
	*dst = copy;
	return true;

err:
	wyo_output_state_finish(dst);
	return false;
}

static struct wlr_swapchain *create_swapchain(struct wyo_output *output,
		int width, int height, uint32_t render_format, bool allow_modifiers) {
	struct wlr_allocator *allocator = output->allocator;
	assert(output->allocator != NULL);

	const struct wlr_drm_format_set *display_formats =
		wyo_output_get_primary_formats(output, allocator->buffer_caps);
	struct wlr_drm_format format = {0};
	if (!output_pick_format(output, display_formats, &format, render_format)) {
		fprintf(stderr, "Failed to pick primary buffer format for output '%s'",
			output->name);
		return NULL;
	}

	char *format_name = drmGetFormatName(format.format);
	fprintf(stderr, "Choosing primary buffer format %s (0x%08"PRIX32") for output '%s'",
		format_name ? format_name : "<unknown>", format.format, output->name);
	free(format_name);

	if (!allow_modifiers && (format.len != 1 || format.modifiers[0] != DRM_FORMAT_MOD_LINEAR)) {
		if (!wyo_drm_format_has(&format, DRM_FORMAT_MOD_INVALID)) {
			fprintf(stderr, "Implicit modifiers not supported");
			wyo_drm_format_finish(&format);
			return NULL;
		}

		format.len = 0;
		if (!wyo_drm_format_add(&format, DRM_FORMAT_MOD_INVALID)) {
			fprintf(stderr, "Failed to add implicit modifier to format");
			wyo_drm_format_finish(&format);
			return NULL;
		}
	}

	struct wlr_swapchain *swapchain = wyo_swapchain_create(allocator, width, height, &format);
	wyo_drm_format_finish(&format);
	return swapchain;
}

static bool test_swapchain(struct wyo_output *output,
		struct wlr_swapchain *swapchain, const struct wyo_output_state *state) {
	struct wlr_buffer *buffer = wyo_swapchain_acquire(swapchain);
	if (buffer == NULL) {
		return false;
	}

	struct wyo_output_state copy = *state;
	copy.committed |= WYO_OUTPUT_STATE_BUFFER;
	copy.buffer = buffer;
	bool ok = wyo_output_test_state(output, &copy);
	wyo_buffer_unlock(buffer);
	return ok;
}

bool wyo_output_configure_primary_swapchain(struct wyo_output *output,
		const struct wyo_output_state *state, struct wlr_swapchain **swapchain_ptr) {
	struct wyo_output_state empty_state;
	if (state == NULL) {
		wyo_output_state_init(&empty_state);
		state = &empty_state;
	}

	int width, height;
	output_pending_resolution(output, state, &width, &height);

	uint32_t format = output->render_format;
	if (state->committed & WYO_OUTPUT_STATE_RENDER_FORMAT) {
		format = state->render_format;
	}

	// Re-use the existing swapchain if possible
	struct wlr_swapchain *old_swapchain = *swapchain_ptr;
	if (old_swapchain != NULL &&
			old_swapchain->width == width && old_swapchain->height == height &&
			old_swapchain->format.format == format) {
		return true;
	}

	struct wlr_swapchain *swapchain = create_swapchain(output, width, height, format, true);
	if (swapchain == NULL) {
		fprintf(stderr, "Failed to create swapchain for output '%s'", output->name);
		return false;
	}

	fprintf(stderr, "Testing swapchain for output '%s'", output->name);
	if (!test_swapchain(output, swapchain, state)) {
		fprintf(stderr, "Output test failed on '%s', retrying without modifiers",
			output->name);
		wyo_swapchain_destroy(swapchain);
		swapchain = create_swapchain(output, width, height, format, false);
		if (swapchain == NULL) {
			fprintf(stderr, "Failed to create modifier-less swapchain for output '%s'",
				output->name);
			return false;
		}
		fprintf(stderr, "Testing modifier-less swapchain for output '%s'", output->name);
		if (!test_swapchain(output, swapchain, state)) {
			fprintf(stderr, "Swapchain for output '%s' failed test", output->name);
			wyo_swapchain_destroy(swapchain);
			return false;
		}
	}

	wyo_swapchain_destroy(*swapchain_ptr);
	*swapchain_ptr = swapchain;
	return true;
}

static bool output_set_hardware_cursor(struct wyo_output *output,
		struct wlr_buffer *buffer, int hotspot_x, int hotspot_y) {
	if (!output->impl->set_cursor) {
		return false;
	}

	if (!output->impl->set_cursor(output, buffer, hotspot_x, hotspot_y)) {
		return false;
	}

	wyo_output_update_needs_frame(output);

	wyo_buffer_unlock(output->cursor_front_buffer);
	output->cursor_front_buffer = NULL;

	if (buffer != NULL) {
		output->cursor_front_buffer = wyo_buffer_lock(buffer);
	}

	return true;
}

static bool output_move_hardware_cursor(struct wyo_output *output, int x, int y) {
	assert(output->impl->move_cursor);
	if (!output->impl->move_cursor(output, x, y)) {
		return false;
	}
	wyo_output_update_needs_frame(output);
	return true;
}

static void output_cursor_damage_whole(struct wyo_output_cursor *cursor);

static void output_disable_hardware_cursor(struct wyo_output *output) {
	if (output->hardware_cursor == NULL) {
		return;
	}

	output_set_hardware_cursor(output, NULL, 0, 0);
	output_cursor_damage_whole(output->hardware_cursor);
	output->hardware_cursor = NULL;
}

void wyo_output_lock_software_cursors(struct wyo_output *output, bool lock) {
	if (lock) {
		++output->software_cursor_locks;
	} else {
		assert(output->software_cursor_locks > 0);
		--output->software_cursor_locks;
	}
	fprintf(stderr, "%s hardware cursors on output '%s' (locks: %d)",
		lock ? "Disabling" : "Enabling", output->name,
		output->software_cursor_locks);

	if (output->software_cursor_locks > 0) {
		output_disable_hardware_cursor(output);
	}

	// If it's possible to use hardware cursors again, don't switch immediately
	// since a recorder is likely to lock software cursors for the next frame
	// again.
}

/**
 * Returns the cursor box, scaled for its output.
 */
static void output_cursor_get_box(struct wyo_output_cursor *cursor,
		struct wlr_box *box) {
	box->x = cursor->x - cursor->hotspot_x;
	box->y = cursor->y - cursor->hotspot_y;
	box->width = cursor->width;
	box->height = cursor->height;
}

void wyo_output_add_software_cursors_to_render_pass(struct wyo_output *output,
		struct wlr_render_pass *render_pass, const pixman_region32_t *damage) {
	int width, height;
	wyo_output_transformed_resolution(output, &width, &height);

	struct wyo_output_cursor *cursor;
	wl_list_for_each(cursor, &output->cursors, link) {
		if (!cursor->enabled || !cursor->visible ||
				output->hardware_cursor == cursor) {
			continue;
		}

		struct wlr_texture *texture = cursor->texture;
		if (texture == NULL) {
			continue;
		}

		struct wlr_box box;
		output_cursor_get_box(cursor, &box);
		wyo_box_transform(&box, &box,
			wyo_output_transform_invert(output->transform), width, height);

		pixman_region32_t cursor_damage;
		pixman_region32_init_rect(&cursor_damage,
			box.x, box.y, box.width, box.height);
		if (damage != NULL) {
			pixman_region32_intersect(&cursor_damage, &cursor_damage, damage);
		}

		if (pixman_region32_empty(&cursor_damage)) {
			pixman_region32_fini(&cursor_damage);
			continue;
		}

		wyo_render_pass_add_texture(render_pass, &(struct wlr_render_texture_options) {
			.texture = texture,
			.src_box = cursor->src_box,
			.dst_box = box,
			.clip = &cursor_damage,
			.transform = output->transform,
		});

		pixman_region32_fini(&cursor_damage);
	}
}

static void output_cursor_damage_whole(struct wyo_output_cursor *cursor) {
	struct wlr_box box;
	output_cursor_get_box(cursor, &box);

	pixman_region32_t damage;
	pixman_region32_init_rect(&damage, box.x, box.y, box.width, box.height);

	struct wyo_output_event_damage event = {
		.output = cursor->output,
		.damage = &damage,
	};
	wl_signal_emit_mutable(&cursor->output->events.damage, &event);

	pixman_region32_fini(&damage);
}

static void output_cursor_update_visible(struct wyo_output_cursor *cursor) {
	struct wlr_box output_box;
	output_box.x = output_box.y = 0;
	wyo_output_transformed_resolution(cursor->output, &output_box.width,
		&output_box.height);

	struct wlr_box cursor_box;
	output_cursor_get_box(cursor, &cursor_box);

	struct wlr_box intersection;
	cursor->visible =
		wyo_box_intersection(&intersection, &output_box, &cursor_box);
}

static bool output_pick_cursor_format(struct wyo_output *output,
		struct wlr_drm_format *format) {
	struct wlr_allocator *allocator = output->allocator;
	assert(allocator != NULL);

	const struct wlr_drm_format_set *display_formats = NULL;
	if (output->impl->get_cursor_formats) {
		display_formats =
			output->impl->get_cursor_formats(output, allocator->buffer_caps);
		if (display_formats == NULL) {
			fprintf(stderr, "Failed to get cursor display formats");
			return false;
		}
	}

	return output_pick_format(output, display_formats, format, DRM_FORMAT_ARGB8888);
}

static struct wlr_buffer *render_cursor_buffer(struct wyo_output_cursor *cursor) {
	struct wyo_output *output = cursor->output;

	struct wlr_texture *texture = cursor->texture;
	if (texture == NULL) {
		return NULL;
	}

	struct wlr_allocator *allocator = output->allocator;
	struct wlr_renderer *renderer = output->renderer;
	assert(allocator != NULL && renderer != NULL);

	int width = cursor->width;
	int height = cursor->height;
	if (output->impl->get_cursor_sizes) {
		// Apply hardware limitations on buffer size
		size_t sizes_len = 0;
		const struct wyo_output_cursor_size *sizes =
			output->impl->get_cursor_sizes(cursor->output, &sizes_len);
		if (sizes_len == 0) {
			fprintf(stderr, "Hardware cursor not supported");
			return NULL;
		}

		bool found = false;
		for (size_t i = 0; i < sizes_len; i++) {
			struct wyo_output_cursor_size size = sizes[i];
			if ((int)texture->width <= size.width && (int)texture->height <= size.height) {
				width = size.width;
				height = size.height;
				found = true;
				break;
			}
		}

		if (!found) {
			fprintf(stderr, "Cursor texture too large (%dx%d), "
				"exceeds hardware limitations", texture->width,
				texture->height);
			return NULL;
		}
	}

	if (output->cursor_swapchain == NULL ||
			output->cursor_swapchain->width != width ||
			output->cursor_swapchain->height != height) {
		struct wlr_drm_format format = {0};
		if (!output_pick_cursor_format(output, &format)) {
			fprintf(stderr, "Failed to pick cursor format");
			return NULL;
		}

		wyo_swapchain_destroy(output->cursor_swapchain);
		output->cursor_swapchain = wyo_swapchain_create(allocator,
			width, height, &format);
		wyo_drm_format_finish(&format);
		if (output->cursor_swapchain == NULL) {
			fprintf(stderr, "Failed to create cursor swapchain");
			return NULL;
		}
	}

	struct wlr_buffer *buffer = wyo_swapchain_acquire(output->cursor_swapchain);
	if (buffer == NULL) {
		return NULL;
	}

	struct wlr_box dst_box = {
		.width = cursor->width,
		.height = cursor->height,
	};
	wyo_box_transform(&dst_box, &dst_box, wyo_output_transform_invert(output->transform),
		buffer->width, buffer->height);

	struct wlr_buffer_pass_options options = {
		.color_transform = cursor->color_transform,
	};
	struct wlr_render_pass *pass = wyo_renderer_begin_buffer_pass(renderer, buffer, &options);
	if (pass == NULL) {
		wyo_buffer_unlock(buffer);
		return NULL;
	}

	enum wl_output_transform transform = wyo_output_transform_invert(cursor->transform);
	transform = wyo_output_transform_compose(transform, output->transform);

	wyo_render_pass_add_rect(pass, &(struct wlr_render_rect_options){
		.box = { .width = buffer->width, .height = buffer->height },
		.blend_mode = WLR_RENDER_BLEND_MODE_NONE,
	});
	wyo_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
		.texture = texture,
		.src_box = cursor->src_box,
		.dst_box = dst_box,
		.transform = transform,
		.wait_timeline = cursor->wait_timeline,
		.wait_point = cursor->wait_point,
	});

	if (!wyo_render_pass_submit(pass)) {
		wyo_buffer_unlock(buffer);
		return NULL;
	}

	return buffer;
}

static bool output_cursor_attempt_hardware(struct wyo_output_cursor *cursor) {
	struct wyo_output *output = cursor->output;

	if (!output->impl->set_cursor || output->software_cursor_locks > 0) {
		return false;
	}

	struct wlr_texture *texture = cursor->texture;

	// If the cursor was hidden or was a software cursor, the hardware
	// cursor position is outdated
	output_move_hardware_cursor(cursor->output, (int)cursor->x, (int)cursor->y);

	struct wlr_buffer *buffer = NULL;
	if (texture != NULL) {
		buffer = render_cursor_buffer(cursor);
		if (buffer == NULL) {
			fprintf(stderr, "Failed to render cursor buffer");
			return false;
		}
	}

	struct wlr_box hotspot = {
		.x = cursor->hotspot_x,
		.y = cursor->hotspot_y,
	};
	wyo_box_transform(&hotspot, &hotspot,
		wyo_output_transform_invert(output->transform),
		buffer ? buffer->width : 0, buffer ? buffer->height : 0);

	bool ok = output_set_hardware_cursor(output, buffer, hotspot.x, hotspot.y);
	wyo_buffer_unlock(buffer);
	if (ok) {
		output->hardware_cursor = cursor;
	}
	return ok;
}

bool wyo_output_cursor_set_buffer(struct wyo_output_cursor *cursor,
		struct wlr_buffer *buffer, int32_t hotspot_x, int32_t hotspot_y) {
	struct wlr_renderer *renderer = cursor->output->renderer;
	assert(renderer != NULL);

	struct wlr_texture *texture = NULL;
	struct wlr_fbox src_box = {0};
	int dst_width = 0, dst_height = 0;
	if (buffer != NULL) {
		texture = wyo_texture_from_buffer(renderer, buffer);
		if (texture == NULL) {
			return false;
		}

		src_box = (struct wlr_fbox){
			.width = texture->width,
			.height = texture->height,
		};

		dst_width = texture->width / cursor->output->scale;
		dst_height = texture->height / cursor->output->scale;
	}

	hotspot_x /= cursor->output->scale;
	hotspot_y /= cursor->output->scale;

	return output_cursor_set_texture(cursor, texture, true, &src_box,
		dst_width, dst_height, WL_OUTPUT_TRANSFORM_NORMAL, hotspot_x, hotspot_y,
		NULL, 0);
}

static void output_cursor_handle_renderer_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_output_cursor *cursor = wl_container_of(listener, cursor, renderer_destroy);
	output_cursor_set_texture(cursor, NULL, false, NULL, 0, 0,
		WL_OUTPUT_TRANSFORM_NORMAL, 0, 0, NULL, 0);
}

bool output_cursor_set_texture(struct wyo_output_cursor *cursor,
		struct wlr_texture *texture, bool own_texture, const struct wlr_fbox *src_box,
		int dst_width, int dst_height, enum wl_output_transform transform,
		int32_t hotspot_x, int32_t hotspot_y,
		struct wlr_drm_syncobj_timeline *wait_timeline, uint64_t wait_point) {
	if (texture == NULL && !cursor->enabled) {
		// Cursor is still disabled, do nothing
		return true;
	}

	struct wyo_output *output = cursor->output;

	if (cursor->output->hardware_cursor != cursor) {
		output_cursor_damage_whole(cursor);
	}

	cursor->enabled = texture != NULL;
	if (texture != NULL) {
		cursor->width = (int)roundf(dst_width * output->scale);
		cursor->height = (int)roundf(dst_height * output->scale);
		cursor->src_box = *src_box;
		cursor->transform = transform;
	} else {
		cursor->width = 0;
		cursor->height = 0;
	}

	cursor->hotspot_x = (int)roundf(hotspot_x * output->scale);
	cursor->hotspot_y = (int)roundf(hotspot_y * output->scale);

	output_cursor_update_visible(cursor);

	if (cursor->own_texture) {
		wyo_texture_destroy(cursor->texture);
	}
	cursor->texture = texture;
	cursor->own_texture = own_texture;

	wyo_drm_syncobj_timeline_unref(cursor->wait_timeline);
	if (wait_timeline != NULL) {
		cursor->wait_timeline = wyo_drm_syncobj_timeline_ref(wait_timeline);
		cursor->wait_point = wait_point;
	} else {
		cursor->wait_timeline = NULL;
		cursor->wait_point = 0;
	}

	wl_list_remove(&cursor->renderer_destroy.link);
	if (texture != NULL) {
		cursor->renderer_destroy.notify = output_cursor_handle_renderer_destroy;
		wl_signal_add(&texture->renderer->events.destroy, &cursor->renderer_destroy);
	} else {
		wl_list_init(&cursor->renderer_destroy.link);
	}

	if (output->hardware_cursor == NULL || output->hardware_cursor == cursor) {
		if (output_cursor_attempt_hardware(cursor)) {
			return true;
		}

		fprintf(stderr, "Falling back to software cursor on output '%s'", output->name);
		output_disable_hardware_cursor(output);
	}

	output_cursor_damage_whole(cursor);
	return true;
}

bool wyo_output_cursor_move(struct wyo_output_cursor *cursor,
		double x, double y) {
	// Scale coordinates for the output
	x *= cursor->output->scale;
	y *= cursor->output->scale;

	if (cursor->x == x && cursor->y == y) {
		return true;
	}

	if (cursor->output->hardware_cursor != cursor) {
		output_cursor_damage_whole(cursor);
	}

	cursor->x = x;
	cursor->y = y;
	bool was_visible = cursor->visible;
	output_cursor_update_visible(cursor);

	if (!was_visible && !cursor->visible) {
		// Cursor is still hidden, do nothing
		return true;
	}

	if (cursor->output->hardware_cursor != cursor) {
		output_cursor_damage_whole(cursor);
		return true;
	}

	return output_move_hardware_cursor(cursor->output, (int)x, (int)y);
}

struct wyo_output_cursor *wyo_output_cursor_create(struct wyo_output *output) {
	struct wyo_output_cursor *cursor = calloc(1, sizeof(*cursor));
	if (cursor == NULL) {
		return NULL;
	}
	cursor->output = output;
	wl_list_insert(&output->cursors, &cursor->link);
	cursor->visible = true; // default position is at (0, 0)
	wl_list_init(&cursor->renderer_destroy.link);
	output_cursor_refresh_color_transform(cursor, output->image_description);
	return cursor;
}

void wyo_output_cursor_destroy(struct wyo_output_cursor *cursor) {
	if (cursor == NULL) {
		return;
	}
	if (cursor->output->hardware_cursor == cursor) {
		// If this cursor was the hardware cursor, disable it
		output_disable_hardware_cursor(cursor->output);
	} else {
		output_cursor_damage_whole(cursor);
	}
	wl_list_remove(&cursor->renderer_destroy.link);
	if (cursor->own_texture) {
		wyo_texture_destroy(cursor->texture);
	}
	wyo_drm_syncobj_timeline_unref(cursor->wait_timeline);
	wl_list_remove(&cursor->link);
	wyo_color_transform_unref(cursor->color_transform);
	free(cursor);
}

bool output_cursor_refresh_color_transform(struct wyo_output_cursor *output_cursor,
		const struct wyo_output_image_description *img_desc) {
	wyo_color_transform_unref(output_cursor->color_transform);
	output_cursor->color_transform = NULL;
	if (img_desc == NULL) {
		return true;
	}

	struct wlr_color_primaries primaries_srgb;
	wyo_color_primaries_from_named(&primaries_srgb, WLR_COLOR_NAMED_PRIMARIES_SRGB);
	struct wlr_color_primaries primaries;
	wyo_color_primaries_from_named(&primaries, img_desc->primaries);
	float matrix[9];
	wyo_color_primaries_transform_absolute_colorimetric(&primaries_srgb, &primaries, matrix);

	// Source is sRGB, which has reference == max
	struct wlr_color_luminances dst_lum;
	wyo_color_transfer_function_get_default_luminance(img_desc->transfer_function, &dst_lum);
	float luminance_multiplier = dst_lum.reference / dst_lum.max;
	for (int i = 0; i < 9; ++i) {
		matrix[i] *= luminance_multiplier;
	}

	struct wlr_color_transform *transforms[] = {
		wyo_color_transform_init_matrix(matrix),
		wyo_color_transform_init_linear_to_inverse_eotf(img_desc->transfer_function),
	};
	if (transforms[0] == NULL || transforms[1] == NULL) {
		wyo_color_transform_unref(transforms[0]);
		wyo_color_transform_unref(transforms[1]);
		return false;
	}
	output_cursor->color_transform = wyo_color_transform_init_pipeline(transforms,
		sizeof(transforms) / sizeof(transforms[0]));
	wyo_color_transform_unref(transforms[0]);
	wyo_color_transform_unref(transforms[1]);
	return output_cursor->color_transform != NULL;
}

static const struct wlr_addon_interface addon_impl;

static void output_layout_handle_display_destroy_core(struct wl_listener *listener,
		void *data) {
	struct wyo_output_layout *layout = wl_container_of(listener, layout, display_destroy);
	wyo_output_layout_destroy(layout);
}

struct wyo_output_layout *wyo_output_layout_create(struct wl_display *display) {
	struct wyo_output_layout *layout = calloc(1, sizeof(*layout));
	if (layout == NULL) {
		return NULL;
	}
	wl_list_init(&layout->outputs);
	layout->display = display;

	wl_signal_init(&layout->events.add);
	wl_signal_init(&layout->events.change);
	wl_signal_init(&layout->events.destroy);

	layout->display_destroy.notify = output_layout_handle_display_destroy_core;
	wl_display_add_destroy_listener(display, &layout->display_destroy);

	return layout;
}

static void output_layout_output_destroy(
		struct wyo_output_layout_output *l_output) {
	wl_signal_emit_mutable(&l_output->events.destroy, l_output);

	assert(wl_list_empty(&l_output->events.destroy.listener_list));

	wyo_output_destroy_global(l_output->output);
	wl_list_remove(&l_output->commit.link);
	wl_list_remove(&l_output->link);
	wyo_addon_finish(&l_output->addon);
	free(l_output);
}

void wyo_output_layout_destroy(struct wyo_output_layout *layout) {
	if (!layout) {
		return;
	}

	wl_signal_emit_mutable(&layout->events.destroy, layout);

	assert(wl_list_empty(&layout->events.add.listener_list));
	assert(wl_list_empty(&layout->events.change.listener_list));
	assert(wl_list_empty(&layout->events.destroy.listener_list));

	struct wyo_output_layout_output *l_output, *temp;
	wl_list_for_each_safe(l_output, temp, &layout->outputs, link) {
		output_layout_output_destroy(l_output);
	}

	wl_list_remove(&layout->display_destroy.link);
	free(layout);
}

static void output_layout_output_get_box(
		struct wyo_output_layout_output *l_output,
		struct wlr_box *box) {
	box->x = l_output->x;
	box->y = l_output->y;
	wyo_output_effective_resolution(l_output->output,
		&box->width, &box->height);
}

/**
 * This must be called whenever the layout changes to reconfigure the auto
 * configured outputs and emit the `changed` event.
 *
 * Auto configured outputs are placed to the right of the north east corner of
 * the rightmost output in the layout in a horizontal line.
 */
static void output_layout_reconfigure(struct wyo_output_layout *layout) {
	int max_x = INT_MIN;
	int max_x_y = INT_MIN; // y value for the max_x output

	// find the rightmost x coordinate occupied by a manually configured output
	// in the layout
	struct wyo_output_layout_output *l_output;
	struct wlr_box output_box;

	wl_list_for_each(l_output, &layout->outputs, link) {
		if (l_output->auto_configured) {
			continue;
		}

		output_layout_output_get_box(l_output, &output_box);
		if (output_box.x + output_box.width > max_x) {
			max_x = output_box.x + output_box.width;
			max_x_y = output_box.y;
		}
	}

	if (max_x == INT_MIN) {
		// there are no manually configured outputs
		max_x = 0;
		max_x_y = 0;
	}

	wl_list_for_each(l_output, &layout->outputs, link) {
		if (!l_output->auto_configured) {
			continue;
		}
		output_layout_output_get_box(l_output, &output_box);
		l_output->x = max_x;
		l_output->y = max_x_y;
		max_x += output_box.width;
	}

	wl_signal_emit_mutable(&layout->events.change, layout);
}

static void output_update_global(struct wyo_output_layout *layout,
		struct wyo_output *output) {
	// Don't expose the output if it doesn't have a current mode
	if (output->width > 0 && output->height > 0) {
		wyo_output_create_global(output, layout->display);
	} else {
		wyo_output_destroy_global(output);
	}
}

static void handle_output_commit(struct wl_listener *listener, void *data) {
	struct wyo_output_layout_output *l_output =
		wl_container_of(listener, l_output, commit);
	struct wyo_output_event_commit *event = data;

	if (event->state->committed & (WYO_OUTPUT_STATE_SCALE |
			WYO_OUTPUT_STATE_TRANSFORM |
			WYO_OUTPUT_STATE_MODE)) {
		output_layout_reconfigure(l_output->layout);
		output_update_global(l_output->layout, l_output->output);
	}
}

static void addon_destroy(struct wlr_addon *addon) {
	assert(addon->impl == &addon_impl);
	struct wyo_output_layout_output *l_output =
		wl_container_of(addon, l_output, addon);
	struct wyo_output_layout *layout = l_output->layout;
	output_layout_output_destroy(l_output);
	output_layout_reconfigure(layout);
}

static const struct wlr_addon_interface addon_impl = {
	.name = "wyo_output_layout_output",
	.destroy = addon_destroy,
};

static struct wyo_output_layout_output *output_layout_output_create(
		struct wyo_output_layout *layout, struct wyo_output *output) {
	struct wyo_output_layout_output *l_output = calloc(1, sizeof(*l_output));
	if (l_output == NULL) {
		return NULL;
	}
	l_output->layout = layout;
	l_output->output = output;

	wl_signal_init(&l_output->events.destroy);

	/*
	 * Insert at the end of the list so that auto-configuring the
	 * new output doesn't change the layout of other outputs
	 */
	wl_list_insert(layout->outputs.prev, &l_output->link);

	wl_signal_add(&output->events.commit, &l_output->commit);
	l_output->commit.notify = handle_output_commit;

	wyo_addon_init(&l_output->addon, &output->addons, layout, &addon_impl);

	return l_output;
}

static struct wyo_output_layout_output *output_layout_add(struct wyo_output_layout *layout,
		struct wyo_output *output, int lx, int ly,
		bool auto_configured) {
	struct wyo_output_layout_output *l_output =
		wyo_output_layout_get(layout, output);
	bool is_new = l_output == NULL;
	if (is_new) {
		l_output = output_layout_output_create(layout, output);
		if (l_output == NULL) {
			return NULL;
		}
	}

	l_output->x = lx;
	l_output->y = ly;
	l_output->auto_configured = auto_configured;

	output_layout_reconfigure(layout);
	output_update_global(layout, output);

	if (is_new) {
		wl_signal_emit_mutable(&layout->events.add, l_output);
	}

	return l_output;
}

struct wyo_output_layout_output *wyo_output_layout_add(struct wyo_output_layout *layout,
		struct wyo_output *output, int lx, int ly) {
	return output_layout_add(layout, output, lx, ly, false);
}

struct wyo_output_layout_output *wyo_output_layout_add_auto(struct wyo_output_layout *layout,
		struct wyo_output *output) {
	return output_layout_add(layout, output, 0, 0, true);
}

void wyo_output_layout_remove(struct wyo_output_layout *layout,
		struct wyo_output *output) {
	struct wyo_output_layout_output *l_output =
		wyo_output_layout_get(layout, output);
	if (l_output != NULL) {
		output_layout_output_destroy(l_output);
		output_layout_reconfigure(layout);
	}
}

struct wyo_output_layout_output *wyo_output_layout_get(
		struct wyo_output_layout *layout, struct wyo_output *reference) {
	struct wyo_output_layout_output *l_output = NULL;
	struct wlr_addon *addon =
		wyo_addon_find(&reference->addons, layout, &addon_impl);
	if (addon) {
		l_output = wl_container_of(addon, l_output, addon);
	}
	return l_output;
}

bool wyo_output_layout_contains_point(struct wyo_output_layout *layout,
		struct wyo_output *reference, int lx, int ly) {
	if (reference) {
		struct wyo_output_layout_output *l_output =
			wyo_output_layout_get(layout, reference);
		if (!l_output) {
			return false;
		}
		struct wlr_box output_box;
		output_layout_output_get_box(l_output, &output_box);
		return wyo_box_contains_point(&output_box, lx, ly);
	} else {
		return !!wyo_output_layout_output_at(layout, lx, ly);
	}
}

bool wyo_output_layout_intersects(struct wyo_output_layout *layout,
		struct wyo_output *reference, const struct wlr_box *target_lbox) {
	struct wlr_box out_box;

	if (reference == NULL) {
		struct wyo_output_layout_output *l_output;
		wl_list_for_each(l_output, &layout->outputs, link) {
			struct wlr_box output_box;
			output_layout_output_get_box(l_output, &output_box);
			if (wyo_box_intersection(&out_box, &output_box, target_lbox)) {
				return true;
			}
		}
		return false;
	} else {
		struct wyo_output_layout_output *l_output =
			wyo_output_layout_get(layout, reference);
		if (!l_output) {
			return false;
		}

		struct wlr_box output_box;
		output_layout_output_get_box(l_output, &output_box);
		return wyo_box_intersection(&out_box, &output_box, target_lbox);
	}
}

struct wyo_output *wyo_output_layout_output_at(struct wyo_output_layout *layout,
		double lx, double ly) {
	struct wyo_output_layout_output *l_output;
	wl_list_for_each(l_output, &layout->outputs, link) {
		struct wlr_box output_box;
		output_layout_output_get_box(l_output, &output_box);
		if (wyo_box_contains_point(&output_box, lx, ly)) {
			return l_output->output;
		}
	}
	return NULL;
}

void wyo_output_layout_output_coords(struct wyo_output_layout *layout,
		struct wyo_output *reference, double *lx, double *ly) {
	assert(layout && reference);
	double src_x = *lx;
	double src_y = *ly;

	struct wyo_output_layout_output *l_output;
	wl_list_for_each(l_output, &layout->outputs, link) {
		if (l_output->output == reference) {
			*lx = src_x - (double)l_output->x;
			*ly = src_y - (double)l_output->y;
			return;
		}
	}
}

void wyo_output_layout_closest_point(struct wyo_output_layout *layout,
		struct wyo_output *reference, double lx, double ly, double *dest_lx,
		double *dest_ly) {
	if (dest_lx == NULL && dest_ly == NULL) {
		return;
	}

	double min_x = lx, min_y = ly, min_distance = DBL_MAX;
	struct wyo_output_layout_output *l_output;
	wl_list_for_each(l_output, &layout->outputs, link) {
		if (reference != NULL && reference != l_output->output) {
			continue;
		}

		double output_x, output_y, output_distance;
		struct wlr_box output_box;
		output_layout_output_get_box(l_output, &output_box);
		wyo_box_closest_point(&output_box, lx, ly, &output_x, &output_y);

		// calculate squared distance suitable for comparison
		output_distance =
			(lx - output_x) * (lx - output_x) + (ly - output_y) * (ly - output_y);

		if (!isfinite(output_distance)) {
			output_distance = DBL_MAX;
		}

		if (output_distance < min_distance) {
			min_x = output_x;
			min_y = output_y;
			min_distance = output_distance;
		}
	}

	if (dest_lx) {
		*dest_lx = min_x;
	}
	if (dest_ly) {
		*dest_ly = min_y;
	}
}

void wyo_output_layout_get_box(struct wyo_output_layout *layout,
		struct wyo_output *reference, struct wlr_box *dest_box) {
	*dest_box = (struct wlr_box){0};

	struct wyo_output_layout_output *l_output;
	if (reference) {
		// output extents
		l_output = wyo_output_layout_get(layout, reference);

		if (l_output) {
			output_layout_output_get_box(l_output, dest_box);
		}
	} else {
		// layout extents
		int min_x = 0, max_x = 0, min_y = 0, max_y = 0;
		if (!wl_list_empty(&layout->outputs)) {
			min_x = min_y = INT_MAX;
			max_x = max_y = INT_MIN;
			wl_list_for_each(l_output, &layout->outputs, link) {
				struct wlr_box output_box;
				output_layout_output_get_box(l_output, &output_box);
				if (output_box.x < min_x) {
					min_x = output_box.x;
				}
				if (output_box.y < min_y) {
					min_y = output_box.y;
				}
				if (output_box.x + output_box.width > max_x) {
					max_x = output_box.x + output_box.width;
				}
				if (output_box.y + output_box.height > max_y) {
					max_y = output_box.y + output_box.height;
				}
			}
		}

		dest_box->x = min_x;
		dest_box->y = min_y;
		dest_box->width = max_x - min_x;
		dest_box->height = max_y - min_y;
	}
}

struct wyo_output *wyo_output_layout_get_center_output(
		struct wyo_output_layout *layout) {
	if (wl_list_empty(&layout->outputs)) {
		return NULL;
	}

	struct wlr_box extents;
	wyo_output_layout_get_box(layout, NULL, &extents);
	double center_x = extents.width / 2. + extents.x;
	double center_y = extents.height / 2. + extents.y;

	double dest_x = 0, dest_y = 0;
	wyo_output_layout_closest_point(layout, NULL, center_x, center_y,
		&dest_x, &dest_y);

	return wyo_output_layout_output_at(layout, dest_x, dest_y);
}

enum distance_selection_method {
	NEAREST,
	FARTHEST
};

static struct wyo_output *wyo_output_layout_output_in_direction(
		struct wyo_output_layout *layout, enum wlr_direction direction,
		struct wyo_output *reference, double ref_lx, double ref_ly,
		enum distance_selection_method distance_method) {
	assert(reference);

	struct wlr_box ref_box;
	wyo_output_layout_get_box(layout, reference, &ref_box);
	if (wyo_box_empty(&ref_box)) {
		// The output doesn't belong to the layout
		return NULL;
	}

	double min_distance = (distance_method == NEAREST) ? DBL_MAX : DBL_MIN;
	struct wyo_output *closest_output = NULL;
	struct wyo_output_layout_output *l_output;
	wl_list_for_each(l_output, &layout->outputs, link) {
		if (reference != NULL && reference == l_output->output) {
			continue;
		}

		struct wlr_box box;
		output_layout_output_get_box(l_output, &box);

		bool match = false;
		// test to make sure this output is in the given direction
		if (direction & WLR_DIRECTION_LEFT) {
			match = box.x + box.width <= ref_box.x || match;
		}
		if (direction & WLR_DIRECTION_RIGHT) {
			match = box.x >= ref_box.x + ref_box.width || match;
		}
		if (direction & WLR_DIRECTION_UP) {
			match = box.y + box.height <= ref_box.y || match;
		}
		if (direction & WLR_DIRECTION_DOWN) {
			match = box.y >= ref_box.y + ref_box.height || match;
		}
		if (!match) {
			continue;
		}

		// calculate distance from the given reference point
		double x, y;
		wyo_output_layout_closest_point(layout, l_output->output,
			ref_lx, ref_ly, &x, &y);
		double distance =
			(x - ref_lx) * (x - ref_lx) + (y - ref_ly) * (y - ref_ly);

		if ((distance_method == NEAREST)
				? distance < min_distance
				: distance > min_distance) {
			min_distance = distance;
			closest_output = l_output->output;
		}
	}
	return closest_output;
}

struct wyo_output *wyo_output_layout_adjacent_output(
		struct wyo_output_layout *layout, enum wlr_direction direction,
		struct wyo_output *reference, double ref_lx, double ref_ly) {
	return wyo_output_layout_output_in_direction(layout, direction,
			reference, ref_lx, ref_ly, NEAREST);
}

struct wyo_output *wyo_output_layout_farthest_output(
		struct wyo_output_layout *layout, enum wlr_direction direction,
		struct wyo_output *reference, double ref_lx, double ref_ly) {
	return wyo_output_layout_output_in_direction(layout, direction,
			reference, ref_lx, ref_ly, FARTHEST);
}

struct wyo_cursor_device {
	struct wyo_cursor *cursor;
	struct wlr_input_device *device;
	struct wl_list link;
	struct wyo_output *mapped_output;
	struct wlr_box mapped_box; // empty if unset

	struct wl_listener motion;
	struct wl_listener motion_absolute;
	struct wl_listener button;
	struct wl_listener axis;
	struct wl_listener frame;
	struct wl_listener swipe_begin;
	struct wl_listener swipe_update;
	struct wl_listener swipe_end;
	struct wl_listener pinch_begin;
	struct wl_listener pinch_update;
	struct wl_listener pinch_end;
	struct wl_listener hold_begin;
	struct wl_listener hold_end;

	struct wl_listener touch_down;
	struct wl_listener touch_up;
	struct wl_listener touch_motion;
	struct wl_listener touch_cancel;
	struct wl_listener touch_frame;

	struct wl_listener tablet_tool_axis;
	struct wl_listener tablet_tool_proximity;
	struct wl_listener tablet_tool_tip;
	struct wl_listener tablet_tool_button;

	struct wl_listener destroy;
};

struct wyo_cursor_output_cursor {
	struct wyo_cursor *cursor;
	struct wyo_output_cursor *output_cursor;
	struct wl_list link;

	struct wl_listener layout_output_destroy;

	// only when using a surface as the cursor image
	struct wl_listener output_commit;

	// only when using an XCursor as the cursor image
	struct wlr_xcursor *xcursor;
	size_t xcursor_index;
	struct wl_event_source *xcursor_timer;
};

struct wyo_cursor_state {
	struct wyo_cursor cursor;

	struct wl_list devices; // wyo_cursor_device.link
	struct wl_list output_cursors; // wyo_cursor_output_cursor.link
	struct wyo_output_layout *layout;
	struct wyo_output *mapped_output;
	struct wlr_box mapped_box; // empty if unset

	struct wl_listener layout_add;
	struct wl_listener layout_change;
	struct wl_listener layout_destroy;

	// only when using a buffer as the cursor image
	struct wlr_buffer *buffer;
	struct {
		int32_t x, y;
	} buffer_hotspot;
	float buffer_scale;

	// only when using a surface as the cursor image
	struct wlr_surface *surface;
	struct {
		int32_t x, y;
	} surface_hotspot;
	struct wl_listener surface_commit;
	struct wl_listener surface_destroy;

	// only when using an XCursor as the cursor image
	struct wlr_xcursor_manager *xcursor_manager;
	char *xcursor_name;
};

struct wyo_cursor *wyo_cursor_create(void) {
	struct wyo_cursor_state *state = calloc(1, sizeof(*state));
	if (!state) {
		fprintf(stderr, "Failed to allocate wyo_cursor_state");
		return NULL;
	}
	struct wyo_cursor *cur = &state->cursor;

	cur->state = state;

	wl_list_init(&cur->state->devices);
	wl_list_init(&cur->state->output_cursors);

	// pointer signals
	wl_signal_init(&cur->events.motion);
	wl_signal_init(&cur->events.motion_absolute);
	wl_signal_init(&cur->events.button);
	wl_signal_init(&cur->events.axis);
	wl_signal_init(&cur->events.frame);
	wl_signal_init(&cur->events.swipe_begin);
	wl_signal_init(&cur->events.swipe_update);
	wl_signal_init(&cur->events.swipe_end);
	wl_signal_init(&cur->events.pinch_begin);
	wl_signal_init(&cur->events.pinch_update);
	wl_signal_init(&cur->events.pinch_end);
	wl_signal_init(&cur->events.hold_begin);
	wl_signal_init(&cur->events.hold_end);

	// touch signals
	wl_signal_init(&cur->events.touch_up);
	wl_signal_init(&cur->events.touch_down);
	wl_signal_init(&cur->events.touch_motion);
	wl_signal_init(&cur->events.touch_cancel);
	wl_signal_init(&cur->events.touch_frame);

	// tablet tool signals
	wl_signal_init(&cur->events.tablet_tool_tip);
	wl_signal_init(&cur->events.tablet_tool_axis);
	wl_signal_init(&cur->events.tablet_tool_button);
	wl_signal_init(&cur->events.tablet_tool_proximity);

	wl_list_init(&cur->state->surface_destroy.link);
	wl_list_init(&cur->state->surface_commit.link);

	cur->x = 100;
	cur->y = 100;

	return cur;
}

static void cursor_output_cursor_reset_image(struct wyo_cursor_output_cursor *output_cursor);

static void output_cursor_destroy(struct wyo_cursor_output_cursor *output_cursor) {
	cursor_output_cursor_reset_image(output_cursor);
	wl_list_remove(&output_cursor->layout_output_destroy.link);
	wl_list_remove(&output_cursor->link);
	wl_list_remove(&output_cursor->output_commit.link);
	wyo_output_cursor_destroy(output_cursor->output_cursor);
	free(output_cursor);
}

static void cursor_detach_output_layout(struct wyo_cursor *cur) {
	if (!cur->state->layout) {
		return;
	}

	struct wyo_cursor_output_cursor *output_cursor, *tmp;
	wl_list_for_each_safe(output_cursor, tmp, &cur->state->output_cursors,
			link) {
		output_cursor_destroy(output_cursor);
	}

	wl_list_remove(&cur->state->layout_destroy.link);
	wl_list_remove(&cur->state->layout_change.link);
	wl_list_remove(&cur->state->layout_add.link);

	cur->state->layout = NULL;
}

static void cursor_device_destroy(struct wyo_cursor_device *c_device) {
	struct wlr_input_device *dev = c_device->device;
	switch (dev->type) {
	case WLR_INPUT_DEVICE_POINTER:
		wl_list_remove(&c_device->motion.link);
		wl_list_remove(&c_device->motion_absolute.link);
		wl_list_remove(&c_device->button.link);
		wl_list_remove(&c_device->axis.link);
		wl_list_remove(&c_device->frame.link);
		wl_list_remove(&c_device->swipe_begin.link);
		wl_list_remove(&c_device->swipe_update.link);
		wl_list_remove(&c_device->swipe_end.link);
		wl_list_remove(&c_device->pinch_begin.link);
		wl_list_remove(&c_device->pinch_update.link);
		wl_list_remove(&c_device->pinch_end.link);
		wl_list_remove(&c_device->hold_begin.link);
		wl_list_remove(&c_device->hold_end.link);
		break;
	case WLR_INPUT_DEVICE_TOUCH:
		wl_list_remove(&c_device->touch_down.link);
		wl_list_remove(&c_device->touch_up.link);
		wl_list_remove(&c_device->touch_motion.link);
		wl_list_remove(&c_device->touch_cancel.link);
		wl_list_remove(&c_device->touch_frame.link);
		break;
	case WLR_INPUT_DEVICE_TABLET:
		wl_list_remove(&c_device->tablet_tool_axis.link);
		wl_list_remove(&c_device->tablet_tool_proximity.link);
		wl_list_remove(&c_device->tablet_tool_tip.link);
		wl_list_remove(&c_device->tablet_tool_button.link);
		break;
	default:
		abort(); // unreachable
	}

	wl_list_remove(&c_device->link);
	wl_list_remove(&c_device->destroy.link);
	free(c_device);
}

static void cursor_reset_image(struct wyo_cursor *cur) {
	wyo_buffer_unlock(cur->state->buffer);
	cur->state->buffer = NULL;

	if (cur->state->surface != NULL) {
		struct wyo_cursor_output_cursor *output_cursor;
		wl_list_for_each(output_cursor, &cur->state->output_cursors, link) {
			wyo_surface_send_leave((struct wyo_surface *)cur->state->surface,
				output_cursor->output_cursor->output);
		}
	}

	wl_list_remove(&cur->state->surface_destroy.link);
	wl_list_remove(&cur->state->surface_commit.link);
	wl_list_init(&cur->state->surface_destroy.link);
	wl_list_init(&cur->state->surface_commit.link);
	cur->state->surface = NULL;

	cur->state->xcursor_manager = NULL;
	free(cur->state->xcursor_name);
	cur->state->xcursor_name = NULL;
}

void wyo_cursor_destroy(struct wyo_cursor *cur) {
	// pointer signals
	assert(wl_list_empty(&cur->events.motion.listener_list));
	assert(wl_list_empty(&cur->events.motion_absolute.listener_list));
	assert(wl_list_empty(&cur->events.button.listener_list));
	assert(wl_list_empty(&cur->events.axis.listener_list));
	assert(wl_list_empty(&cur->events.frame.listener_list));
	assert(wl_list_empty(&cur->events.swipe_begin.listener_list));
	assert(wl_list_empty(&cur->events.swipe_update.listener_list));
	assert(wl_list_empty(&cur->events.swipe_end.listener_list));
	assert(wl_list_empty(&cur->events.pinch_begin.listener_list));
	assert(wl_list_empty(&cur->events.pinch_update.listener_list));
	assert(wl_list_empty(&cur->events.pinch_end.listener_list));
	assert(wl_list_empty(&cur->events.hold_begin.listener_list));
	assert(wl_list_empty(&cur->events.hold_end.listener_list));

	// touch signals
	assert(wl_list_empty(&cur->events.touch_up.listener_list));
	assert(wl_list_empty(&cur->events.touch_down.listener_list));
	assert(wl_list_empty(&cur->events.touch_motion.listener_list));
	assert(wl_list_empty(&cur->events.touch_cancel.listener_list));
	assert(wl_list_empty(&cur->events.touch_frame.listener_list));

	// tablet tool signals
	assert(wl_list_empty(&cur->events.tablet_tool_tip.listener_list));
	assert(wl_list_empty(&cur->events.tablet_tool_axis.listener_list));
	assert(wl_list_empty(&cur->events.tablet_tool_button.listener_list));
	assert(wl_list_empty(&cur->events.tablet_tool_proximity.listener_list));

	cursor_reset_image(cur);
	cursor_detach_output_layout(cur);

	struct wyo_cursor_device *device, *device_tmp = NULL;
	wl_list_for_each_safe(device, device_tmp, &cur->state->devices, link) {
		cursor_device_destroy(device);
	}

	free(cur->state);
}

static struct wyo_cursor_device *get_cursor_device(struct wyo_cursor *cur,
		struct wlr_input_device *device) {
	struct wyo_cursor_device *c_device, *ret = NULL;
	wl_list_for_each(c_device, &cur->state->devices, link) {
		if (c_device->device == device) {
			ret = c_device;
			break;
		}
	}

	return ret;
}

static void output_cursor_move(struct wyo_cursor_output_cursor *output_cursor) {
	struct wyo_cursor *cur = output_cursor->cursor;

	double output_x = cur->x, output_y = cur->y;
	wyo_output_layout_output_coords(cur->state->layout,
		output_cursor->output_cursor->output, &output_x, &output_y);
	wyo_output_cursor_move(output_cursor->output_cursor,
		output_x, output_y);
}

static void cursor_warp_unchecked(struct wyo_cursor *cur,
		double lx, double ly) {
	assert(cur->state->layout);
	if (!isfinite(lx) || !isfinite(ly)) {
		assert(false);
		return;
	}

	cur->x = lx;
	cur->y = ly;

	struct wyo_cursor_output_cursor *output_cursor;
	wl_list_for_each(output_cursor, &cur->state->output_cursors, link) {
		output_cursor_move(output_cursor);
	}
}

/**
 * Get the most specific mapping box for the device in this order:
 *
 * 1. device geometry mapping
 * 2. device output mapping
 * 3. cursor geometry mapping
 * 4. cursor output mapping
 *
 * Absolute movement for touch and pen devices will be relative to this box and
 * pointer movement will be constrained to this box.
 *
 * If none of these are set, the box is empty and absolute movement should be
 * relative to the extents of the layout.
 */
static void get_mapping(struct wyo_cursor *cur,
		struct wlr_input_device *dev, struct wlr_box *box) {
	assert(cur->state->layout);

	*box = (struct wlr_box){0};

	struct wyo_cursor_device *c_device = get_cursor_device(cur, dev);
	if (c_device) {
		if (!wyo_box_empty(&c_device->mapped_box)) {
			*box = c_device->mapped_box;
			return;
		}
		if (c_device->mapped_output) {
			wyo_output_layout_get_box(cur->state->layout,
				c_device->mapped_output, box);
			return;
		}
	}

	if (!wyo_box_empty(&cur->state->mapped_box)) {
		*box = cur->state->mapped_box;
		return;
	}
	if (cur->state->mapped_output) {
		wyo_output_layout_get_box(cur->state->layout,
			cur->state->mapped_output, box);
		return;
	}
}

bool wyo_cursor_warp(struct wyo_cursor *cur, struct wlr_input_device *dev,
		double lx, double ly) {
	assert(cur->state->layout);

	bool result = false;
	struct wlr_box mapping;
	get_mapping(cur, dev, &mapping);
	if (!wyo_box_empty(&mapping)) {
		result = wyo_box_contains_point(&mapping, lx, ly);
	} else {
		result = wyo_output_layout_contains_point(cur->state->layout, NULL,
			lx, ly);
	}

	if (result) {
		cursor_warp_unchecked(cur, lx, ly);
	}

	return result;
}

void wyo_cursor_warp_closest(struct wyo_cursor *cur,
		struct wlr_input_device *dev, double lx, double ly) {
	struct wlr_box mapping;
	get_mapping(cur, dev, &mapping);
	if (!wyo_box_empty(&mapping)) {
		wyo_box_closest_point(&mapping, lx, ly, &lx, &ly);
	} else if (!wl_list_empty(&cur->state->layout->outputs)) {
		wyo_output_layout_closest_point(cur->state->layout, NULL, lx, ly,
			&lx, &ly);
	} else {
		/*
		 * There is no mapping box for the input device and the
		 * output layout is empty.  This can happen for example
		 * when external monitors are turned off/disconnected.
		 * In this case, all (x,y) points are equally invalid,
		 * so leave the cursor in its current location (better
		 * from a user standpoint than warping it to (0,0)).
		 */
		return;
	}

	cursor_warp_unchecked(cur, lx, ly);
}

void wyo_cursor_absolute_to_layout_coords(struct wyo_cursor *cur,
		struct wlr_input_device *dev, double x, double y,
		double *lx, double *ly) {
	assert(cur->state->layout);

	struct wlr_box mapping;
	get_mapping(cur, dev, &mapping);
	if (wyo_box_empty(&mapping)) {
		wyo_output_layout_get_box(cur->state->layout, NULL, &mapping);
	}

	*lx = !isnan(x) ? mapping.width * x + mapping.x : cur->x;
	*ly = !isnan(y) ? mapping.height * y + mapping.y : cur->y;
}

void wyo_cursor_warp_absolute(struct wyo_cursor *cur,
		struct wlr_input_device *dev, double x, double y) {
	assert(cur->state->layout);

	double lx, ly;
	wyo_cursor_absolute_to_layout_coords(cur, dev, x, y, &lx, &ly);

	wyo_cursor_warp_closest(cur, dev, lx, ly);
}

void wyo_cursor_move(struct wyo_cursor *cur, struct wlr_input_device *dev,
		double delta_x, double delta_y) {
	assert(cur->state->layout);

	double lx = !isnan(delta_x) ? cur->x + delta_x : cur->x;
	double ly = !isnan(delta_y) ? cur->y + delta_y : cur->y;

	wyo_cursor_warp_closest(cur, dev, lx, ly);
}

static void cursor_output_cursor_reset_image(struct wyo_cursor_output_cursor *output_cursor) {
	output_cursor->xcursor = NULL;
	output_cursor->xcursor_index = 0;
	if (output_cursor->xcursor_timer != NULL) {
		wl_event_source_remove(output_cursor->xcursor_timer);
	}
	output_cursor->xcursor_timer = NULL;
}

static void cursor_update_outputs(struct wyo_cursor *cur);

void wyo_cursor_set_buffer(struct wyo_cursor *cur, struct wlr_buffer *buffer,
		int32_t hotspot_x, int32_t hotspot_y, float scale) {
	if (buffer == cur->state->buffer &&
			hotspot_x == cur->state->buffer_hotspot.x &&
			hotspot_y == cur->state->buffer_hotspot.y &&
			scale == cur->state->buffer_scale) {
		return;
	}

	cursor_reset_image(cur);

	if (buffer != NULL) {
		cur->state->buffer = wyo_buffer_lock(buffer);
		cur->state->buffer_hotspot.x = hotspot_x;
		cur->state->buffer_hotspot.y = hotspot_y;
		cur->state->buffer_scale = scale;
	}

	cursor_update_outputs(cur);
}

void wyo_cursor_unset_image(struct wyo_cursor *cur) {
	cursor_reset_image(cur);
	cursor_update_outputs(cur);
}

static void output_cursor_set_xcursor_image(struct wyo_cursor_output_cursor *output_cursor, size_t i);

static int handle_xcursor_timer(void *data) {
	struct wyo_cursor_output_cursor *output_cursor = data;
	size_t i = (output_cursor->xcursor_index + 1) % output_cursor->xcursor->image_count;
	output_cursor_set_xcursor_image(output_cursor, i);
	return 0;
}

static void output_cursor_set_xcursor_image(struct wyo_cursor_output_cursor *output_cursor, size_t i) {
	struct wlr_xcursor_image *image = output_cursor->xcursor->images[i];

	struct wlr_buffer *buffer = wyo_wlr_xcursor_image_get_buffer(image);
	wyo_output_cursor_set_buffer(output_cursor->output_cursor, buffer, image->hotspot_x, image->hotspot_y);

	output_cursor->xcursor_index = i;

	if (output_cursor->xcursor->image_count == 1 || image->delay == 0) {
		return;
	}

	if (output_cursor->xcursor_timer == NULL) {
		struct wl_event_loop *event_loop = output_cursor->output_cursor->output->event_loop;
		output_cursor->xcursor_timer =
			wl_event_loop_add_timer(event_loop, handle_xcursor_timer, output_cursor);
		if (output_cursor->xcursor_timer == NULL) {
			fprintf(stderr, "wl_event_loop_add_timer failed");
			return;
		}
	}

	wl_event_source_timer_update(output_cursor->xcursor_timer, image->delay);
}

static void cursor_output_cursor_update(struct wyo_cursor_output_cursor *output_cursor) {
	struct wyo_cursor *cur = output_cursor->cursor;
	struct wyo_output *output = output_cursor->output_cursor->output;

	cursor_output_cursor_reset_image(output_cursor);

	if (cur->state->buffer != NULL) {
		struct wlr_renderer *renderer = output->renderer;
		assert(renderer != NULL);

		struct wlr_buffer *buffer = cur->state->buffer;
		int32_t hotspot_x = cur->state->buffer_hotspot.x;
		int32_t hotspot_y = cur->state->buffer_hotspot.y;
		float scale = cur->state->buffer_scale;

		struct wlr_texture *texture = NULL;
		struct wlr_fbox src_box = {0};
		int dst_width = 0, dst_height = 0;
		if (buffer != NULL) {
			texture = wyo_texture_from_buffer(renderer, buffer);
			if (texture) {
				src_box = (struct wlr_fbox){
					.width = texture->width,
					.height = texture->height,
				};

				dst_width = texture->width / scale;
				dst_height = texture->height / scale;
			}
		}

		output_cursor_set_texture(output_cursor->output_cursor, texture, true,
			&src_box, dst_width, dst_height, WL_OUTPUT_TRANSFORM_NORMAL,
			hotspot_x, hotspot_y, NULL, 0);
	} else if (cur->state->surface != NULL) {
		struct wyo_surface *surface = (struct wyo_surface *)cur->state->surface;

		struct wlr_texture *texture = wyo_surface_get_texture(surface);
		int32_t hotspot_x = cur->state->surface_hotspot.x;
		int32_t hotspot_y = cur->state->surface_hotspot.y;

		struct wlr_fbox src_box;
		wyo_surface_get_buffer_source_box(surface, &src_box);
		int dst_width = surface->current.width;
		int dst_height = surface->current.height;

		struct wlr_linux_drm_syncobj_surface_v1_state *syncobj_surface_state =
			wyo_linux_drm_syncobj_v1_get_surface_state((struct wyo_surface *)surface);
		struct wlr_drm_syncobj_timeline *wait_timeline = NULL;
		uint64_t wait_point = 0;
		if (syncobj_surface_state != NULL) {
			wait_timeline = syncobj_surface_state->acquire_timeline;
			wait_point = syncobj_surface_state->acquire_point;
		}

		output_cursor_set_texture(output_cursor->output_cursor, texture, false,
			&src_box, dst_width, dst_height, surface->current.transform,
			hotspot_x, hotspot_y, wait_timeline, wait_point);

		if (syncobj_surface_state != NULL &&
				surface->buffer != NULL && surface->buffer->source != NULL &&
				(surface->current.committed & WYO_SURFACE_STATE_BUFFER)) {
			wyo_linux_drm_syncobj_v1_state_signal_release_with_buffer(syncobj_surface_state,
				surface->buffer->source);
		}

		if (output_cursor->output_cursor->visible) {
			wyo_surface_send_enter(surface, output);
		} else {
			wyo_surface_send_leave(surface, output);
		}

		float scale = 1;
		struct wyo_surface_output *surface_output;
		wl_list_for_each(surface_output, &surface->current_outputs, link) {
			if (surface_output->output->scale > scale) {
				scale = surface_output->output->scale;
			}
		}
		wyo_fractional_scale_v1_notify_scale(surface, scale);
		wyo_surface_set_preferred_buffer_scale(surface, ceil(scale));
	} else if (cur->state->xcursor_name != NULL) {
		struct wlr_xcursor_manager *manager = cur->state->xcursor_manager;
		const char *name = cur->state->xcursor_name;

		float scale = output->scale;
		wyo_wlr_xcursor_manager_load(manager, scale);
		struct wlr_xcursor *xcursor = wyo_wlr_xcursor_manager_get_xcursor(manager, name, scale);
		if (xcursor == NULL) {
			/* Try the default cursor: better the wrong image than an invisible
			 * (and therefore practically unusable) cursor */
			fprintf(stderr, "XCursor theme is missing '%s' cursor, falling back to 'default'", name);
			xcursor = wyo_wlr_xcursor_manager_get_xcursor(manager, "default", scale);
			if (xcursor == NULL) {
				fprintf(stderr, "XCursor theme is missing a 'default' cursor");
				wyo_output_cursor_set_buffer(output_cursor->output_cursor, NULL, 0, 0);
				return;
			}
		}

		output_cursor->xcursor = xcursor;
		output_cursor_set_xcursor_image(output_cursor, 0);
	} else {
		wyo_output_cursor_set_buffer(output_cursor->output_cursor, NULL, 0, 0);
	}
}

static void output_cursor_output_handle_output_commit(
		struct wl_listener *listener, void *data) {
	struct wyo_cursor_output_cursor *output_cursor =
		wl_container_of(listener, output_cursor, output_commit);
	const struct wyo_output_event_commit *event = data;

	if (event->state->committed & (WYO_OUTPUT_STATE_SCALE | WYO_OUTPUT_STATE_TRANSFORM
			| WYO_OUTPUT_STATE_ENABLED | WYO_OUTPUT_STATE_IMAGE_DESCRIPTION)) {
		cursor_output_cursor_update(output_cursor);
	}

	struct wyo_surface *surface = (struct wyo_surface *)output_cursor->cursor->state->surface;
	if (surface && output_cursor->output_cursor->visible &&
			(event->state->committed & WYO_OUTPUT_STATE_BUFFER)) {
		wyo_surface_send_frame_done(surface, &event->when);
	}
}

static void cursor_update_outputs(struct wyo_cursor *cur) {
	struct wyo_cursor_output_cursor *output_cursor;
	wl_list_for_each(output_cursor, &cur->state->output_cursors, link) {
		cursor_output_cursor_update(output_cursor);
	}
}

void wyo_cursor_set_xcursor(struct wyo_cursor *cur,
		struct wlr_xcursor_manager *manager, const char *name) {
	if (manager == cur->state->xcursor_manager &&
			cur->state->xcursor_name != NULL &&
			strcmp(name, cur->state->xcursor_name) == 0) {
		return;
	}

	cursor_reset_image(cur);

	char *copy = name ? strdup(name) : NULL;
	if (name && !copy) {
		return;
	}
	free(cur->state->xcursor_name);
	cur->state->xcursor_manager = manager;
	cur->state->xcursor_name = copy;

	cursor_update_outputs(cur);
}

static void cursor_handle_surface_destroy(struct wl_listener *listener, void *data) {
	struct wyo_cursor_state *state = wl_container_of(listener, state, surface_destroy);
	assert(state->surface != NULL);
	wyo_cursor_unset_image(&state->cursor);
}

static void cursor_handle_surface_commit(struct wl_listener *listener, void *data) {
	struct wyo_cursor_state *state = wl_container_of(listener, state, surface_commit);
	struct wyo_surface *surface = (struct wyo_surface *)state->surface;

	state->surface_hotspot.x -= surface->current.dx;
	state->surface_hotspot.y -= surface->current.dy;

	cursor_update_outputs(&state->cursor);
}

void wyo_cursor_set_surface(struct wyo_cursor *cur, struct wlr_surface *surface,
		int32_t hotspot_x, int32_t hotspot_y) {
	if (surface == NULL) {
		wyo_cursor_unset_image(cur);
		return;
	}

	if (surface == cur->state->surface &&
			hotspot_x == cur->state->surface_hotspot.x &&
			hotspot_y == cur->state->surface_hotspot.y) {
		return;
	}

	if (surface != cur->state->surface) {
		// Only send wl_surface.leave if the surface changes
		cursor_reset_image(cur);

		cur->state->surface = surface;

		wl_signal_add(&((struct wyo_surface *)surface)->events.destroy, &cur->state->surface_destroy);
		cur->state->surface_destroy.notify = cursor_handle_surface_destroy;
		wl_signal_add(&((struct wyo_surface *)surface)->events.commit, &cur->state->surface_commit);
		cur->state->surface_commit.notify = cursor_handle_surface_commit;
	}

	cur->state->surface_hotspot.x = hotspot_x;
	cur->state->surface_hotspot.y = hotspot_y;

	cursor_update_outputs(cur);
}

static void handle_pointer_motion(struct wl_listener *listener, void *data) {
	struct wlr_pointer_motion_event *event = data;
	struct wyo_cursor_device *device =
		wl_container_of(listener, device, motion);
	wl_signal_emit_mutable(&device->cursor->events.motion, event);
}

static void apply_output_transform(double *x, double *y,
		enum wl_output_transform transform) {
	double dx = 0.0, dy = 0.0;
	double width = 1.0, height = 1.0;

	switch (transform) {
	case WL_OUTPUT_TRANSFORM_NORMAL:
		dx = *x;
		dy = *y;
		break;
	case WL_OUTPUT_TRANSFORM_90:
		dx = height - *y;
		dy = *x;
		break;
	case WL_OUTPUT_TRANSFORM_180:
		dx = width - *x;
		dy = height - *y;
		break;
	case WL_OUTPUT_TRANSFORM_270:
		dx = *y;
		dy = width - *x;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED:
		dx = width - *x;
		dy = *y;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED_90:
		dx = *y;
		dy = *x;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED_180:
		dx = *x;
		dy = height - *y;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED_270:
		dx = height - *y;
		dy = width - *x;
		break;
	}
	*x = dx;
	*y = dy;
}


static struct wyo_output *get_mapped_output(struct wyo_cursor_device *cursor_device) {
	if (cursor_device->mapped_output) {
		return cursor_device->mapped_output;
	}

	struct wyo_cursor *cursor = cursor_device->cursor;
	assert(cursor);
	if (cursor->state->mapped_output) {
		return cursor->state->mapped_output;
	}
	return NULL;
}


static void handle_pointer_motion_absolute(struct wl_listener *listener,
		void *data) {
	struct wlr_pointer_motion_absolute_event *event = data;
	struct wyo_cursor_device *device =
		wl_container_of(listener, device, motion_absolute);

	struct wyo_output *output =
		get_mapped_output(device);
	if (output) {
		apply_output_transform(&event->x, &event->y, output->transform);
	}
	wl_signal_emit_mutable(&device->cursor->events.motion_absolute, event);
}

static void handle_pointer_button(struct wl_listener *listener, void *data) {
	struct wlr_pointer_button_event *event = data;
	struct wyo_cursor_device *device =
		wl_container_of(listener, device, button);
	wl_signal_emit_mutable(&device->cursor->events.button, event);
}

static void handle_pointer_axis(struct wl_listener *listener, void *data) {
	struct wlr_pointer_axis_event *event = data;
	struct wyo_cursor_device *device = wl_container_of(listener, device, axis);
	wl_signal_emit_mutable(&device->cursor->events.axis, event);
}

static void handle_pointer_frame(struct wl_listener *listener, void *data) {
	struct wyo_cursor_device *device = wl_container_of(listener, device, frame);
	wl_signal_emit_mutable(&device->cursor->events.frame, device->cursor);
}

static void handle_pointer_swipe_begin(struct wl_listener *listener, void *data) {
	struct wlr_pointer_swipe_begin_event *event = data;
	struct wyo_cursor_device *device = wl_container_of(listener, device, swipe_begin);
	wl_signal_emit_mutable(&device->cursor->events.swipe_begin, event);
}

static void handle_pointer_swipe_update(struct wl_listener *listener, void *data) {
	struct wlr_pointer_swipe_update_event *event = data;
	struct wyo_cursor_device *device = wl_container_of(listener, device, swipe_update);
	wl_signal_emit_mutable(&device->cursor->events.swipe_update, event);
}

static void handle_pointer_swipe_end(struct wl_listener *listener, void *data) {
	struct wlr_pointer_swipe_end_event *event = data;
	struct wyo_cursor_device *device = wl_container_of(listener, device, swipe_end);
	wl_signal_emit_mutable(&device->cursor->events.swipe_end, event);
}

static void handle_pointer_pinch_begin(struct wl_listener *listener, void *data) {
	struct wlr_pointer_pinch_begin_event *event = data;
	struct wyo_cursor_device *device = wl_container_of(listener, device, pinch_begin);
	wl_signal_emit_mutable(&device->cursor->events.pinch_begin, event);
}

static void handle_pointer_pinch_update(struct wl_listener *listener, void *data) {
	struct wlr_pointer_pinch_update_event *event = data;
	struct wyo_cursor_device *device = wl_container_of(listener, device, pinch_update);
	wl_signal_emit_mutable(&device->cursor->events.pinch_update, event);
}

static void handle_pointer_pinch_end(struct wl_listener *listener, void *data) {
	struct wlr_pointer_pinch_end_event *event = data;
	struct wyo_cursor_device *device = wl_container_of(listener, device, pinch_end);
	wl_signal_emit_mutable(&device->cursor->events.pinch_end, event);
}

static void handle_pointer_hold_begin(struct wl_listener *listener, void *data) {
	struct wlr_pointer_hold_begin_event *event = data;
	struct wyo_cursor_device *device = wl_container_of(listener, device, hold_begin);
	wl_signal_emit_mutable(&device->cursor->events.hold_begin, event);
}

static void handle_pointer_hold_end(struct wl_listener *listener, void *data) {
	struct wlr_pointer_hold_end_event *event = data;
	struct wyo_cursor_device *device = wl_container_of(listener, device, hold_end);
	wl_signal_emit_mutable(&device->cursor->events.hold_end, event);
}

static void handle_touch_up(struct wl_listener *listener, void *data) {
	struct wlr_touch_up_event *event = data;
	struct wyo_cursor_device *device;
	device = wl_container_of(listener, device, touch_up);
	wl_signal_emit_mutable(&device->cursor->events.touch_up, event);
}

static void handle_touch_down(struct wl_listener *listener, void *data) {
	struct wlr_touch_down_event *event = data;
	struct wyo_cursor_device *device;
	device = wl_container_of(listener, device, touch_down);

	struct wyo_output *output =
		get_mapped_output(device);
	if (output) {
		apply_output_transform(&event->x, &event->y, output->transform);
	}
	wl_signal_emit_mutable(&device->cursor->events.touch_down, event);
}

static void handle_touch_motion(struct wl_listener *listener, void *data) {
	struct wlr_touch_motion_event *event = data;
	struct wyo_cursor_device *device;
	device = wl_container_of(listener, device, touch_motion);

	struct wyo_output *output =
		get_mapped_output(device);
	if (output) {
		apply_output_transform(&event->x, &event->y, output->transform);
	}
	wl_signal_emit_mutable(&device->cursor->events.touch_motion, event);
}

static void handle_touch_cancel(struct wl_listener *listener, void *data) {
	struct wlr_touch_cancel_event *event = data;
	struct wyo_cursor_device *device;
	device = wl_container_of(listener, device, touch_cancel);
	wl_signal_emit_mutable(&device->cursor->events.touch_cancel, event);
}

static void handle_touch_frame(struct wl_listener *listener, void *data) {
	struct wyo_cursor_device *device =
		wl_container_of(listener, device, touch_frame);
	wl_signal_emit_mutable(&device->cursor->events.touch_frame, NULL);
}

static void handle_tablet_tool_tip(struct wl_listener *listener, void *data) {
	struct wlr_tablet_tool_tip_event *event = data;
	struct wyo_cursor_device *device;
	device = wl_container_of(listener, device, tablet_tool_tip);

	struct wyo_output *output =
		get_mapped_output(device);
	if (output) {
		apply_output_transform(&event->x, &event->y, output->transform);
	}
	wl_signal_emit_mutable(&device->cursor->events.tablet_tool_tip, event);
}

static void handle_tablet_tool_axis(struct wl_listener *listener, void *data) {
	struct wlr_tablet_tool_axis_event *event = data;
	struct wyo_cursor_device *device;
	device = wl_container_of(listener, device, tablet_tool_axis);

	struct wyo_output *output = get_mapped_output(device);
	if (output) {
		// In the case that only one axis received an event, rotating the input can
		// cause the change to actually happen on the other axis, as far as clients
		// are concerned.
		//
		// Here, we feed apply_output_transform NAN on the axis that didn't change,
		// and remap the axes flags based on whether it returns NAN itself.
		double x = event->updated_axes & WLR_TABLET_TOOL_AXIS_X ? event->x : NAN;
		double y = event->updated_axes & WLR_TABLET_TOOL_AXIS_Y ? event->y : NAN;

		apply_output_transform(&x, &y, output->transform);

		event->updated_axes &= ~(WLR_TABLET_TOOL_AXIS_X | WLR_TABLET_TOOL_AXIS_Y);
		event->x = event->y = 0;

		if (!isnan(x)) {
			event->updated_axes |= WLR_TABLET_TOOL_AXIS_X;
			event->x = x;
		}

		if (!isnan(y)) {
			event->updated_axes |= WLR_TABLET_TOOL_AXIS_Y;
			event->y = y;
		}
	}

	wl_signal_emit_mutable(&device->cursor->events.tablet_tool_axis, event);
}

static void handle_tablet_tool_button(struct wl_listener *listener,
		void *data) {
	struct wlr_tablet_tool_button_event *event = data;
	struct wyo_cursor_device *device;
	device = wl_container_of(listener, device, tablet_tool_button);
	wl_signal_emit_mutable(&device->cursor->events.tablet_tool_button, event);
}

static void handle_tablet_tool_proximity(struct wl_listener *listener,
		void *data) {
	struct wlr_tablet_tool_proximity_event *event = data;
	struct wyo_cursor_device *device;
	device = wl_container_of(listener, device, tablet_tool_proximity);

	struct wyo_output *output =
		get_mapped_output(device);
	if (output) {
		apply_output_transform(&event->x, &event->y, output->transform);
	}
	wl_signal_emit_mutable(&device->cursor->events.tablet_tool_proximity, event);
}

static void handle_device_destroy(struct wl_listener *listener, void *data) {
	struct wyo_cursor_device *c_device;
	c_device = wl_container_of(listener, c_device, destroy);
	wyo_cursor_detach_input_device(c_device->cursor, c_device->device);
}

static struct wyo_cursor_device *cursor_device_create(
		struct wyo_cursor *cursor, struct wlr_input_device *device) {
	struct wyo_cursor_device *c_device = calloc(1, sizeof(*c_device));
	if (!c_device) {
		fprintf(stderr, "Failed to allocate wyo_cursor_device");
		return NULL;
	}

	c_device->cursor = cursor;
	c_device->device = device;

	// listen to events
	wl_signal_add(&device->events.destroy, &c_device->destroy);
	c_device->destroy.notify = handle_device_destroy;

	switch (device->type) {
	case WLR_INPUT_DEVICE_POINTER:;
		struct wlr_pointer *pointer = wyo_pointer_from_input_device(device);

		wl_signal_add(&pointer->events.motion, &c_device->motion);
		c_device->motion.notify = handle_pointer_motion;

		wl_signal_add(&pointer->events.motion_absolute,
			&c_device->motion_absolute);
		c_device->motion_absolute.notify = handle_pointer_motion_absolute;

		wl_signal_add(&pointer->events.button, &c_device->button);
		c_device->button.notify = handle_pointer_button;

		wl_signal_add(&pointer->events.axis, &c_device->axis);
		c_device->axis.notify = handle_pointer_axis;

		wl_signal_add(&pointer->events.frame, &c_device->frame);
		c_device->frame.notify = handle_pointer_frame;

		wl_signal_add(&pointer->events.swipe_begin, &c_device->swipe_begin);
		c_device->swipe_begin.notify = handle_pointer_swipe_begin;

		wl_signal_add(&pointer->events.swipe_update, &c_device->swipe_update);
		c_device->swipe_update.notify = handle_pointer_swipe_update;

		wl_signal_add(&pointer->events.swipe_end, &c_device->swipe_end);
		c_device->swipe_end.notify = handle_pointer_swipe_end;

		wl_signal_add(&pointer->events.pinch_begin, &c_device->pinch_begin);
		c_device->pinch_begin.notify = handle_pointer_pinch_begin;

		wl_signal_add(&pointer->events.pinch_update, &c_device->pinch_update);
		c_device->pinch_update.notify = handle_pointer_pinch_update;

		wl_signal_add(&pointer->events.pinch_end, &c_device->pinch_end);
		c_device->pinch_end.notify = handle_pointer_pinch_end;

		wl_signal_add(&pointer->events.hold_begin, &c_device->hold_begin);
		c_device->hold_begin.notify = handle_pointer_hold_begin;

		wl_signal_add(&pointer->events.hold_end, &c_device->hold_end);
		c_device->hold_end.notify = handle_pointer_hold_end;

		break;
	case WLR_INPUT_DEVICE_TOUCH:;
		struct wlr_touch *touch = wyo_touch_from_input_device(device);

		wl_signal_add(&touch->events.motion, &c_device->touch_motion);
		c_device->touch_motion.notify = handle_touch_motion;

		wl_signal_add(&touch->events.down, &c_device->touch_down);
		c_device->touch_down.notify = handle_touch_down;

		wl_signal_add(&touch->events.up, &c_device->touch_up);
		c_device->touch_up.notify = handle_touch_up;

		wl_signal_add(&touch->events.cancel, &c_device->touch_cancel);
		c_device->touch_cancel.notify = handle_touch_cancel;

		wl_signal_add(&touch->events.frame, &c_device->touch_frame);
		c_device->touch_frame.notify = handle_touch_frame;

		break;
	case WLR_INPUT_DEVICE_TABLET:;
		struct wlr_tablet *tablet = wyo_tablet_from_input_device(device);

		wl_signal_add(&tablet->events.tip, &c_device->tablet_tool_tip);
		c_device->tablet_tool_tip.notify = handle_tablet_tool_tip;

		wl_signal_add(&tablet->events.proximity,
			&c_device->tablet_tool_proximity);
		c_device->tablet_tool_proximity.notify = handle_tablet_tool_proximity;

		wl_signal_add(&tablet->events.axis, &c_device->tablet_tool_axis);
		c_device->tablet_tool_axis.notify = handle_tablet_tool_axis;

		wl_signal_add(&tablet->events.button, &c_device->tablet_tool_button);
		c_device->tablet_tool_button.notify = handle_tablet_tool_button;

		break;

	default:
		abort(); // unreachable
	}

	wl_list_insert(&cursor->state->devices, &c_device->link);

	return c_device;
}

void wyo_cursor_attach_input_device(struct wyo_cursor *cur,
		struct wlr_input_device *dev) {
	switch (dev->type) {
	case WLR_INPUT_DEVICE_POINTER:
	case WLR_INPUT_DEVICE_TOUCH:
	case WLR_INPUT_DEVICE_TABLET:
		break;
	default:
		fprintf(stderr, "only device types of pointer, touch or tablet tool"
				"are supported");
		return;
	}

	// make sure it is not already attached
	struct wyo_cursor_device *_dev;
	wl_list_for_each(_dev, &cur->state->devices, link) {
		if (_dev->device == dev) {
			return;
		}
	}

	cursor_device_create(cur, dev);
}

void wyo_cursor_detach_input_device(struct wyo_cursor *cur,
		struct wlr_input_device *dev) {
	struct wyo_cursor_device *c_device, *tmp = NULL;
	wl_list_for_each_safe(c_device, tmp, &cur->state->devices, link) {
		if (c_device->device == dev) {
			cursor_device_destroy(c_device);
		}
	}
}

static void handle_layout_destroy_core(struct wl_listener *listener, void *data) {
	struct wyo_cursor_state *state =
		wl_container_of(listener, state, layout_destroy);
	cursor_detach_output_layout(&state->cursor);
}

static void handle_layout_output_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_cursor_output_cursor *output_cursor =
		wl_container_of(listener, output_cursor, layout_output_destroy);
	output_cursor_destroy(output_cursor);
}

static void layout_add(struct wyo_cursor_state *state,
		struct wyo_output_layout_output *l_output) {
	struct wyo_cursor_output_cursor *output_cursor;
	wl_list_for_each(output_cursor, &state->output_cursors, link) {
		if (output_cursor->output_cursor->output == l_output->output) {
			return; // already added
		}
	}

	output_cursor = calloc(1, sizeof(*output_cursor));
	if (output_cursor == NULL) {
		fprintf(stderr, "Failed to allocate wyo_cursor_output_cursor");
		return;
	}
	output_cursor->cursor = &state->cursor;

	output_cursor->output_cursor = wyo_output_cursor_create(l_output->output);
	if (output_cursor->output_cursor == NULL) {
		fprintf(stderr, "Failed to create wyo_output_cursor");
		free(output_cursor);
		return;
	}

	output_cursor->layout_output_destroy.notify = handle_layout_output_destroy;
	wl_signal_add(&l_output->events.destroy,
		&output_cursor->layout_output_destroy);

	wl_list_insert(&state->output_cursors, &output_cursor->link);

	wl_signal_add(&output_cursor->output_cursor->output->events.commit,
		&output_cursor->output_commit);
	output_cursor->output_commit.notify = output_cursor_output_handle_output_commit;

	output_cursor_move(output_cursor);
	cursor_output_cursor_update(output_cursor);
}

static void handle_layout_add_core(struct wl_listener *listener, void *data) {
	struct wyo_cursor_state *state =
		wl_container_of(listener, state, layout_add);
	struct wyo_output_layout_output *l_output = data;
	layout_add(state, l_output);
}

static void handle_layout_change_core(struct wl_listener *listener, void *data) {
	struct wyo_cursor_state *state =
		wl_container_of(listener, state, layout_change);
	struct wyo_output_layout *layout = data;

	if (!wyo_output_layout_contains_point(layout, NULL, state->cursor.x,
			state->cursor.y) && !wl_list_empty(&layout->outputs)) {
		// the output we were on has gone away so go to the closest boundary
		// point (unless the layout is empty; compare warp_closest())
		double x, y;
		wyo_output_layout_closest_point(layout, NULL, state->cursor.x,
			state->cursor.y, &x, &y);

		cursor_warp_unchecked(&state->cursor, x, y);
	}
}

void wyo_cursor_attach_output_layout(struct wyo_cursor *cur,
		struct wyo_output_layout *l) {
	cursor_detach_output_layout(cur);

	if (l == NULL) {
		return;
	}

	wl_signal_add(&l->events.add, &cur->state->layout_add);
	cur->state->layout_add.notify = handle_layout_add_core;
	wl_signal_add(&l->events.change, &cur->state->layout_change);
	cur->state->layout_change.notify = handle_layout_change_core;
	wl_signal_add(&l->events.destroy, &cur->state->layout_destroy);
	cur->state->layout_destroy.notify = handle_layout_destroy_core;

	cur->state->layout = l;

	struct wyo_output_layout_output *l_output;
	wl_list_for_each(l_output, &l->outputs, link) {
		layout_add(cur->state, l_output);
	}
}

void wyo_cursor_map_to_output(struct wyo_cursor *cur,
		struct wyo_output *output) {
	cur->state->mapped_output = output;
}

void wyo_cursor_map_input_to_output(struct wyo_cursor *cur,
		struct wlr_input_device *dev, struct wyo_output *output) {
	struct wyo_cursor_device *c_device = get_cursor_device(cur, dev);
	if (!c_device) {
		fprintf(stderr, "Cannot map device \"%s\" to output"
			" (not found in this cursor)", dev->name);
		return;
	}

	c_device->mapped_output = output;
}

void wyo_cursor_map_to_region(struct wyo_cursor *cur,
		const struct wlr_box *box) {
	cur->state->mapped_box = wyo_box_empty(box) ? (struct wlr_box){0} : *box;
}

void wyo_cursor_map_input_to_region(struct wyo_cursor *cur,
		struct wlr_input_device *dev, const struct wlr_box *box) {
	struct wyo_cursor_device *c_device = get_cursor_device(cur, dev);
	if (!c_device) {
		fprintf(stderr, "Cannot map device \"%s\" to geometry (not found in"
			"this cursor)", dev->name);
		return;
	}

	c_device->mapped_box = wyo_box_empty(box) ? (struct wlr_box){0} : *box;
}

#pragma GCC diagnostic pop

/* Output layer, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

struct wyo_output_layer *wyo_output_layer_create(struct wyo_output *output) {
	struct wyo_output_layer *layer = calloc(1, sizeof(*layer));
	if (layer == NULL) {
		return NULL;
	}

	wl_list_insert(&output->layers, &layer->link);
	wyo_addon_set_init(&layer->addons);

	wl_signal_init(&layer->events.feedback);

	return layer;
}

void wyo_output_layer_destroy(struct wyo_output_layer *layer) {
	if (layer == NULL) {
		return;
	}

	wyo_addon_set_finish(&layer->addons);

	assert(wl_list_empty(&layer->events.feedback.listener_list));

	wl_list_remove(&layer->link);
	free(layer);
}

#pragma GCC diagnostic pop

/* Output transform helpers, ported in-tree from wlroots 0.20.2 (MIT). */
enum wl_output_transform wyo_output_transform_invert(enum wl_output_transform tr) {
	if ((tr & WL_OUTPUT_TRANSFORM_90) && !(tr & WL_OUTPUT_TRANSFORM_FLIPPED)) {
		tr ^= WL_OUTPUT_TRANSFORM_180;
	}
	return tr;
}
enum wl_output_transform wyo_output_transform_compose(enum wl_output_transform tr_a, enum wl_output_transform tr_b) {
	uint32_t flipped = (tr_a ^ tr_b) & WL_OUTPUT_TRANSFORM_FLIPPED;
	uint32_t rotation_mask = WL_OUTPUT_TRANSFORM_90 | WL_OUTPUT_TRANSFORM_180;
	uint32_t rotated;
	if (tr_b & WL_OUTPUT_TRANSFORM_FLIPPED) {
		rotated = (tr_b - tr_a) & rotation_mask;
	} else {
		rotated = (tr_a + tr_b) & rotation_mask;
	}
	return flipped | rotated;
}
void wyo_output_transform_coords(enum wl_output_transform tr, int *x, int *y) {
	if (tr & WL_OUTPUT_TRANSFORM_90) {
		int tmp = *x;
		*x = *y;
		*y = tmp;
	}
}

bool wyo_output_env_parse_bool(const char *option) {
	const char *env = getenv(option);
	if (!env || strcmp(env, "0") == 0) return false;
	if (strcmp(env, "1") == 0) return true;
	fprintf(stderr, "Unknown %s option: %s\n", option, env);
	return false;
}

/* Screencopy (zwlr_screencopy_manager_v1), ported in-tree from wlroots 0.20.2 (MIT). */
#define SCREENCOPY_MANAGER_VERSION 3

struct screencopy_damage {
	struct wl_list link;
	struct wyo_output *output;
	struct pixman_region32 damage;
	struct wl_listener output_precommit;
	struct wl_listener output_destroy;
};

static const struct zwlr_screencopy_frame_v1_interface screencopy_frame_impl;

static struct screencopy_damage *screencopy_damage_find(
		struct wlr_screencopy_v1_client *client,
		struct wyo_output *output) {
	struct screencopy_damage *damage;

	wl_list_for_each(damage, &client->damages, link) {
		if (damage->output == output) {
			return damage;
		}
	}

	return NULL;
}

static void screencopy_damage_accumulate(struct screencopy_damage *damage,
		const struct wyo_output_state *state) {
	struct pixman_region32 *region = &damage->damage;
	struct wyo_output *output = damage->output;

	if (state->committed & WYO_OUTPUT_STATE_DAMAGE) {
		// If the compositor submitted damage, copy it over
		pixman_region32_union(region, region, &state->damage);
		pixman_region32_intersect_rect(region, region, 0, 0,
			output->width, output->height);
	} else if (state->committed & WYO_OUTPUT_STATE_BUFFER) {
		// If the compositor did not submit damage but did submit a buffer
		// damage everything
		pixman_region32_union_rect(region, region, 0, 0,
			output->width, output->height);
	}
}

static void screencopy_damage_handle_output_precommit(
		struct wl_listener *listener, void *data) {
	(void)data;
	struct screencopy_damage *damage =
		wl_container_of(listener, damage, output_precommit);
	const struct wyo_output_event_precommit *event = data;
	screencopy_damage_accumulate(damage, event->state);
}

static void screencopy_damage_destroy(struct screencopy_damage *damage) {
	wl_list_remove(&damage->output_destroy.link);
	wl_list_remove(&damage->output_precommit.link);
	wl_list_remove(&damage->link);
	pixman_region32_fini(&damage->damage);
	free(damage);
}

static void screencopy_damage_handle_output_destroy(
		struct wl_listener *listener, void *data) {
	struct screencopy_damage *damage =
		wl_container_of(listener, damage, output_destroy);
	(void)data;
	screencopy_damage_destroy(damage);
}

static struct screencopy_damage *screencopy_damage_create(
		struct wlr_screencopy_v1_client *client,
		struct wyo_output *output) {
	struct screencopy_damage *damage = calloc(1, sizeof(*damage));
	if (!damage) {
		return NULL;
	}

	damage->output = output;
	pixman_region32_init_rect(&damage->damage, 0, 0, output->width,
		output->height);
	wl_list_insert(&client->damages, &damage->link);

	wl_signal_add(&output->events.precommit, &damage->output_precommit);
	damage->output_precommit.notify =
		screencopy_damage_handle_output_precommit;

	wl_signal_add(&output->events.destroy, &damage->output_destroy);
	damage->output_destroy.notify = screencopy_damage_handle_output_destroy;

	return damage;
}

static struct screencopy_damage *screencopy_damage_get_or_create(
		struct wlr_screencopy_v1_client *client,
		struct wyo_output *output) {
	struct screencopy_damage *damage = screencopy_damage_find(client, output);
	return damage ? damage : screencopy_damage_create(client, output);
}

static void screencopy_client_unref(struct wlr_screencopy_v1_client *client) {
	assert(client->ref > 0);

	if (--client->ref != 0) {
		return;
	}

	struct screencopy_damage *damage, *tmp_damage;
	wl_list_for_each_safe(damage, tmp_damage, &client->damages, link) {
		screencopy_damage_destroy(damage);
	}

	free(client);
}

static struct wlr_screencopy_frame_v1 *screencopy_frame_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwlr_screencopy_frame_v1_interface, &screencopy_frame_impl));
	return wl_resource_get_user_data(resource);
}

static void screencopy_frame_destroy(struct wlr_screencopy_frame_v1 *frame) {
	if (frame == NULL) {
		return;
	}
	if (frame->output != NULL && frame->buffer != NULL) {
		wyo_output_lock_attach_render((struct wyo_output *)frame->output, false);
		if (frame->cursor_locked) {
			wyo_output_lock_software_cursors((struct wyo_output *)frame->output, false);
		}
	}
	wl_list_remove(&frame->link);
	wl_list_remove(&frame->output_commit.link);
	wl_list_remove(&frame->output_destroy.link);
	// Make the frame resource inert
	wl_resource_set_user_data(frame->resource, NULL);
	wyo_buffer_unlock(frame->buffer);
	screencopy_client_unref(frame->client);
	free(frame);
}

static void screencopy_frame_send_damage(struct wlr_screencopy_frame_v1 *frame) {
	if (!frame->with_damage) {
		return;
	}

	struct screencopy_damage *damage =
		screencopy_damage_get_or_create(frame->client, (struct wyo_output *)frame->output);
	if (damage == NULL) {
		return;
	}

	int n_boxes;
	const pixman_box32_t *boxes = pixman_region32_rectangles(&damage->damage, &n_boxes);
	for (int i = 0; i < n_boxes; i++) {
		const pixman_box32_t *box = &boxes[i];

		int damage_x = box->x1;
		int damage_y = box->y1;
		int damage_width = box->x2 - box->x1;
		int damage_height = box->y2 - box->y1;

		zwlr_screencopy_frame_v1_send_damage(frame->resource,
			damage_x, damage_y, damage_width, damage_height);
	}

	pixman_region32_clear(&damage->damage);
}

static void screencopy_frame_send_ready(struct wlr_screencopy_frame_v1 *frame,
		struct timespec *when) {
	time_t tv_sec = when->tv_sec;
	uint32_t tv_sec_hi = (sizeof(tv_sec) > 4) ? tv_sec >> 32 : 0;
	uint32_t tv_sec_lo = tv_sec & 0xFFFFFFFF;
	zwlr_screencopy_frame_v1_send_ready(frame->resource,
		tv_sec_hi, tv_sec_lo, when->tv_nsec);
}

static bool screencopy_frame_shm_copy(struct wlr_screencopy_frame_v1 *frame,
		struct wlr_buffer *src_buffer) {
	struct wyo_output *output = (struct wyo_output *)frame->output;
	struct wlr_renderer *renderer = output->renderer;
	assert(renderer);

	void *data;
	uint32_t format;
	size_t stride;
	if (!wyo_buffer_begin_data_ptr_access(frame->buffer,
			WLR_BUFFER_DATA_PTR_ACCESS_WRITE, &data, &format, &stride)) {
		return false;
	}

	bool ok = false;

	struct wlr_texture *texture = wyo_texture_from_buffer(renderer, src_buffer);
	if (!texture) {
		wlr_log(WLR_DEBUG, "Failed to grab a texture from a buffer during shm screencopy");
		goto out;
	}

	ok = wyo_texture_read_pixels(texture, &(struct wlr_texture_read_pixels_options) {
		.data = data,
		.format = format,
		.stride = stride,
		.src_box = frame->box,
	});

	wyo_texture_destroy(texture);

out:
	wyo_buffer_end_data_ptr_access(frame->buffer);

	if (!ok) {
		wlr_log(WLR_DEBUG, "Failed to copy to destination during shm screencopy");
	}

	return ok;
}

static bool screencopy_frame_dma_copy(struct wlr_screencopy_frame_v1 *frame,
		struct wlr_buffer *src_buffer) {
	struct wlr_buffer *dst_buffer = frame->buffer;
	struct wyo_output *output = (struct wyo_output *)frame->output;
	struct wlr_renderer *renderer = output->renderer;
	assert(renderer);

	struct wlr_texture *src_tex =
		wyo_texture_from_buffer(renderer, src_buffer);
	if (src_tex == NULL) {
		wlr_log(WLR_DEBUG, "Failed to grab a texture from a buffer during dma screencopy");
		return false;
	}

	bool ok = false;

	struct wlr_render_pass *pass =
		wyo_renderer_begin_buffer_pass(renderer, dst_buffer, NULL);
	if (!pass) {
		goto out;
	}

	wyo_render_pass_add_texture(pass, &(struct wlr_render_texture_options) {
		.texture = src_tex,
		.blend_mode = WLR_RENDER_BLEND_MODE_NONE,
		.dst_box = (struct wlr_box){
			.width = dst_buffer->width,
			.height = dst_buffer->height,
		},
		.src_box = (struct wlr_fbox){
			.x = frame->box.x,
			.y = frame->box.y,
			.width = frame->box.width,
			.height = frame->box.height,
		},
	});

	ok = wyo_render_pass_submit(pass);

out:
	wyo_texture_destroy(src_tex);

	if (!ok) {
		wlr_log(WLR_DEBUG, "Failed to render to destination during dma screencopy");
	}

	return ok;
}

static void screencopy_frame_handle_output_commit(struct wl_listener *listener,
		void *data) {
	struct wlr_screencopy_frame_v1 *frame =
		wl_container_of(listener, frame, output_commit);
	struct wyo_output_event_commit *event = data;
	struct wyo_output *output = (struct wyo_output *)frame->output;

	if (event->state->committed & WYO_OUTPUT_STATE_ENABLED && !output->enabled) {
		goto err;
	}

	if (!(event->state->committed & WYO_OUTPUT_STATE_BUFFER)) {
		return;
	}

	if (!frame->buffer) {
		return;
	}

	if (frame->with_damage) {
		struct screencopy_damage *damage =
			screencopy_damage_get_or_create(frame->client, output);
		if (damage && pixman_region32_empty(&damage->damage)) {
			return;
		}
	}

	wl_list_remove(&frame->output_commit.link);
	wl_list_init(&frame->output_commit.link);

	struct wlr_buffer *src_buffer = event->state->buffer;
	if (frame->box.x < 0 || frame->box.y < 0 ||
			frame->box.x + frame->box.width > src_buffer->width ||
			frame->box.y + frame->box.height > src_buffer->height) {
		goto err;
	}

	switch (frame->buffer_cap) {
	case WLR_BUFFER_CAP_DMABUF:
		if (!screencopy_frame_dma_copy(frame, src_buffer)) {
			goto err;
		}
		break;
	case WLR_BUFFER_CAP_DATA_PTR:
		if (!screencopy_frame_shm_copy(frame, src_buffer)) {
			goto err;
		}
		break;
	default:
		abort(); // unreachable
	}

	zwlr_screencopy_frame_v1_send_flags(frame->resource, 0);
	screencopy_frame_send_damage(frame);
	screencopy_frame_send_ready(frame, &event->when);
	screencopy_frame_destroy(frame);
	return;

err:
	zwlr_screencopy_frame_v1_send_failed(frame->resource);
	screencopy_frame_destroy(frame);
}

static void screencopy_frame_handle_output_destroy(struct wl_listener *listener,
		void *data) {
	struct wlr_screencopy_frame_v1 *frame =
		wl_container_of(listener, frame, output_destroy);
	(void)data;
	zwlr_screencopy_frame_v1_send_failed(frame->resource);
	screencopy_frame_destroy(frame);
}

static void screencopy_frame_handle_copy(struct wl_client *wl_client,
		struct wl_resource *frame_resource,
		struct wl_resource *buffer_resource) {
	(void)wl_client;
	struct wlr_screencopy_frame_v1 *frame = screencopy_frame_from_resource(frame_resource);
	if (frame == NULL) {
		return;
	}

	struct wyo_output *output = (struct wyo_output *)frame->output;

	if (!output->enabled) {
		zwlr_screencopy_frame_v1_send_failed(frame->resource);
		screencopy_frame_destroy(frame);
		return;
	}

	struct wlr_buffer *buffer = wyo_buffer_try_from_resource(buffer_resource);
	if (buffer == NULL) {
		wl_resource_post_error(frame->resource,
			ZWLR_SCREENCOPY_FRAME_V1_ERROR_INVALID_BUFFER,
			"invalid buffer");
		return;
	}

	if (buffer->width != frame->box.width || buffer->height != frame->box.height) {
		wl_resource_post_error(frame->resource,
			ZWLR_SCREENCOPY_FRAME_V1_ERROR_INVALID_BUFFER,
			"invalid buffer dimensions");
		return;
	}

	if (frame->buffer != NULL) {
		wl_resource_post_error(frame->resource,
			ZWLR_SCREENCOPY_FRAME_V1_ERROR_ALREADY_USED,
			"frame already used");
		return;
	}

	enum wlr_buffer_cap cap;
	struct wlr_dmabuf_attributes dmabuf;
	void *data;
	uint32_t format;
	size_t stride;
	if (wyo_buffer_get_dmabuf(buffer, &dmabuf)) {
		cap = WLR_BUFFER_CAP_DMABUF;

		if (dmabuf.format != frame->dmabuf_format) {
			wl_resource_post_error(frame->resource,
				ZWLR_SCREENCOPY_FRAME_V1_ERROR_INVALID_BUFFER,
				"invalid buffer format");
			return;
		}
	} else if (wyo_buffer_begin_data_ptr_access(buffer,
			WLR_BUFFER_DATA_PTR_ACCESS_WRITE, &data, &format, &stride)) {
		wyo_buffer_end_data_ptr_access(buffer);

		cap = WLR_BUFFER_CAP_DATA_PTR;

		if (format != frame->shm_format) {
			wl_resource_post_error(frame->resource,
				ZWLR_SCREENCOPY_FRAME_V1_ERROR_INVALID_BUFFER,
				"invalid buffer format");
			return;
		}
		if (stride != (size_t)frame->shm_stride) {
			wl_resource_post_error(frame->resource,
				ZWLR_SCREENCOPY_FRAME_V1_ERROR_INVALID_BUFFER,
				"invalid buffer stride");
			return;
		}
	} else {
		wl_resource_post_error(frame->resource,
			ZWLR_SCREENCOPY_FRAME_V1_ERROR_INVALID_BUFFER,
			"unsupported buffer type");
		return;
	}

	frame->buffer = buffer;
	frame->buffer_cap = cap;

	wl_signal_add(&output->events.commit, &frame->output_commit);
	frame->output_commit.notify = screencopy_frame_handle_output_commit;

	// Request a frame because we can't assume that the current front buffer is still usable. It may
	// have been released already, and we shouldn't lock it here because compositors want to render
	// into the least damaged buffer.
	wyo_output_update_needs_frame(output);

	wyo_output_lock_attach_render(output, true);
	if (frame->overlay_cursor) {
		wyo_output_lock_software_cursors(output, true);
		frame->cursor_locked = true;
	}
}

static void screencopy_frame_handle_copy_with_damage(struct wl_client *wl_client,
		struct wl_resource *frame_resource,
		struct wl_resource *buffer_resource) {
	struct wlr_screencopy_frame_v1 *frame = screencopy_frame_from_resource(frame_resource);
	if (frame == NULL) {
		return;
	}
	frame->with_damage = true;
	screencopy_frame_handle_copy(wl_client, frame_resource, buffer_resource);
}

static void screencopy_frame_handle_destroy(struct wl_client *wl_client,
		struct wl_resource *frame_resource) {
	(void)wl_client;
	wl_resource_destroy(frame_resource);
}

static const struct zwlr_screencopy_frame_v1_interface screencopy_frame_impl = {
	.copy = screencopy_frame_handle_copy,
	.destroy = screencopy_frame_handle_destroy,
	.copy_with_damage = screencopy_frame_handle_copy_with_damage,
};

static void screencopy_frame_handle_resource_destroy(struct wl_resource *frame_resource) {
	struct wlr_screencopy_frame_v1 *frame = screencopy_frame_from_resource(frame_resource);
	screencopy_frame_destroy(frame);
}


static const struct zwlr_screencopy_manager_v1_interface screencopy_manager_impl;

static struct wlr_screencopy_v1_client *screencopy_client_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwlr_screencopy_manager_v1_interface, &screencopy_manager_impl));
	return wl_resource_get_user_data(resource);
}

static void screencopy_capture_output(struct wl_client *wl_client,
		struct wlr_screencopy_v1_client *client, uint32_t version,
		uint32_t id, int32_t overlay_cursor, struct wyo_output *output,
		const struct wlr_box *box) {
	struct wlr_screencopy_frame_v1 *frame = calloc(1, sizeof(*frame));
	if (frame == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}
	frame->output = (struct wlr_output *)output;
	frame->overlay_cursor = !!overlay_cursor;

	frame->resource = wl_resource_create(wl_client,
		&zwlr_screencopy_frame_v1_interface, version, id);
	if (frame->resource == NULL) {
		free(frame);
		wl_client_post_no_memory(wl_client);
		return;
	}
	wl_resource_set_implementation(frame->resource, &screencopy_frame_impl, frame,
		screencopy_frame_handle_resource_destroy);

	if (output == NULL || !output->enabled) {
		wl_resource_set_user_data(frame->resource, NULL);
		zwlr_screencopy_frame_v1_send_failed(frame->resource);
		free(frame);
		return;
	}

	frame->client = client;
	client->ref++;

	wl_list_insert(&client->manager->frames, &frame->link);

	wl_list_init(&frame->output_commit.link);

	wl_signal_add(&output->events.destroy, &frame->output_destroy);
	frame->output_destroy.notify = screencopy_frame_handle_output_destroy;

	struct wlr_renderer *renderer = output->renderer;
	assert(renderer);

	if (!wyo_output_configure_primary_swapchain(output, NULL, &output->swapchain)) {
		goto error;
	}

	struct wlr_buffer *buffer = wyo_swapchain_acquire(output->swapchain);
	if (buffer == NULL) {
		goto error;
	}

	struct wlr_texture *texture = wyo_texture_from_buffer(renderer, buffer);
	wyo_buffer_unlock(buffer);
	if (!texture) {
		goto error;
	}

	frame->shm_format = wyo_texture_preferred_read_format(texture);
	wyo_texture_destroy(texture);

	if (frame->shm_format == DRM_FORMAT_INVALID) {
		wlr_log(WLR_ERROR,
			"Failed to capture output: no read format supported by renderer");
		goto error;
	}
	const struct wlr_pixel_format_info *shm_info =
		drm_get_pixel_format_info(frame->shm_format);
	if (!shm_info) {
		wlr_log(WLR_ERROR,
			"Failed to capture output: no pixel format info matching read format");
		goto error;
	}

	if (output->allocator &&
			(output->allocator->buffer_caps & WLR_BUFFER_CAP_DMABUF)) {
		frame->dmabuf_format = output->render_format;
	} else {
		frame->dmabuf_format = DRM_FORMAT_INVALID;
	}

	struct wlr_box buffer_box = {0};
	if (box == NULL) {
		buffer_box.width = output->width;
		buffer_box.height = output->height;
	} else {
		int ow, oh;
		wyo_output_effective_resolution(output, &ow, &oh);

		buffer_box = *box;

		wyo_box_transform(&buffer_box, &buffer_box,
			wyo_output_transform_invert(output->transform), ow, oh);
		buffer_box.x *= output->scale;
		buffer_box.y *= output->scale;
		buffer_box.width *= output->scale;
		buffer_box.height *= output->scale;
	}

	frame->box = buffer_box;
	frame->shm_stride = pixel_format_info_min_stride(shm_info, buffer_box.width);

	zwlr_screencopy_frame_v1_send_buffer(frame->resource,
		convert_drm_format_to_wl_shm(frame->shm_format),
		buffer_box.width, buffer_box.height, frame->shm_stride);

	if (version >= 3) {
		if (frame->dmabuf_format != DRM_FORMAT_INVALID) {
			zwlr_screencopy_frame_v1_send_linux_dmabuf(
					frame->resource, frame->dmabuf_format,
					buffer_box.width, buffer_box.height);
		}

		zwlr_screencopy_frame_v1_send_buffer_done(frame->resource);
	}

	return;

error:
	zwlr_screencopy_frame_v1_send_failed(frame->resource);
	screencopy_frame_destroy(frame);
}

static void screencopy_manager_handle_capture_output(struct wl_client *wl_client,
		struct wl_resource *manager_resource, uint32_t id,
		int32_t overlay_cursor, struct wl_resource *output_resource) {
	struct wlr_screencopy_v1_client *client =
		screencopy_client_from_resource(manager_resource);
	uint32_t version = wl_resource_get_version(manager_resource);
	struct wyo_output *output = wyo_output_from_resource(output_resource);

	screencopy_capture_output(wl_client, client, version, id, overlay_cursor, output,
		NULL);
}

static void screencopy_manager_handle_capture_output_region(struct wl_client *wl_client,
		struct wl_resource *manager_resource, uint32_t id,
		int32_t overlay_cursor, struct wl_resource *output_resource,
		int32_t x, int32_t y, int32_t width, int32_t height) {
	struct wlr_screencopy_v1_client *client =
		screencopy_client_from_resource(manager_resource);
	uint32_t version = wl_resource_get_version(manager_resource);
	struct wyo_output *output = wyo_output_from_resource(output_resource);

	struct wlr_box box = {
		.x = x,
		.y = y,
		.width = width,
		.height = height,
	};
	screencopy_capture_output(wl_client, client, version, id, overlay_cursor, output,
		&box);
}

static void screencopy_manager_handle_destroy(struct wl_client *wl_client,
		struct wl_resource *manager_resource) {
	(void)wl_client;
	wl_resource_destroy(manager_resource);
}

static const struct zwlr_screencopy_manager_v1_interface screencopy_manager_impl = {
	.capture_output = screencopy_manager_handle_capture_output,
	.capture_output_region = screencopy_manager_handle_capture_output_region,
	.destroy = screencopy_manager_handle_destroy,
};

static void screencopy_manager_handle_resource_destroy(struct wl_resource *resource) {
	struct wlr_screencopy_v1_client *client =
		screencopy_client_from_resource(resource);
	screencopy_client_unref(client);
}

static void screencopy_manager_bind(struct wl_client *wl_client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_screencopy_manager_v1 *manager = data;

	struct wlr_screencopy_v1_client *client = calloc(1, sizeof(*client));
	if (client == NULL) {
		goto failure;
	}

	struct wl_resource *resource = wl_resource_create(wl_client,
		&zwlr_screencopy_manager_v1_interface, version, id);
	if (resource == NULL) {
		goto failure;
	}

	client->ref = 1;
	client->manager = manager;
	wl_list_init(&client->damages);

	wl_resource_set_implementation(resource, &screencopy_manager_impl, client,
		screencopy_manager_handle_resource_destroy);

	return;
failure:
	free(client);
	wl_client_post_no_memory(wl_client);
}

static void screencopy_handle_display_destroy(struct wl_listener *listener, void *data) {
	(void)data;
	struct wlr_screencopy_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	wl_signal_emit_mutable(&manager->events.destroy, manager);

	assert(wl_list_empty(&manager->events.destroy.listener_list));

	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

struct wlr_screencopy_manager_v1 *wyo_screencopy_manager_v1_create(
		struct wl_display *display) {
	struct wlr_screencopy_manager_v1 *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		return NULL;
	}

	manager->global = wl_global_create(display,
		&zwlr_screencopy_manager_v1_interface, SCREENCOPY_MANAGER_VERSION,
		manager, screencopy_manager_bind);
	if (manager->global == NULL) {
		free(manager);
		return NULL;
	}
	wl_list_init(&manager->frames);

	wl_signal_init(&manager->events.destroy);

	manager->display_destroy.notify = screencopy_handle_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}


/* ------------------------------------------------------------------ */
/* ext-image-copy-capture-v1 + ext-output-image-capture-source-v1,   */
/* ported in-tree from wlroots 0.20.2 (MIT). Shm-only negotiation:    */
/* dmabuf_device/dmabuf_format events are not sent, clients use shm   */
/* buffers (the same readback path as screencopy above).              */
/* ------------------------------------------------------------------ */

struct capture_source {
	struct wl_resource *resource;
	struct wyo_output *output;
	struct wl_list sessions; // capture_session.link
	struct wl_listener output_destroy;
	int refcount; // resource + sessions
};

struct capture_session {
	struct wl_resource *resource;
	struct capture_source *source;
	struct wl_list link;
	bool paint_cursors;
	uint32_t shm_format; // DRM format code
	int shm_stride;
	int width, height;
	struct capture_frame *frame;
};

struct capture_frame {
	struct wl_resource *resource;
	struct capture_session *session;
	struct wlr_buffer *buffer;
	pixman_region32_t damage;
	bool damaged;
	bool captured;
	struct wl_listener output_commit;
	struct wl_listener output_destroy;
};

static const struct ext_image_copy_capture_frame_v1_interface capture_frame_impl;

static struct capture_frame *capture_frame_from_resource(
		struct wl_resource *resource) {
	if (!wl_resource_instance_of(resource,
			&ext_image_copy_capture_frame_v1_interface,
			&capture_frame_impl)) {
		return NULL;
	}
	return wl_resource_get_user_data(resource);
}

static void capture_frame_cleanup(struct capture_frame *frame) {
	if (!frame) {
		return;
	}
	struct capture_session *session = frame->session;
	struct wyo_output *output = session && session->source
		? session->source->output : NULL;
	if (output && frame->buffer) {
		wyo_output_lock_attach_render(output, false);
		if (session->paint_cursors) {
			wyo_output_lock_software_cursors(output, false);
		}
	}
	wl_list_remove(&frame->output_commit.link);
	wl_list_remove(&frame->output_destroy.link);
	wl_resource_set_user_data(frame->resource, NULL);
	wyo_buffer_unlock(frame->buffer);
	pixman_region32_fini(&frame->damage);
	if (session && session->frame == frame) {
		session->frame = NULL;
	}
	free(frame);
}

static void capture_frame_fail(struct capture_frame *frame, uint32_t reason) {
	ext_image_copy_capture_frame_v1_send_failed(frame->resource, reason);
	capture_frame_cleanup(frame);
}

static bool capture_frame_shm_copy(struct capture_frame *frame,
		struct wlr_buffer *src_buffer) {
	struct capture_session *session = frame->session;
	struct wyo_output *output = session->source->output;
	struct wlr_renderer *renderer = output->renderer;
	if (!renderer) {
		return false;
	}
	void *data;
	uint32_t format;
	size_t stride;
	if (!wyo_buffer_begin_data_ptr_access(frame->buffer,
			WLR_BUFFER_DATA_PTR_ACCESS_WRITE, &data, &format, &stride)) {
		return false;
	}
	bool ok = false;
	struct wlr_texture *texture = wyo_texture_from_buffer(renderer, src_buffer);
	if (!texture) {
		goto out;
	}
	ok = wyo_texture_read_pixels(texture, &(struct wlr_texture_read_pixels_options){
		.data = data,
		.format = format,
		.stride = stride,
		.src_box = (struct wlr_box){ .width = session->width, .height = session->height },
	});
	wyo_texture_destroy(texture);
out:
	wyo_buffer_end_data_ptr_access(frame->buffer);
	return ok;
}

static void capture_frame_handle_output_commit(struct wl_listener *listener,
		void *data) {
	struct capture_frame *frame =
		wl_container_of(listener, frame, output_commit);
	struct wyo_output_event_commit *event = data;
	struct capture_session *session = frame->session;
	struct wyo_output *output = session->source->output;

	if (event->state->committed & WYO_OUTPUT_STATE_ENABLED && !output->enabled) {
		capture_frame_fail(frame,
			EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
		return;
	}
	if (!(event->state->committed & WYO_OUTPUT_STATE_BUFFER)) {
		return;
	}
	if (!frame->buffer) {
		return;
	}

	struct wlr_buffer *src_buffer = event->state->buffer;
	if (src_buffer->width < session->width || src_buffer->height < session->height) {
		capture_frame_fail(frame,
			EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
		return;
	}
	if (!capture_frame_shm_copy(frame, src_buffer)) {
		capture_frame_fail(frame,
			EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
		return;
	}

	ext_image_copy_capture_frame_v1_send_transform(frame->resource,
		output->transform);
	if (pixman_region32_not_empty(&frame->damage)) {
		int n_boxes;
		const pixman_box32_t *boxes =
			pixman_region32_rectangles(&frame->damage, &n_boxes);
		for (int i = 0; i < n_boxes; i++) {
			const pixman_box32_t *box = &boxes[i];
			ext_image_copy_capture_frame_v1_send_damage(frame->resource,
				box->x1, box->y1, box->x2 - box->x1, box->y2 - box->y1);
		}
	} else {
		ext_image_copy_capture_frame_v1_send_damage(frame->resource,
			0, 0, session->width, session->height);
	}
	time_t tv_sec = event->when.tv_sec;
	ext_image_copy_capture_frame_v1_send_presentation_time(frame->resource,
		(uint32_t)(sizeof(tv_sec) > 4 ? tv_sec >> 32 : 0),
		(uint32_t)tv_sec, (uint32_t)event->when.tv_nsec);
	ext_image_copy_capture_frame_v1_send_ready(frame->resource);
	capture_frame_cleanup(frame);
}

static void capture_frame_handle_output_destroy(struct wl_listener *listener,
		void *data) {
	struct capture_frame *frame =
		wl_container_of(listener, frame, output_destroy);
	(void)data;
	capture_frame_fail(frame,
		EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED);
}

static void capture_frame_handle_resource_destroy(struct wl_resource *resource) {
	capture_frame_cleanup(capture_frame_from_resource(resource));
}

static void capture_frame_handle_attach(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *buffer_resource) {
	(void)client;
	struct capture_frame *frame = capture_frame_from_resource(resource);
	if (!frame || frame->buffer) {
		return;
	}
	struct wlr_buffer *buffer = wyo_buffer_try_from_resource(buffer_resource);
	if (!buffer) {
		return;
	}
	frame->buffer = buffer; // try_from_resource already locked it
}

static void capture_frame_handle_damage(struct wl_client *client,
		struct wl_resource *resource,
		int32_t x, int32_t y, int32_t width, int32_t height) {
	(void)client;
	struct capture_frame *frame = capture_frame_from_resource(resource);
	if (!frame) {
		return;
	}
	struct capture_session *session = frame->session;
	/* Clients may send INT_MAX-sized rects for "whole frame":
	 * clip to the buffer instead of rejecting. */
	int64_t x2 = (int64_t)x + width, y2 = (int64_t)y + height;
	int32_t cx1 = x < 0 ? 0 : x, cy1 = y < 0 ? 0 : y;
	int32_t cx2 = x2 > session->width ? session->width : (int32_t)x2;
	int32_t cy2 = y2 > session->height ? session->height : (int32_t)y2;
	if (width < 0 || height < 0 || cx2 <= cx1 || cy2 <= cy1) {
		wl_resource_post_error(resource,
			EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_INVALID_BUFFER_DAMAGE,
			"damage out of bounds");
		return;
	}
	pixman_region32_union_rect(&frame->damage, &frame->damage,
		cx1, cy1, cx2 - cx1, cy2 - cy1);
	frame->damaged = true;
}

static void capture_frame_handle_capture(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	struct capture_frame *frame = capture_frame_from_resource(resource);
	if (!frame) {
		return;
	}
	if (frame->captured) {
		wl_resource_post_error(resource,
			EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_ALREADY_CAPTURED,
			"capture already requested");
		return;
	}
	if (!frame->buffer) {
		wl_resource_post_error(resource,
			EXT_IMAGE_COPY_CAPTURE_FRAME_V1_ERROR_NO_BUFFER,
			"attach_buffer must be called before capture");
		return;
	}
	struct capture_session *session = frame->session;
	struct wyo_output *output = session->source ? session->source->output : NULL;
	if (!output || !output->enabled ||
			frame->buffer->width != session->width ||
			frame->buffer->height != session->height) {
		capture_frame_fail(frame,
			EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
		return;
	}
	void *data;
	uint32_t format = 0;
	size_t stride = 0;
	bool access_ok = wyo_buffer_begin_data_ptr_access(frame->buffer,
			WLR_BUFFER_DATA_PTR_ACCESS_WRITE, &data, &format, &stride);
	if (access_ok) {
		wyo_buffer_end_data_ptr_access(frame->buffer);
	}
	if (!access_ok || format != session->shm_format ||
			stride != (size_t)session->shm_stride) {
		capture_frame_fail(frame,
			EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
		return;
	}

	frame->captured = true;
	wl_signal_add(&output->events.commit, &frame->output_commit);
	frame->output_commit.notify = capture_frame_handle_output_commit;
	wl_signal_add(&output->events.destroy, &frame->output_destroy);
	frame->output_destroy.notify = capture_frame_handle_output_destroy;
	wyo_output_update_needs_frame(output);
	wyo_output_lock_attach_render(output, true);
	if (session->paint_cursors) {
		wyo_output_lock_software_cursors(output, true);
	}
}

static void capture_frame_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_image_copy_capture_frame_v1_interface capture_frame_impl = {
	.destroy = capture_frame_handle_destroy,
	.attach_buffer = capture_frame_handle_attach,
	.damage_buffer = capture_frame_handle_damage,
	.capture = capture_frame_handle_capture,
};

static void capture_source_unref(struct capture_source *source);

static void capture_session_handle_resource_destroy(struct wl_resource *resource) {
	struct capture_session *session = wl_resource_get_user_data(resource);
	if (!session) {
		return;
	}
	if (session->frame) {
		wl_resource_destroy(session->frame->resource);
	}
	if (session->source) {
		struct capture_source *source = session->source;
		wl_list_remove(&session->link);
		session->source = NULL;
		capture_source_unref(source);
	}
	free(session);
}

static void capture_session_handle_create_frame(struct wl_client *client,
		struct wl_resource *resource, uint32_t id) {
	struct capture_session *session = wl_resource_get_user_data(resource);
	if (!session) {
		return;
	}
	if (session->frame) {
		wl_resource_post_error(resource,
			EXT_IMAGE_COPY_CAPTURE_SESSION_V1_ERROR_DUPLICATE_FRAME,
			"frame already exists");
		return;
	}
	struct capture_frame *frame = calloc(1, sizeof(*frame));
	if (!frame) {
		wl_client_post_no_memory(client);
		return;
	}
	frame->resource = wl_resource_create(client,
			&ext_image_copy_capture_frame_v1_interface,
			wl_resource_get_version(resource), id);
	if (!frame->resource) {
		free(frame);
		wl_client_post_no_memory(client);
		return;
	}
	frame->session = session;
	pixman_region32_init(&frame->damage);
	wl_list_init(&frame->output_commit.link);
	wl_list_init(&frame->output_destroy.link);
	wl_resource_set_implementation(frame->resource, &capture_frame_impl, frame,
		capture_frame_handle_resource_destroy);
	session->frame = frame;
}

static void capture_session_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_image_copy_capture_session_v1_interface capture_session_impl = {
	.create_frame = capture_session_handle_create_frame,
	.destroy = capture_session_handle_destroy,
};

static void capture_source_handle_output_destroy(struct wl_listener *listener,
		void *data) {
	struct capture_source *source =
		wl_container_of(listener, source, output_destroy);
	(void)data;
	struct capture_session *session, *tmp;
	wl_list_for_each_safe(session, tmp, &source->sessions, link) {
		if (session->frame) {
			capture_frame_fail(session->frame,
				EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED);
		}
		ext_image_copy_capture_session_v1_send_stopped(session->resource);
	}
	source->output = NULL;
}

static void capture_source_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_image_capture_source_v1_interface capture_source_impl = {
	.destroy = capture_source_handle_destroy,
};

static void capture_source_unref(struct capture_source *source) {
	if (--source->refcount > 0) {
		return;
	}
	if (source->output) {
		wl_list_remove(&source->output_destroy.link);
	}
	free(source);
}

static void capture_source_resource_destroy(struct wl_resource *resource) {
	struct capture_source *source = wl_resource_get_user_data(resource);
	if (!source) {
		return;
	}
	/* Sessions hold their own ref: destroying the source object
	 * does not stop existing sessions (clients commonly destroy
	 * the source right after create_session). */
	source->resource = NULL;
	capture_source_unref(source);
}

static void capture_cursor_session_resource_destroy(struct wl_resource *resource) {
	(void)resource;
}

static void capture_cursor_session_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static void capture_cursor_session_handle_get(struct wl_client *client,
		struct wl_resource *resource, uint32_t id) {
	/* Pointer cursor sessions are not implemented: create an inert
	 * session object (never sends buffer_size/frames). */
	struct wl_resource *session_resource = wl_resource_create(client,
			&ext_image_copy_capture_session_v1_interface,
			wl_resource_get_version(resource), id);
	if (!session_resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(session_resource, &capture_session_impl,
		NULL, capture_session_handle_resource_destroy);
}

static const struct ext_image_copy_capture_cursor_session_v1_interface capture_cursor_session_impl = {
	.destroy = capture_cursor_session_handle_destroy,
	.get_capture_session = capture_cursor_session_handle_get,
};

static void capture_manager_handle_cursor_session(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *source_resource,
		struct wl_resource *pointer_resource) {
	(void)source_resource; (void)pointer_resource;
	struct wl_resource *cursor_resource = wl_resource_create(client,
			&ext_image_copy_capture_cursor_session_v1_interface,
			wl_resource_get_version(resource), id);
	if (!cursor_resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(cursor_resource, &capture_cursor_session_impl,
		NULL, capture_cursor_session_resource_destroy);
}

static void capture_manager_handle_create_session(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *source_resource, uint32_t options) {
	if (options & ~EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS) {
		wl_resource_post_error(resource,
			EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_ERROR_INVALID_OPTION,
			"invalid option flag");
		return;
	}
	struct capture_source *source = wl_resource_get_user_data(source_resource);
	if (!source || !source->output || !source->output->enabled) {
		return;
	}
	struct wyo_output *output = source->output;

	struct wl_resource *session_resource = wl_resource_create(client,
			&ext_image_copy_capture_session_v1_interface,
			wl_resource_get_version(resource), id);
	if (!session_resource) {
		wl_client_post_no_memory(client);
		return;
	}

	struct capture_session *session = calloc(1, sizeof(*session));
	if (!session) {
		wl_resource_destroy(session_resource);
		wl_client_post_no_memory(client);
		return;
	}
	session->resource = session_resource;
	session->source = source;
	source->refcount++;
	session->paint_cursors = !!(options & EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS);
	session->width = output->width;
	session->height = output->height;

	/* Negotiate the shm format the same way screencopy does. */
	bool negotiated = false;
	if (output->renderer &&
			wyo_output_configure_primary_swapchain(output, NULL, &output->swapchain)) {
		struct wlr_buffer *buffer = wyo_swapchain_acquire(output->swapchain);
		if (buffer) {
			struct wlr_texture *texture =
				wyo_texture_from_buffer(output->renderer, buffer);
			wyo_buffer_unlock(buffer);
			if (texture) {
				session->shm_format =
					wyo_texture_preferred_read_format(texture);
				wyo_texture_destroy(texture);
				const struct wlr_pixel_format_info *info =
					drm_get_pixel_format_info(session->shm_format);
				if (info && session->shm_format != DRM_FORMAT_INVALID) {
					session->shm_stride = pixel_format_info_min_stride(
						info, session->width);
					negotiated = true;
				}
			}
		}
	}

	wl_list_insert(&source->sessions, &session->link);
	wl_resource_set_implementation(session_resource, &capture_session_impl,
		session, capture_session_handle_resource_destroy);

	if (!negotiated) {
		ext_image_copy_capture_session_v1_send_stopped(session_resource);
		return;
	}
	ext_image_copy_capture_session_v1_send_buffer_size(session_resource,
		session->width, session->height);
	ext_image_copy_capture_session_v1_send_shm_format(session_resource,
		convert_drm_format_to_wl_shm(session->shm_format));
	ext_image_copy_capture_session_v1_send_done(session_resource);
}

static void capture_manager_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_image_copy_capture_manager_v1_interface capture_manager_impl = {
	.create_session = capture_manager_handle_create_session,
	.create_pointer_cursor_session = capture_manager_handle_cursor_session,
	.destroy = capture_manager_handle_destroy,
};

struct capture_manager {
	struct wl_global *global;
	struct wl_listener display_destroy;
};

static void capture_manager_display_destroy(struct wl_listener *listener, void *data) {
	struct capture_manager *manager =
		wl_container_of(listener, manager, display_destroy);
	(void)data;
	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

static void capture_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wl_resource *resource = wl_resource_create(client,
			&ext_image_copy_capture_manager_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &capture_manager_impl, data, NULL);
}

static void capture_output_source_manager_display_destroy(
		struct wl_listener *listener, void *data) {
	struct capture_manager *manager =
		wl_container_of(listener, manager, display_destroy);
	(void)data;
	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

static void capture_output_source_handle_create(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *output_resource) {
	(void)resource;
	struct wyo_output *output = wyo_output_from_resource(output_resource);
	struct wl_resource *source_resource = wl_resource_create(client,
			&ext_image_capture_source_v1_interface,
			wl_resource_get_version(resource), id);
	if (!source_resource) {
		wl_client_post_no_memory(client);
		return;
	}
	struct capture_source *source = calloc(1, sizeof(*source));
	if (!source) {
		wl_resource_destroy(source_resource);
		wl_client_post_no_memory(client);
		return;
	}
	source->resource = source_resource;
	source->output = output;
	source->refcount = 1;
	wl_list_init(&source->sessions);
	source->output_destroy.notify = capture_source_handle_output_destroy;
	wl_signal_add(&output->events.destroy, &source->output_destroy);
	wl_resource_set_implementation(source_resource, &capture_source_impl, source,
		capture_source_resource_destroy);
}

static void capture_output_source_manager_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_output_image_capture_source_manager_v1_interface capture_output_source_manager_impl = {
	.create_source = capture_output_source_handle_create,
	.destroy = capture_output_source_manager_handle_destroy,
};

static void capture_output_source_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wl_resource *resource = wl_resource_create(client,
			&ext_output_image_capture_source_manager_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource,
		&capture_output_source_manager_impl, data, NULL);
}

void wyo_image_capture_create(struct wl_display *display) {
	struct capture_manager *manager = calloc(1, sizeof(*manager));
	if (!manager) {
		return;
	}
	manager->global = wl_global_create(display,
			&ext_image_copy_capture_manager_v1_interface, 1, manager,
			capture_manager_bind);
	if (!manager->global) {
		free(manager);
		return;
	}
	manager->display_destroy.notify = capture_manager_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	struct capture_manager *source_manager = calloc(1, sizeof(*source_manager));
	if (!source_manager) {
		return;
	}
	source_manager->global = wl_global_create(display,
			&ext_output_image_capture_source_manager_v1_interface, 1,
			source_manager, capture_output_source_manager_bind);
	if (!source_manager->global) {
		free(source_manager);
		return;
	}
	source_manager->display_destroy.notify =
		capture_output_source_manager_display_destroy;
	wl_display_add_destroy_listener(display, &source_manager->display_destroy);
}

/* ------------------------------------------------------------------ */
/* Output power management, ported in-tree from wlroots              */
/* types/output_power_management_v1 (MIT licensed).                  */
/* ------------------------------------------------------------------ */

struct wyo_output_power {
	struct wlr_output_power_v1 base;
	enum zwlr_output_power_v1_mode mode;
	bool mode_valid;
};

static const struct zwlr_output_power_v1_interface output_power_impl;

static struct wyo_output_power *output_power_from_resource(
		struct wl_resource *resource) {
	if (!wl_resource_instance_of(resource,
			&zwlr_output_power_v1_interface, &output_power_impl)) {
		return NULL;
	}
	struct wlr_output_power_v1 *user_data = wl_resource_get_user_data(resource);
	if (!user_data) {
		return NULL;
	}
	struct wyo_output_power *power = (struct wyo_output_power *)user_data;
	return wl_container_of(&power->base, power, base);
}

static void output_power_send_mode_changed(struct wyo_output_power *power,
		enum zwlr_output_power_v1_mode mode) {
	power->mode = mode;
	power->mode_valid = true;
	zwlr_output_power_v1_send_mode_changed(power->base.resource, mode);
}

static void output_power_handle_output_commit(
		struct wl_listener *listener, void *data) {
	struct wyo_output_power *power =
		wl_container_of(listener, power, base.output_commit_listener);
	struct wlr_output_event_commit *event = data;
	(void)event;
	struct wyo_output *output = (struct wyo_output *)power->base.output;
	enum zwlr_output_power_v1_mode mode = output->enabled ?
		ZWLR_OUTPUT_POWER_V1_MODE_ON : ZWLR_OUTPUT_POWER_V1_MODE_OFF;
	if (!power->mode_valid || power->mode != mode) {
		output_power_send_mode_changed(power, mode);
	}
}

static void output_power_handle_output_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_output_power *power =
		wl_container_of(listener, power, base.output_destroy_listener);
	(void)data;
	wl_resource_destroy(power->base.resource);
}

static void output_power_handle_resource_destroy(struct wl_resource *resource) {
	struct wyo_output_power *power = output_power_from_resource(resource);
	if (!power) {
		return;
	}
	wl_list_remove(&power->base.link);
	wl_list_remove(&power->base.output_destroy_listener.link);
	wl_list_remove(&power->base.output_commit_listener.link);
	free(power);
}

static void output_power_handle_set_mode(struct wl_client *client,
		struct wl_resource *resource, uint32_t mode) {
	struct wyo_output_power *power = output_power_from_resource(resource);
	struct wlr_output_power_manager_v1 *manager;
	(void)client;
	if (!power) {
		return;
	}
	manager = power->base.manager;
	struct wlr_output_power_v1_set_mode_event event = {
		.output = power->base.output,
		.mode = mode,
	};
	wl_signal_emit_mutable(&manager->events.set_mode, &event);
}

static void output_power_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct zwlr_output_power_v1_interface output_power_impl = {
	.set_mode = output_power_handle_set_mode,
	.destroy = output_power_handle_destroy,
};

static void output_power_manager_handle_get_output_power(
		struct wl_client *client, struct wl_resource *manager_resource,
		uint32_t id, struct wl_resource *output_resource) {
	struct wlr_output_power_manager_v1 *manager =
		wl_resource_get_user_data(manager_resource);
	struct wyo_output *output = wyo_output_from_resource(output_resource);
	struct wl_resource *resource = wl_resource_create(client,
		&zwlr_output_power_v1_interface,
		wl_resource_get_version(manager_resource), id);
	if (!resource) {
		return;
	}
	if (!output) {
		wl_resource_set_implementation(resource, &output_power_impl, NULL,
			output_power_handle_resource_destroy);
		return;
	}

	struct wyo_output_power *power = calloc(1, sizeof(struct wyo_output_power));
	if (!power) {
		wl_resource_destroy(resource);
		return;
	}
	power->base.resource = resource;
	power->base.output = (struct wlr_output *)output;
	power->base.manager = manager;

	wl_resource_set_implementation(resource, &output_power_impl, &power->base,
		output_power_handle_resource_destroy);

	power->base.output_destroy_listener.notify =
		output_power_handle_output_destroy;
	wl_signal_add(&((struct wlr_output *)output)->events.destroy,
		&power->base.output_destroy_listener);
	power->base.output_commit_listener.notify =
		output_power_handle_output_commit;
	wl_signal_add(&((struct wlr_output *)output)->events.commit,
		&power->base.output_commit_listener);

	wl_list_insert(&manager->output_powers, &power->base.link);

	output_power_send_mode_changed(power, output->enabled ?
		ZWLR_OUTPUT_POWER_V1_MODE_ON : ZWLR_OUTPUT_POWER_V1_MODE_OFF);
}

static void output_power_manager_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct zwlr_output_power_manager_v1_interface
		output_power_manager_impl = {
	.get_output_power = output_power_manager_handle_get_output_power,
	.destroy = output_power_manager_handle_destroy,
};

static void output_power_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_output_power_manager_v1 *manager = data;
	struct wl_resource *resource = wl_resource_create(client,
		&zwlr_output_power_manager_v1_interface, version, id);
	if (!resource) {
		return;
	}
	wl_resource_set_implementation(resource, &output_power_manager_impl,
		manager, NULL);
}

static void output_power_manager_display_destroy(
		struct wl_listener *listener, void *data) {
	struct wlr_output_power_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	(void)data;
	wl_global_destroy(manager->global);
	free(manager);
}

struct wlr_output_power_manager_v1 *wlr_output_power_manager_v1_create(
		struct wl_display *display) {
	struct wlr_output_power_manager_v1 *manager =
		calloc(1, sizeof(struct wlr_output_power_manager_v1));
	if (!manager) {
		return NULL;
	}
	manager->global = wl_global_create(display,
		&zwlr_output_power_manager_v1_interface, 1, manager,
		output_power_manager_bind);
	if (!manager->global) {
		free(manager);
		return NULL;
	}
	wl_list_init(&manager->output_powers);
	wl_signal_init(&manager->events.set_mode);
	wl_signal_init(&manager->events.destroy);

	manager->display_destroy.notify = output_power_manager_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

/* ------------------------------------------------------------------ */
/* Content type protocol, ported in-tree from wlroots                */
/* types/content_type_v1 (MIT licensed).                             */
/* ------------------------------------------------------------------ */

struct wyo_content_type_entry {
	struct wyo_surface *surface;
	enum wp_content_type_v1_type type;
	struct wl_listener surface_destroy;
	struct wl_list link; // manager entries (local list)
};

static struct wl_list wyo_content_type_entries;

static void wyo_content_type_entry_destroy(
		struct wyo_content_type_entry *entry) {
	wl_list_remove(&entry->link);
	wl_list_remove(&entry->surface_destroy.link);
	free(entry);
}

static void wyo_content_type_surface_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_content_type_entry *entry =
		wl_container_of(listener, entry, surface_destroy);
	(void)data;
	wyo_content_type_entry_destroy(entry);
}

static struct wyo_content_type_entry *wyo_content_type_find(
		struct wyo_surface *surface) {
	struct wyo_content_type_entry *entry;
	wl_list_for_each(entry, &wyo_content_type_entries, link) {
		if (entry->surface == surface) {
			return entry;
		}
	}
	return NULL;
}

enum wp_content_type_v1_type wlr_surface_get_content_type_v1(
		struct wlr_content_type_manager_v1 *manager,
		struct wlr_surface *surface) {
	(void)manager;
	struct wyo_content_type_entry *entry =
		wyo_content_type_find((struct wyo_surface *)surface);
	return entry ? entry->type : WP_CONTENT_TYPE_V1_TYPE_NONE;
}

static void content_type_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static void content_type_handle_set_content_type(struct wl_client *client,
		struct wl_resource *resource, uint32_t type) {
	struct wyo_content_type_entry *entry =
		wl_resource_get_user_data(resource);
	(void)client;
	if (!entry) {
		return;
	}
	entry->type = type;
}

static const struct wp_content_type_v1_interface content_type_impl = {
	.destroy = content_type_handle_destroy,
	.set_content_type = content_type_handle_set_content_type,
};

static void content_type_resource_destroy(struct wl_resource *resource) {
	(void)resource;
	/* Entries are keyed by surface, not by protocol object: multiple
	 * objects for one surface share the entry, and the entry is
	 * removed on surface destroy. Nothing to free here. */
}

static void content_type_manager_handle_get_surface_content_type(
		struct wl_client *client, struct wl_resource *manager_resource,
		uint32_t id, struct wl_resource *surface_resource) {
	struct wyo_surface *surface =
		surface_resource ? wyo_surface_from_resource(surface_resource) : NULL;
	struct wl_resource *resource = wl_resource_create(client,
		&wp_content_type_v1_interface,
		wl_resource_get_version(manager_resource), id);
	if (!resource) {
		return;
	}
	struct wyo_content_type_entry *entry = surface ?
		wyo_content_type_find(surface) : NULL;
	if (entry) {
		wl_resource_post_error(manager_resource,
			WP_CONTENT_TYPE_MANAGER_V1_ERROR_ALREADY_CONSTRUCTED,
			"content type object already exists for this surface");
		wl_resource_destroy(resource);
		return;
	}
	if (!entry && surface) {
		entry = calloc(1, sizeof(struct wyo_content_type_entry));
		if (!entry) {
			wl_resource_destroy(resource);
			return;
		}
		entry->surface = surface;
		entry->type = WP_CONTENT_TYPE_V1_TYPE_NONE;
		entry->surface_destroy.notify = wyo_content_type_surface_destroy;
		wl_signal_add(&surface->events.destroy, &entry->surface_destroy);
		wl_list_insert(&wyo_content_type_entries, &entry->link);
	}
	wl_resource_set_implementation(resource, &content_type_impl, entry,
		content_type_resource_destroy);
}

static void content_type_manager_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct wp_content_type_manager_v1_interface
		content_type_manager_impl = {
	.destroy = content_type_manager_handle_destroy,
	.get_surface_content_type =
		content_type_manager_handle_get_surface_content_type,
};

static void content_type_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_content_type_manager_v1 *manager = data;
	struct wl_resource *resource = wl_resource_create(client,
		&wp_content_type_manager_v1_interface, version, id);
	if (!resource) {
		return;
	}
	wl_resource_set_implementation(resource, &content_type_manager_impl,
		manager, NULL);
}

static void content_type_manager_display_destroy(
		struct wl_listener *listener, void *data) {
	struct wlr_content_type_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	(void)data;
	wl_global_destroy(manager->global);
	free(manager);
}

struct wlr_content_type_manager_v1 *wlr_content_type_manager_v1_create(
		struct wl_display *display, uint32_t version) {
	struct wlr_content_type_manager_v1 *manager =
		calloc(1, sizeof(struct wlr_content_type_manager_v1));
	if (!manager) {
		return NULL;
	}
	manager->global = wl_global_create(display,
		&wp_content_type_manager_v1_interface, version, manager,
		content_type_manager_bind);
	if (!manager->global) {
		free(manager);
		return NULL;
	}
	wl_signal_init(&manager->events.destroy);
	wl_list_init(&wyo_content_type_entries);

	manager->display_destroy.notify = content_type_manager_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}
