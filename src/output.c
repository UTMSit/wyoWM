#include "output.h"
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
#include <wlr/types/wlr_output.h>
#include "render.h"
#include "listener.h"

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
        wlr_output_schedule_frame(output->wlr_output);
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
    wlr_output_layout_get_box(server->output_layout, output->wlr_output, &box);
    if (box.width > 0 && box.height > 0) {
        output->x = box.x;
        output->y = box.y;
        output->width = box.width;
        output->height = box.height;
    } else {
        output->x = 0;
        output->y = 0;
        output->width = output->wlr_output->width;
        output->height = output->wlr_output->height;
    }
}

Output *output_at(Server *server, double lx, double ly) {
    if (!server || !server->output_layout) return NULL;
    struct wlr_output *wlr_output = wlr_output_layout_output_at(server->output_layout, lx, ly);
    if (!wlr_output) return NULL;
    Output *output;
    wl_list_for_each(output, &server->outputs, link) {
        if (output->wlr_output == wlr_output) {
            return output;
        }
    }
    return NULL;
}

Output *output_find_by_name(Server *server, const char *name) {
    if (!server || !name || !*name) return NULL;
    Output *output;
    wl_list_for_each(output, &server->outputs, link) {
        if (output->wlr_output && output->wlr_output->name[0]) {
            if (strcmp(output->wlr_output->name, name) == 0) {
                return output;
            }
        }
    }
    return NULL;
}

static bool output_try_state(struct wlr_output *wlr_output, struct wlr_output_mode *mode) {
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    if (mode) {
        wlr_output_state_set_mode(&state, mode);
    }
    bool ok = wlr_output_commit_state(wlr_output, &state);
    wlr_output_state_finish(&state);
    return ok;
}

static bool output_commit_enabled(struct wlr_output *wlr_output) {
    struct wlr_output_mode *preferred = wlr_output_preferred_mode(wlr_output);
    if (preferred && output_try_state(wlr_output, preferred)) {
        return true;
    }
    if (wlr_output->current_mode && output_try_state(wlr_output, wlr_output->current_mode)) {
        return true;
    }
    struct wlr_output_mode *mode;
    wl_list_for_each(mode, &wlr_output->modes, link) {
        if (mode == preferred || mode == wlr_output->current_mode) {
            continue;
        }
        if (output_try_state(wlr_output, mode)) {
            return true;
        }
    }
    return output_try_state(wlr_output, NULL);
}

Output *output_create(Server *server, struct wlr_output *wlr_output) {
    Output *output = calloc(1, sizeof(Output));
    if (!output) return NULL;
    output->server = server;
    output->wlr_output = wlr_output;
    wlr_output_init_render(wlr_output, server->allocator, server->renderer);

    bool rule_enabled = true;
    struct wlr_output_mode *rule_mode = NULL;
    bool rule_has_position = false;
    int rule_x = 0;
    int rule_y = 0;

    for (int i = 0; i < server->config.output_rule_count; i++) {
        const ConfigOutputRule *rule = &server->config.output_rules[i];
        if (strcmp(rule->name, wlr_output->name) == 0) {
            rule_enabled = rule->enabled;
            if (rule->enabled && !rule->use_preferred) {
                struct wlr_output_mode *mode;
                wl_list_for_each(mode, &wlr_output->modes, link) {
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
        struct wlr_output_state state;
        wlr_output_state_init(&state);
        wlr_output_state_set_enabled(&state, false);
        wlr_output_commit_state(wlr_output, &state);
        wlr_output_state_finish(&state);
        free(output);
        return NULL;
    }

    if (rule_mode) {
        struct wlr_output_state state;
        wlr_output_state_init(&state);
        wlr_output_state_set_enabled(&state, true);
        wlr_output_state_set_mode(&state, rule_mode);
        bool ok = wlr_output_commit_state(wlr_output, &state);
        wlr_output_state_finish(&state);
        if (!ok) {
            if (!output_commit_enabled(wlr_output)) {
                free(output);
                return NULL;
            }
        }
    } else {
        if (!output_commit_enabled(wlr_output)) {
            free(output);
            return NULL;
        }
    }

    if (rule_has_position) {
        output->layout_output = wlr_output_layout_add(
            server->output_layout, wlr_output, rule_x, rule_y);
    } else {
        output->layout_output = wlr_output_layout_add_auto(
            server->output_layout, wlr_output);
    }

    if (!output->layout_output) {
        free(output);
        return NULL;
    }

    output->scene_output = wyo_scene_output_create(server->scene, wlr_output);
    if (!output->scene_output) {
        wlr_output_layout_remove(server->output_layout, wlr_output);
        free(output);
        return NULL;
    }

    wyo_scene_output_layout_add_output(
        server->scene_layout,
        output->layout_output,
        output->scene_output
    );

    output->frame.notify = handle_frame;
    wl_signal_add(&wlr_output->events.frame, &output->frame);
    output->destroy.notify = handle_destroy;
    wl_signal_add(&wlr_output->events.destroy, &output->destroy);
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
                wlr_buffer_unlock(v->close_buffer);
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

    wlr_output_layout_remove(server->output_layout, output->wlr_output);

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
	struct wlr_output_layout_output *layout_output = xdg_output->layout_output;
	bool updated = false;

	if (layout_output->x != xdg_output->x || layout_output->y != xdg_output->y) {
		xdg_output->x = layout_output->x;
		xdg_output->y = layout_output->y;
		updated = true;
	}

	int width, height;
	wlr_output_effective_resolution(layout_output->output, &width, &height);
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

		wlr_output_schedule_done(xdg_output->layout_output->output);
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
	struct wlr_output_layout *layout = manager->layout;
	struct wlr_output *output = wlr_output_from_resource(output_resource);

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

	struct wlr_output_layout_output *layout_output =
		wlr_output_layout_get(layout, output);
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
	if (xdg_version >= ZXDG_OUTPUT_V1_NAME_SINCE_VERSION) {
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
	struct wlr_output *output = xdg_output->layout_output->output;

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
		struct wlr_output_layout_output *layout_output) {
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
	struct wlr_output_layout_output *layout_output = data;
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
		struct wl_display *display, struct wlr_output_layout *layout) {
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
	struct wlr_output_layout_output *layout_output;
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
	struct wlr_output *output = gamma_control->output;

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
	struct wlr_output *output = wlr_output_from_resource(output_resource);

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

	size_t gamma_size = wlr_output_get_gamma_size(output);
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
		struct wyo_gamma_control_manager_v1 *manager, struct wlr_output *output) {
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

	return wlr_color_transform_init_lut_3x1d(gamma_control->ramp_size, r, g, b);
}

bool wyo_gamma_control_v1_apply(struct wyo_gamma_control_v1 *gamma_control,
		struct wlr_output_state *output_state) {
	struct wlr_color_transform *tr = NULL;
	if (gamma_control != NULL && gamma_control->table != NULL) {
		tr = wyo_gamma_control_v1_get_color_transform(gamma_control);
		if (tr == NULL) {
			return false;
		}
	}

	wlr_output_state_set_color_transform(output_state, tr);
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
