#include "server.h"
#include "view.h"
#include "input.h"
#include "wallpaper.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <wlr/util/region.h>
#include <wlr/util/transform.h>
#include <signal.h>
#include "layer.h"
#include <dlfcn.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#ifdef __NetBSD__
#include <sys/param.h>
#include <sys/sysctl.h>
#endif
#include "render.h"
#include "listener.h"
#ifdef __NetBSD__
#include "server_netbsd.h"
#else
#include <sys/signalfd.h>
#endif
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_text_input_v3.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/render/drm_format_set.h>
#include <drm_fourcc.h>

#ifndef __NetBSD__
#ifndef SFD_NONBLOCK
#define SFD_NONBLOCK O_NONBLOCK
#endif

#ifndef SFD_CLOEXEC
#define SFD_CLOEXEC O_CLOEXEC
#endif
#endif

static void handle_output_manager_destroy(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, output_manager_destroy);
    (void)data;
    listener_remove(&server->output_manager_apply);
    listener_remove(&server->output_manager_test);
    listener_remove(&server->output_manager_destroy);
    server->output_manager = NULL;
}

static bool server_apply_output_config(Server *server, struct wyo_output_configuration_v1 *config) {
    size_t states_len = 0;
    struct wlr_backend_output_state *states =
        wyo_output_configuration_v1_build_state(config, &states_len);
    if (!states) {
        return false;
    }

    bool ok = wlr_backend_test(server->backend, states, states_len);
    if (ok) {
        ok = wlr_backend_commit(server->backend, states, states_len);
    }

    if (ok) {
        struct wyo_output_configuration_head_v1 *head;
        wl_list_for_each(head, &config->heads, link) {
            struct wlr_output *wlr_output = head->state.output;
            if (!head->state.enabled) {
                wlr_output_layout_remove(server->output_layout, wlr_output);
            } else {
                wlr_output_layout_add(
                    server->output_layout, wlr_output,
                    head->state.x, head->state.y);
            }
        }
    }

    free(states);
    return ok;
}

static void handle_output_manager_apply(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, output_manager_apply);
    struct wyo_output_configuration_v1 *config = data;

    bool ok = server_apply_output_config(server, config);

    if (ok) {
        wyo_output_configuration_v1_send_succeeded(config);
    } else {
        wyo_output_configuration_v1_send_failed(config);
    }

    wyo_output_configuration_v1_destroy(config);

    server_arrange(server);
    server_update_output_manager_config(server);
}

static void handle_output_manager_test(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, output_manager_test);
    struct wyo_output_configuration_v1 *config = data;

    size_t states_len = 0;
    struct wlr_backend_output_state *states =
        wyo_output_configuration_v1_build_state(config, &states_len);
    if (!states) {
        wyo_output_configuration_v1_send_failed(config);
        wyo_output_configuration_v1_destroy(config);
        return;
    }

    bool ok = wlr_backend_test(server->backend, states, states_len);
    free(states);

    if (ok) {
        wyo_output_configuration_v1_send_succeeded(config);
    } else {
        wyo_output_configuration_v1_send_failed(config);
    }

    wyo_output_configuration_v1_destroy(config);
}

void server_update_output_manager_config(Server *server) {
    if (!server || !server->output_manager || server->shutting_down) return;

    struct wyo_output_configuration_v1 *config = wyo_output_configuration_v1_create();
    if (!config) return;

    Output *output;
    wl_list_for_each(output, &server->outputs, link) {
        struct wlr_output *wlr_output = output->wlr_output;
        struct wyo_output_configuration_head_v1 *head =
            wyo_output_configuration_head_v1_create(config, wlr_output);
        if (!head) continue;

        struct wlr_box box = {0};
        wlr_output_layout_get_box(server->output_layout, wlr_output, &box);
        head->state.x = box.x;
        head->state.y = box.y;
        head->state.enabled = wlr_output->enabled;
        head->state.mode = wlr_output->current_mode;
        head->state.scale = wlr_output->scale;
        head->state.transform = wlr_output->transform;
    }

    wyo_output_manager_v1_set_configuration(server->output_manager, config);
}

void server_apply_output_rules(Server *server) {
    if (!server || server->shutting_down) return;

    for (int i = 0; i < server->config.output_rule_count; i++) {
        const ConfigOutputRule *rule = &server->config.output_rules[i];
        Output *output = output_find_by_name(server, rule->name);
        if (!output || !output->wlr_output) continue;

        struct wlr_output_state state;
        wlr_output_state_init(&state);

        if (!rule->enabled) {
            wlr_output_state_set_enabled(&state, false);
            wlr_output_commit_state(output->wlr_output, &state);
            wlr_output_state_finish(&state);
            wlr_output_layout_remove(server->output_layout, output->wlr_output);
            continue;
        }

        wlr_output_state_set_enabled(&state, true);

        if (!rule->use_preferred) {
            struct wlr_output_mode *mode;
            wl_list_for_each(mode, &output->wlr_output->modes, link) {
                if (mode->width == rule->mode_width &&
                    mode->height == rule->mode_height) {
                    if (rule->mode_refresh == 0 ||
                        mode->refresh == rule->mode_refresh) {
                        wlr_output_state_set_mode(&state, mode);
                        break;
                    }
                }
            }
        }

        bool ok = wlr_output_commit_state(output->wlr_output, &state);
        wlr_output_state_finish(&state);

        if (ok) {
            wlr_output_layout_add(
                server->output_layout, output->wlr_output,
                rule->x, rule->y);
        }
    }

    server_arrange(server);
    server_update_output_manager_config(server);
}

static void reload_config(Server *server) {
    if (!server || server->shutting_down) return;

    Config new_config;
    config_init_defaults(&new_config);

    char path[1024];
    if (config_default_path(path, sizeof(path))) {
        config_load_file(&new_config, path);
    }

    if (!new_config.has_keybinds) {
        config_load_default_keybinds(&new_config);
    }
    config_load_workspace_keybinds(&new_config);

    config_destroy(&server->config);
    server->config = new_config;

    wl_list_init(&server->config.keybinds);
    wl_list_init(&server->config.exec_once);
    wl_list_insert_list(&server->config.keybinds, &new_config.keybinds);
    wl_list_insert_list(&server->config.exec_once, &new_config.exec_once);

    Output *output;
    wl_list_for_each(output, &server->outputs, link) {
        if (output->wallpaper) {
            wyo_scene_node_destroy(&output->wallpaper->node);
            output->wallpaper = NULL;
            output->wallpaper_buffer = NULL;
        }
    }

    struct wlr_buffer *old_wallpaper = server->wallpaper_buffer;
    server->wallpaper_buffer = NULL;
    server->wallpaper_width = 0;
    server->wallpaper_height = 0;

    if (server->config.wallpaper_path[0]) {
        wallpaper_load_file(
            server->renderer,
            server->allocator,
            server->config.wallpaper_path,
            &server->wallpaper_buffer,
            &server->wallpaper_width,
            &server->wallpaper_height
        );
    }

    bool do_fade = old_wallpaper && server->wallpaper_buffer &&
                   old_wallpaper != server->wallpaper_buffer;

    if (do_fade) {
        int fade_ms = server->config.animation_duration_ms;
        if (fade_ms < 0) fade_ms = 0;
        wl_list_for_each(output, &server->outputs, link) {
            if (output->wallpaper_fade) {
                wyo_scene_node_destroy(&output->wallpaper_fade->node);
                output->wallpaper_fade = NULL;
            }
            output->wallpaper_fade = wyo_scene_buffer_create(server->scene_tree, old_wallpaper);
            if (output->wallpaper_fade) {
                wyo_scene_node_lower_to_bottom(&output->wallpaper_fade->node);
                wyo_scene_node_set_position(&output->wallpaper_fade->node, output->x, output->y);
                wyo_scene_buffer_set_dest_size(output->wallpaper_fade, output->width, output->height);
                animation_init(&output->wallpaper_fade_anim, 1.0);
                animation_set_target(&output->wallpaper_fade_anim, 0.0, fade_ms, EASING_EASE_OUT, NULL);
                wyo_scene_buffer_set_opacity(output->wallpaper_fade, 1.0f);
                if (output->wlr_output) {
                    wlr_output_schedule_frame(output->wlr_output);
                }
            }
        }
    }

    if (old_wallpaper) {
        wlr_buffer_unlock(old_wallpaper);
    }

    View *view;
    wl_list_for_each(view, &server->views, link) {
        view_refresh_decorations(view);
    }

    input_reload_keymaps(server);
    input_reload_cursor(server);

    server_apply_output_rules(server);

    server_arrange(server);
}

void server_reload_config(Server *server) {
    reload_config(server);
}

#ifndef __NetBSD__
static int handle_reload_fd(int fd, uint32_t mask, void *data) {
    Server *server = data;
    if (mask & WL_EVENT_READABLE) {
        struct signalfd_siginfo si;
        for (;;) {
            ssize_t n = read(fd, &si, sizeof(si));
            if (n != (ssize_t)sizeof(si)) {
                break;
            }
            if (si.ssi_signo == SIGUSR1) {
                reload_config(server);
            } else if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT) {
                /*
                 * Leave wl_display_run() through the normal path so
                 * server_destroy() runs and resources are released
                 * instead of dying mid-frame with buffers still locked.
                 */
                wl_display_terminate(server->display);
            }
        }
    }
    return 0;
}
#endif

static void handle_decoration_destroy(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, decoration_destroy);
    (void)data;
    listener_remove(&view->decoration_request_mode);
    view->decoration = NULL;
    view->decoration_mode_set = false;
    listener_remove(&view->decoration_destroy);
}

static void handle_decoration_request_mode(struct wl_listener *listener, void *data) {
    View *view = wl_container_of(listener, view, decoration_request_mode);
    (void)data;
    if (!view || !view->decoration) return;
    if (!view->xdg.xdg_surface || !view->xdg.xdg_surface->initialized) return;
    wyo_xdg_toplevel_decoration_set_mode(view->decoration, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    view->decoration_mode_set = true;
}

static void handle_xdg_activation_request_activate(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, xdg_activation_request_activate);
    struct wyo_xdg_activation_v1_request_activate_event *event = data;
    if (!event || !event->surface || server->shutting_down) return;
    struct wyo_surface *root = wyo_surface_get_root_surface(event->surface);
    if (!root) return;
    View *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->type == VIEW_TYPE_XDG &&
            view->mapped &&
            view->xdg.xdg_surface &&
            view->xdg.xdg_surface->surface == root) {
            View *fs = view->output ? output_fullscreen_view(view->output) : NULL;
            if (fs && fs != view) return;
            server_focus_view(server, view);
            return;
        }
    }
}

static void handle_request_set_selection(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, request_set_selection);
    struct wyo_seat_request_set_selection_event *event = data;
    wyo_seat_set_selection(server->seat, event->source, event->serial);
}

static void handle_new_xdg_decoration(struct wl_listener *listener, void *data) {
    (void)listener;
    struct wyo_xdg_toplevel_decoration *decoration = data;
    if (!decoration->toplevel || !decoration->toplevel->base) {
        return;
    }
    struct wyo_xdg_surface *xdg_surface = decoration->toplevel->base;
    View *view = xdg_surface->data;
    if (!view) {
        if (xdg_surface->initialized) {
            wyo_xdg_toplevel_decoration_set_mode(decoration, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        }
        return;
    }
    listener_remove(&view->decoration_destroy);
    view->decoration = decoration;
    view->decoration_mode_set = false;
    view->decoration_destroy.notify = handle_decoration_destroy;
    wl_signal_add(&decoration->events.destroy, &view->decoration_destroy);
    if (xdg_surface->initialized) {
        wyo_xdg_toplevel_decoration_set_mode(decoration, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        view->decoration_mode_set = true;
    }
    listener_remove(&view->decoration_request_mode);
    view->decoration_request_mode.notify = handle_decoration_request_mode;
    wl_signal_add(&decoration->events.request_mode, &view->decoration_request_mode);
}

#if defined(WYO_HAS_XWAYLAND)

static void handle_xwayland_ready(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, xwayland_ready);
    (void)data;
    if (!server->xwayland) return;
    setenv("DISPLAY", server->xwayland->display_name, 1);
    wlr_xwayland_set_seat(server->xwayland, server->seat);
    server_xwayland_update_cursor(server);
}

void server_xwayland_update_cursor(Server *server) {
    if (!server || !server->xwayland || !server->xcursor_manager) return;
    WyoXCursor *xcursor = wyo_xcursor_manager_get_xcursor(server->xcursor_manager, "left_ptr", 1);
    if (!xcursor || xcursor->image_count == 0) return;
    WyoXCursorImage *image = xcursor->images[0];
    struct wlr_buffer *buf = input_cursor_image_to_buffer(server, image);
    if (!buf) return;
    wlr_xwayland_set_cursor(server->xwayland, buf, image->hotspot_x, image->hotspot_y);
    wlr_buffer_drop(buf);
}

static void handle_xwayland_new_surface(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, xwayland_new_surface);
    struct wlr_xwayland_surface *xsurface = data;
    view_create_xwayland(server, xsurface);
}

static void handle_xwayland_destroy(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, xwayland_destroy);
    (void)data;
    server->xwayland = NULL;
}
#else
void server_xwayland_update_cursor(Server *server) {
    (void)server;
}
#endif

static const char *cursor_shape_fallback(const char *name) {
    if (!name || !*name) return "left_ptr";
    if (strcmp(name, "crosshair") == 0) return "crosshair";
    if (strcmp(name, "sb_v_double_arrow") == 0) return "ns-resize";
    if (strcmp(name, "sb_h_double_arrow") == 0) return "ew-resize";
    if (strcmp(name, "fleur") == 0) return "move";
    if (strcmp(name, "hand1") == 0 || strcmp(name, "hand2") == 0) return "pointer";
    if (strcmp(name, "xterm") == 0 || strcmp(name, "ibeam") == 0) return "text";
    if (strcmp(name, "watch") == 0 || strcmp(name, "wait") == 0) return "wait";
    if (strcmp(name, "pirate") == 0) return "not-allowed";
    return name;
}

static void handle_request_set_cursor_shape(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, request_set_cursor_shape);
    struct wlr_cursor_shape_manager_v1_request_set_shape_event *event = data;
    if (!server || !server->seat || !server->cursor || !event) {
        return;
    }
    if (server->drag.active || server->dnd_active) {
        return;
    }
    if (event->seat_client != server->seat->pointer_state.focused_client) {
        return;
    }
    if (server->xcursor_manager) {
        const char *name = wlr_cursor_shape_v1_name(event->shape);
        const char *fallback_name = cursor_shape_fallback(name);
        if (fallback_name && fallback_name[0]) {
            input_set_cursor(server, fallback_name);
        }
    }
}

static void handle_new_output(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, new_output);
    struct wlr_output *wlr_output = data;
    output_create(server, wlr_output);
}

static void handle_new_toplevel(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, new_toplevel);
    struct wyo_xdg_toplevel *toplevel = data;
    struct wyo_xdg_surface *xdg_surface = toplevel->base;
    view_create_xdg(server, xdg_surface, toplevel);
}

void server_view_mapped(Server *server, View *view) {
    if (!server || server->shutting_down || !view) return;

    if (view->sticky) {
        view->floating = true;
        view->workspace = NULL;
        if (!view->output) {
            if (server->active_output) {
                view->output = server->active_output;
            }
            if (!view->output && server->cursor) {
                view->output = output_at(server, server->cursor->x, server->cursor->y);
            }
            if (!view->output && !wl_list_empty(&server->outputs)) {
                Output *first = wl_container_of(server->outputs.next, first, link);
                view->output = first;
            }
        }
        if (view->output && view->width > 0 && view->height > 0) {
            int rel_x = view->x - view->output->x;
            int rel_y = view->y - view->output->y;
            if (rel_x < 0 || rel_y < 0 || rel_x >= view->output->width || rel_y >= view->output->height) {
                int x = (view->output->width - view->width) / 2;
                int y = (view->output->height - view->height) / 2;
                if (x < 0) x = 0;
                if (y < 0) y = 0;
                view_set_geometry(view, x, y, view->width, view->height);
            }
        }
        server_focus_view(server, view);
        server_arrange(server);
        return;
    }

    if (!view->workspace) {
        if (!view->output) {
            if (server->active_output) {
                view->output = server->active_output;
            }
            if (!view->output && server->cursor) {
                view->output = output_at(server, server->cursor->x, server->cursor->y);
            }
            if (!view->output && !wl_list_empty(&server->outputs)) {
                Output *first = wl_container_of(server->outputs.next, first, link);
                view->output = first;
            }
        }
        if (view->output && view->output->active_workspace) {
            view->workspace = view->output->active_workspace;
        }
    }
    if (view->workspace && view->workspace->output) {
        view->output = view->workspace->output;
    }

    fprintf(stderr, "wyowm: map %p (%s) ws=%d out=%s tiled=%d floating=%d\n",
        (void *)view, view_app_id(view),
        view->workspace ? view->workspace->id : -1,
        view->output && view->output->wlr_output ? view->output->wlr_output->name : "-",
        view->tiled, view->floating);

    if (!view->workspace) return;

    if (!view->output) {
        /*
         * The view's workspace is not shown anywhere (it remapped while the
         * user was on another workspace). Keep it in its layout so it comes
         * back arranged, but make sure it is hidden: handle_map enabled the
         * scene node again, and neither floating nor fullscreen views are
         * hidden by workspace_show()/workspace_hide() bookkeeping.
         */
        if (view->root_tree) {
            wyo_scene_node_set_enabled(&view->root_tree->node, false);
        }
        if (!view->tiled && !view->floating && !view->fullscreen) {
            workspace_add_view(view->workspace, view);
            view->tiled = true;
        }
        return;
    }

    if (!view->tiled && !view->floating && !view->fullscreen && !view->dragging) {
        view_update_size_hints(view);

        bool transient = false;
        if (view->type == VIEW_TYPE_XDG &&
            view->xdg.toplevel &&
            view->xdg.toplevel->parent != NULL) {
            transient = true;
        }
#if defined(WYO_HAS_XWAYLAND)
        if (view->type == VIEW_TYPE_XWAYLAND && view->xwayland.xsurface) {
            if (view->xwayland.xsurface->parent != NULL ||
                view->xwayland.xsurface->override_redirect) {
                transient = true;
            }
        }
#endif

        /*
         * A window whose min and max size are identical cannot be resized:
         * it is a dialog/utility window (e.g. Electron's small popups) and
         * tiling it would stretch it across the whole workspace.
         */
        bool fixed = view->max_width > 0 && view->max_height > 0 &&
            view->min_width == view->max_width &&
            view->min_height == view->max_height;

        if (transient || fixed) {
            view->floating = true;
            Output *out = view->output;
            if (out) {
                int width = view->width > 0 ? view->width : 640;
                int height = view->height > 0 ? view->height : 480;
                if (view->max_width > 0 && width > view->max_width) width = view->max_width;
                if (view->max_height > 0 && height > view->max_height) height = view->max_height;
                if (view->min_width > 0 && width < view->min_width) width = view->min_width;
                if (view->min_height > 0 && height < view->min_height) height = view->min_height;
                int x, y;
#if defined(WYO_HAS_XWAYLAND)
                bool client_positioned = view->type == VIEW_TYPE_XWAYLAND &&
                    view->xwayland.xsurface &&
                    view->xwayland.xsurface->override_redirect;
                if (client_positioned) {
                    /* X11 popups/menus pick their own spot (e.g. a corner). */
                    x = view->xwayland.xsurface->x - out->x;
                    y = view->xwayland.xsurface->y - out->y;
                } else
#endif
                {
                    x = (out->width - width) / 2;
                    y = (out->height - height) / 2;
                }
                if (x < 0) x = 0;
                if (y < 0) y = 0;
                if (x + width > out->width) x = out->width - width;
                if (y + height > out->height) y = out->height - height;
                if (x < 0) x = 0;
                if (y < 0) y = 0;
                view_set_geometry(view, x, y, width, height);
            }
        } else {
            workspace_add_view(view->workspace, view);
            view->tiled = true;
        }
    }

    view_apply_window_rules(view);

    if (view->output) {
        server_focus_view(server, view);
    }
    server_arrange(server);

    if (view->type == VIEW_TYPE_XDG &&
        view->xdg.toplevel &&
        view->xdg.xdg_surface &&
        view->xdg.xdg_surface->initialized &&
        view->width > 0 &&
        view->height > 0) {
        wyo_xdg_toplevel_set_size(view->xdg.toplevel, view->width, view->height);
    }

    ipc_notify_workspaces(server);
    ext_workspace_sync(server);
}

static void server_release_workspace_if_empty(Server *server, Workspace *ws) {
    if (!server || server->shutting_down || !ws || !ws->output) return;
    if (!workspace_empty(server, ws)) return;

    Output *out = ws->output;
    bool was_active = (out->active_workspace == ws);

    workspace_hide(ws);
    ws->last_output = NULL;

    if (!was_active) return;

    Workspace *replacement = NULL;
    Workspace *w;
    wl_list_for_each(w, &server->workspaces, link) {
        if (w != ws && !w->output && workspace_empty(server, w)) {
            replacement = w;
            break;
        }
    }
    if (!replacement) {
        /* Same rule as above: never move a non-empty workspace here. */
        fprintf(stderr, "wyowm: output %s left without a workspace\n",
            out->wlr_output && out->wlr_output->name[0] ? out->wlr_output->name : "?");
    }

    out->active_workspace = replacement;
    if (replacement) {
        workspace_show(replacement, out);
    }
}

void server_view_unmapped(Server *server, View *view) {
    if (!view || !server || server->shutting_down) return;

    if (server->drag.view == view) {
        server->drag.active = false;
        server->drag.move = false;
        server->drag.resize = false;
        server->drag.view = NULL;
    }

    if (view->workspace) {
        workspace_remove_view(view->workspace, view);
    }
    fprintf(stderr, "wyowm: unmap %p (%s) ws=%d\n", (void *)view, view_app_id(view),
        view->workspace ? view->workspace->id : -1);
    view->output = NULL;
    view->tiled = false;

    if (server->focused_view == view) {
        View *next = NULL;
        if (view->workspace && view->workspace->output) {
            next = workspace_focused_view(view->workspace);
            if (!next) {
                next = workspace_first_view(view->workspace);
            }
        }
        if (!next && server->active_output && server->active_output->active_workspace) {
            next = workspace_focused_view(server->active_output->active_workspace);
            if (!next) {
                next = workspace_first_view(server->active_output->active_workspace);
            }
        }
        server_focus_view(server, next);
    }

    server_arrange(server);
    ipc_notify_workspaces(server);
    ext_workspace_sync(server);
}

void server_view_destroyed(Server *server, View *view) {
    if (!view || !server || server->shutting_down) return;

    if (server->drag.view == view) {
        server->drag.active = false;
        server->drag.move = false;
        server->drag.resize = false;
        server->drag.view = NULL;
    }

    Workspace *ws = view->workspace;
    if (ws) {
        workspace_remove_view(ws, view);
        view->workspace = NULL;
    }
    fprintf(stderr, "wyowm: destroy %p (%s) ws=%d\n", (void *)view, view_app_id(view), ws ? ws->id : -1);
    view->output = NULL;
    view->tiled = false;

    if (server->focused_view == view) {
        View *next = NULL;
        if (ws) {
            next = workspace_focused_view(ws);
            if (!next) {
                next = workspace_first_view(ws);
            }
        }
        if (ws) {
            server_release_workspace_if_empty(server, ws);
        }
        if (!next && server->active_output && server->active_output->active_workspace) {
            next = workspace_focused_view(server->active_output->active_workspace);
            if (!next) {
                next = workspace_first_view(server->active_output->active_workspace);
            }
        }
        server_focus_view(server, next);
    } else {
        if (ws) {
            server_release_workspace_if_empty(server, ws);
        }
    }

    server_arrange(server);
    ipc_notify_workspaces(server);
    ext_workspace_sync(server);
}

static void server_raise_floating(Server *server) {
    if (!server || server->shutting_down) return;
    View *focused = server->focused_view;
    View *view;
    wl_list_for_each_reverse(view, &server->views, link) {
        if (view == focused) continue;
        if (!view->mapped || !view->floating || view->fullscreen || !view->output || !view->root_tree) {
            continue;
        }
        wyo_scene_node_raise_to_top(&view->root_tree->node);
    }
    if (focused && focused->mapped && focused->floating &&
        !focused->fullscreen && focused->output && focused->root_tree) {
        wyo_scene_node_raise_to_top(&focused->root_tree->node);
    }
}

View *output_fullscreen_view(Output *output) {
    if (!output || !output->server) return NULL;
    View *view;
    wl_list_for_each(view, &output->server->views, link) {
        if (view->output == output &&
            view->mapped &&
            view->fullscreen &&
            view->root_tree &&
            view->root_tree->node.enabled) {
            return view;
        }
    }
    return NULL;
}

void server_focus_view(Server *server, View *view) {
    if (!server || server->shutting_down) return;

    if (view && (!view->mapped || !view->output)) {
        view = NULL;
    }

    if (view && view->output) {
        View *fs = output_fullscreen_view(view->output);
        if (fs && fs != view) {
            view = fs;
        }
    }

    if (view && view->output) {
        server->active_output = view->output;
    }

    if (server->focused_view == view && !server->focused_surface) {
        if (view && view->workspace) {
            dwindle_focus(&view->workspace->layout, view);
        }
        return;
    }

    listener_remove(&server->focused_surface_destroy);
    server->focused_surface = NULL;

    if (server->focused_view) {
        view_unfocus(server->focused_view);
    }

    server->focused_view = view;

    if (view) {
        view_focus(view);
        if (view->workspace) {
            dwindle_focus(&view->workspace->layout, view);
        }

        if (server->seat &&
            server->active_keyboard &&
            view->type == VIEW_TYPE_XDG &&
            view->xdg.xdg_surface &&
            view->xdg.xdg_surface->surface) {
            wyo_seat_set_keyboard(server->seat, server->active_keyboard);
            wyo_seat_keyboard_notify_enter(
                server->seat,
                view->xdg.xdg_surface->surface,
                server->active_keyboard->keycodes,
                server->active_keyboard->num_keycodes,
                &server->active_keyboard->modifiers
            );
#if defined(WYO_HAS_XWAYLAND)
        } else if (server->seat &&
                   server->active_keyboard &&
                   view->type == VIEW_TYPE_XWAYLAND &&
                   view->xwayland.xsurface &&
                   view->xwayland.xsurface->surface) {
            wyo_seat_set_keyboard(server->seat, server->active_keyboard);
            wyo_seat_keyboard_notify_enter(
                server->seat,
                view->xwayland.xsurface->surface,
                server->active_keyboard->keycodes,
                server->active_keyboard->num_keycodes,
                &server->active_keyboard->modifiers
            );
#endif
        }
    } else {
        if (server->seat) {
            wyo_seat_keyboard_notify_clear_focus(server->seat);
        }
    }

    server_raise_floating(server);
    ipc_notify_workspaces(server);
    ext_workspace_sync(server);
}

static void handle_focused_surface_destroy(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, focused_surface_destroy);
    (void)data;
    listener_remove(&server->focused_surface_destroy);
    server->focused_surface = NULL;

    if (server->shutting_down) return;

    View *next = NULL;
    if (server->active_output && server->active_output->active_workspace) {
        next = dwindle_focused_view(&server->active_output->active_workspace->layout);
        if (!next) next = dwindle_first_view(&server->active_output->active_workspace->layout);
    }
    server->focused_view = NULL;
    server_focus_view(server, next);
}

void server_focus_surface(Server *server, struct wyo_surface *surface) {
    if (!server || server->shutting_down) return;
    if (surface && server->focused_surface == surface) return;

    listener_remove(&server->focused_surface_destroy);

    if (server->focused_view) {
        view_unfocus(server->focused_view);
        server->focused_view = NULL;
    }

    server->focused_surface = surface;

    if (surface) {
        server->focused_surface_destroy.notify = handle_focused_surface_destroy;
        wl_signal_add(&surface->events.destroy, &server->focused_surface_destroy);
        if (server->seat && server->active_keyboard) {
            wyo_seat_set_keyboard(server->seat, server->active_keyboard);
            wyo_seat_keyboard_notify_enter(
                server->seat,
                surface,
                server->active_keyboard->keycodes,
                server->active_keyboard->num_keycodes,
                &server->active_keyboard->modifiers
            );
            return;
        }
    }

    if (server->seat) {
        wyo_seat_keyboard_notify_clear_focus(server->seat);
    }
}

static void update_background(Server *server) {
    if (!server->background) return;
    if (server->wallpaper_buffer) {
        wyo_scene_node_set_enabled(&server->background->node, false);
        return;
    }
    wyo_scene_node_set_enabled(&server->background->node, true);
    wyo_scene_rect_set_color(server->background, server->config.background_color);

    if (wl_list_empty(&server->outputs)) {
        wyo_scene_rect_set_size(server->background, 0, 0);
        return;
    }

    int min_x = 0;
    int min_y = 0;
    int max_x = 0;
    int max_y = 0;
    bool first = true;

    Output *output;
    wl_list_for_each(output, &server->outputs, link) {
        int right = output->x + output->width;
        int bottom = output->y + output->height;
        if (first) {
            min_x = output->x;
            min_y = output->y;
            max_x = right;
            max_y = bottom;
            first = false;
        } else {
            if (output->x < min_x) min_x = output->x;
            if (output->y < min_y) min_y = output->y;
            if (right > max_x) max_x = right;
            if (bottom > max_y) max_y = bottom;
        }
    }

    wyo_scene_node_set_position(&server->background->node, min_x, min_y);
    wyo_scene_rect_set_size(server->background, max_x - min_x, max_y - min_y);
    wyo_scene_node_lower_to_bottom(&server->background->node);
}

void server_arrange(Server *server) {
    if (!server || server->shutting_down) return;

    update_background(server);

    Output *output;
    wl_list_for_each(output, &server->outputs, link) {
        output_update_geometry(output);
        wallpaper_configure_output(output);
    }

    (void)layer_shell_arrange(server);

    View *view;
    wl_list_for_each(view, &server->views, link) {
        view_update_scene_parent(view);
    }

    wl_list_for_each(output, &server->outputs, link) {
        Workspace *ws = output->active_workspace;
        if (!ws) continue;

        int gaps_out = server->config.gaps_out;
        if (server->config.smart_gaps) {
            int tiled_count = 0;
            View *v;
            wl_list_for_each(v, &server->views, link) {
                if (v->workspace == ws && v->tiled && v->mapped) {
                    tiled_count++;
                }
            }
            if (tiled_count == 1) {
                gaps_out = server->config.border_width;
            }
        }

        dwindle_set_gaps(&ws->layout, server->config.gaps_in, gaps_out);
        ws->layout.origin_x = output->usable_x;
        ws->layout.origin_y = output->usable_y;
        int width = output->usable_width > 0 ? output->usable_width : output->width;
        int height = output->usable_height > 0 ? output->usable_height : output->height;
        dwindle_arrange(&ws->layout, width, height);
    }

    server_raise_floating(server);

    wl_list_for_each(output, &server->outputs, link) {
        if (output->wlr_output) {
            wlr_output_schedule_frame(output->wlr_output);
        }
    }
}

static void handle_constraint_destroy(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, constraint_destroy);
    struct wyo_pointer_constraint_v1 *constraint = data;
    if (server->active_constraint == constraint) {
        server->active_constraint = NULL;
        server->cursor_hidden = false;
        server->client_cursor_hidden = false;
        server->client_cursor_hidden_time = 0;
        if (server->cursor && server->xcursor_manager) {
            input_set_cursor(server, "left_ptr");
        }
    }
    listener_remove(&server->constraint_destroy);
}

static void handle_new_constraint(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, new_constraint);
    struct wyo_pointer_constraint_v1 *constraint = data;
    if (!constraint || !server->cursor) {
        return;
    }
    if (server->active_constraint) {
        listener_remove(&server->constraint_destroy);
        wyo_pointer_constraint_v1_send_deactivated(server->active_constraint);
    }
    server->active_constraint = constraint;
    constraint->data = server;
    server->constraint_destroy.notify = handle_constraint_destroy;
    wl_signal_add(&constraint->events.destroy, &server->constraint_destroy);
    wyo_pointer_constraint_v1_send_activated(constraint);
    if (constraint->type == WYO_POINTER_CONSTRAINT_V1_LOCKED) {
        server->cursor_hidden = true;
        server->client_cursor_hidden = true;
        wlr_cursor_set_surface(server->cursor, NULL, 0, 0);
        wlr_cursor_unset_image(server->cursor);
    } else {
        server->cursor_hidden = false;
        server->client_cursor_hidden = false;
        server->client_cursor_hidden_time = 0;
        if (server->xcursor_manager) {
            input_set_cursor(server, "left_ptr");
        }
    }
}

bool server_init(Server *server) {
    memset(server, 0, sizeof(Server));
    server->shutting_down = false;
    server->reload_fd = -1;

    wl_list_init(&server->new_output.link);
    wl_list_init(&server->new_toplevel.link);
    wl_list_init(&server->new_input.link);
    wl_list_init(&server->new_layer_surface.link);
    wl_list_init(&server->cursor_motion.link);
    wl_list_init(&server->cursor_motion_absolute.link);
    wl_list_init(&server->cursor_button.link);
    wl_list_init(&server->cursor_axis.link);
    wl_list_init(&server->new_xdg_decoration.link);
    wl_list_init(&server->request_set_selection.link);
    wl_list_init(&server->request_set_cursor.link);
    wl_list_init(&server->request_start_drag.link);
    wl_list_init(&server->start_drag.link);
    wl_list_init(&server->drag_focus.link);
    wl_list_init(&server->drag_motion.link);
    wl_list_init(&server->drag_drop.link);
    wl_list_init(&server->drag_destroy.link);
    wl_list_init(&server->request_set_cursor_shape.link);
    wl_list_init(&server->new_constraint.link);
    wl_list_init(&server->constraint_destroy.link);
    wl_list_init(&server->focused_surface_destroy.link);
    wl_list_init(&server->ext_workspace_commit.link);
    wl_list_init(&server->ext_workspace_destroy_listener.link);
    wl_list_init(&server->xdg_activation_request_activate.link);
    wl_list_init(&server->output_manager_apply.link);
    wl_list_init(&server->output_manager_test.link);
    wl_list_init(&server->output_manager_destroy.link);
#if defined(WYO_HAS_XWAYLAND)
    wl_list_init(&server->xwayland_ready.link);
    wl_list_init(&server->xwayland_new_surface.link);
    wl_list_init(&server->xwayland_destroy.link);
#endif

    server->display = wl_display_create();
    if (!server->display) return false;

    server->loop = wl_display_get_event_loop(server->display);
    server->backend = wlr_backend_autocreate(server->loop, &server->session);
    if (!server->backend) return false;

    server->renderer = wlr_renderer_autocreate(server->backend);
    if (!server->renderer) return false;
    wlr_renderer_init_wl_display(server->renderer, server->display);

    server->allocator = wlr_allocator_autocreate(server->backend, server->renderer);
    if (!server->allocator) return false;

    if (!wlr_linux_dmabuf_v1_create_with_renderer(server->display, 4, server->renderer)) {
    }

    wyo_tearing_control_manager_create(server->display, 1);
    wlr_primary_selection_v1_device_manager_create(server->display);
    wlr_idle_inhibit_v1_create(server->display);
    wyo_gamma_control_manager_v1_create(server->display);

    server->compositor = wyo_compositor_create(server->display, 6, server->renderer);
    if (!server->compositor) return false;

    server->subcompositor = wyo_subcompositor_create(server->display);
    if (!server->subcompositor) return false;

    server->data_device_manager = wyo_data_device_manager_create(server->display);
    if (!server->data_device_manager) return false;

    server->xdg_decoration_manager = wyo_xdg_decoration_manager_create(server->display);
    if (server->xdg_decoration_manager) {
        server->new_xdg_decoration.notify = handle_new_xdg_decoration;
        wl_signal_add(&server->xdg_decoration_manager->events.new_toplevel_decoration, &server->new_xdg_decoration);
    }

    wyo_viewporter_create(server->display);

    server->xdg_activation = wyo_xdg_activation_v1_create(server->display);
    if (server->xdg_activation) {
        server->xdg_activation_request_activate.notify = handle_xdg_activation_request_activate;
        wl_signal_add(&server->xdg_activation->events.request_activate,
                      &server->xdg_activation_request_activate);
    }

    server->relative_pointer_manager = wyo_relative_pointer_manager_create(server->display);

    server->pointer_constraints = wyo_pointer_constraints_v1_create(server->display);
    if (server->pointer_constraints) {
        server->new_constraint.notify = handle_new_constraint;
        wl_signal_add(&server->pointer_constraints->events.new_constraint, &server->new_constraint);
    }

    wlr_text_input_manager_v3_create(server->display);
    wyo_pointer_gestures_v1_create(server->display);
    wlr_screencopy_manager_v1_create(server->display);

    server->cursor_shape_manager = wlr_cursor_shape_manager_v1_create(server->display, 1);
    if (server->cursor_shape_manager) {
        server->request_set_cursor_shape.notify = handle_request_set_cursor_shape;
        wl_signal_add(&server->cursor_shape_manager->events.request_set_shape, &server->request_set_cursor_shape);
    }

    wyo_fractional_scale_manager_v1_create(server->display, 1);
    (void)wyo_xdg_toplevel_icon_manager_v1_create(server->display, 1);

    server->output_layout = wlr_output_layout_create(server->display);
    if (!server->output_layout) return false;

    server->scene = wyo_scene_create();
    if (!server->scene) return false;

    server->scene_tree = wyo_scene_tree_create(&server->scene->tree);
    if (!server->scene_tree) return false;

    server->background = wyo_scene_rect_create(server->scene_tree, 0, 0, server->config.background_color);
    if (!server->background) return false;
    wyo_scene_node_lower_to_bottom(&server->background->node);

    server->view_tree = wyo_scene_tree_create(server->scene_tree);
    server->tiled_tree = wyo_scene_tree_create(server->view_tree);
    server->floating_tree = wyo_scene_tree_create(server->view_tree);
    server->layer_tree = wyo_scene_tree_create(server->scene_tree);
    server->fullscreen_tree = wyo_scene_tree_create(server->scene_tree);

    if (!server->view_tree || !server->tiled_tree || !server->floating_tree ||
        !server->layer_tree || !server->fullscreen_tree) return false;

    wyo_scene_node_raise_to_top(&server->floating_tree->node);

    server->scene_layout = wyo_scene_attach_output_layout(server->scene, server->output_layout);
    if (!server->scene_layout) return false;

    (void)wyo_presentation_create(server->display, server->backend, 1);

    server->xdg_output_manager = wyo_xdg_output_manager_v1_create(server->display, server->output_layout);

#if defined(WYO_HAS_FOREIGN_TOPLEVEL)
    server->foreign_toplevel_manager = wyo_foreign_toplevel_manager_v1_create(server->display);
#endif

config_init_defaults(&server->config);
char config_path[1024];
if (config_default_path(config_path, sizeof(config_path))) {
    if (access(config_path, F_OK) != 0) {
        config_generate_default(config_path);
    }
    config_load_file(&server->config, config_path);
}

    if (!server->config.has_keybinds) {
        config_load_default_keybinds(&server->config);
    }
    config_load_workspace_keybinds(&server->config);

    wyo_scene_rect_set_color(server->background, server->config.background_color);

    if (server->config.wallpaper_path[0]) {
        wallpaper_load_file(
            server->renderer,
            server->allocator,
            server->config.wallpaper_path,
            &server->wallpaper_buffer,
            &server->wallpaper_width,
            &server->wallpaper_height
        );
    }

    if (server->wallpaper_buffer) {
        wyo_scene_node_set_enabled(&server->background->node, false);
    }

    server->xdg_shell = wyo_xdg_shell_create(server->display, 6);
    if (!server->xdg_shell) return false;

    server->seat = wyo_seat_create(server->display, "seat0");
    if (!server->seat) return false;

    wl_list_init(&server->outputs);
    wl_list_init(&server->views);
    wl_list_init(&server->workspaces);
    wl_list_init(&server->keyboards);
    wl_list_init(&server->popup_surfaces);
    wl_list_init(&server->layer_surfaces);

    workspaces_init(server);
    ext_workspace_init(server);

    server->request_set_selection.notify = handle_request_set_selection;
    wl_signal_add(&server->seat->events.request_set_selection, &server->request_set_selection);

    input_init(server);
    layer_shell_init(server);

    server->new_output.notify = handle_new_output;
    wl_signal_add(&server->backend->events.new_output, &server->new_output);

    server->new_toplevel.notify = handle_new_toplevel;
    wl_signal_add(&server->xdg_shell->events.new_toplevel, &server->new_toplevel);

    #ifdef __NetBSD__
        if (!server_netbsd_reload_init(server)) return false;
    #else
        sigset_t reload_mask;
        (void)sigemptyset(&reload_mask);
        (void)sigaddset(&reload_mask, SIGUSR1);
        (void)sigaddset(&reload_mask, SIGTERM);
        (void)sigaddset(&reload_mask, SIGINT);
        (void)sigprocmask(SIG_BLOCK, &reload_mask, NULL);

        server->reload_fd = signalfd(-1, &reload_mask, SFD_NONBLOCK | SFD_CLOEXEC);
        if (server->reload_fd < 0) return false;

        server->reload_source = wl_event_loop_add_fd(
            server->loop,
            server->reload_fd,
            WL_EVENT_READABLE,
            handle_reload_fd,
            server
        );
        if (!server->reload_source) {
            close(server->reload_fd);
            server->reload_fd = -1;
            return false;
        }
    #endif

    char ipc_path[1024];
    const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
    if (runtime_dir && *runtime_dir) {
        snprintf(ipc_path, sizeof(ipc_path), "%s/wyowm.sock", runtime_dir);
    } else {
        snprintf(ipc_path, sizeof(ipc_path), "/tmp/wyowm.sock");
    }
    ipc_init(&server->ipc, server, server->loop, ipc_path);

    server->output_manager = wyo_output_manager_v1_create(server->display);
    if (server->output_manager) {
        server->output_manager_apply.notify = handle_output_manager_apply;
        wl_signal_add(&server->output_manager->events.apply, &server->output_manager_apply);
        server->output_manager_test.notify = handle_output_manager_test;
        wl_signal_add(&server->output_manager->events.test, &server->output_manager_test);
        server->output_manager_destroy.notify = handle_output_manager_destroy;
        wl_signal_add(&server->output_manager->events.destroy, &server->output_manager_destroy);
    }

#if defined(WYO_HAS_XWAYLAND)
    server->xwayland = wlr_xwayland_create(server->display, server->compositor, false);
    if (server->xwayland) {
        if (server->xwayland->display_name) {
            setenv("DISPLAY", server->xwayland->display_name, 1);
        }
        server->xwayland_ready.notify = handle_xwayland_ready;
        wl_signal_add(&server->xwayland->events.ready, &server->xwayland_ready);
        server->xwayland_new_surface.notify = handle_xwayland_new_surface;
        wl_signal_add(&server->xwayland->events.new_surface, &server->xwayland_new_surface);
        server->xwayland_destroy.notify = handle_xwayland_destroy;
        wl_signal_add(&server->xwayland->events.destroy, &server->xwayland_destroy);
    }
#endif

    return true;
}

static bool find_binary(const char *name, char *out, size_t out_size) {
    if (!name || !*name || !out || out_size == 0) return false;
    const char *dirs[] = {
#ifdef __NetBSD__
        "/usr/pkg/bin",
        "/usr/pkg/sbin",
        "/usr/pkg/libexec",
#endif
        "/usr/libexec",
        "/usr/lib",
        "/usr/local/libexec",
        "/usr/local/bin",
        "/usr/bin",
        "/bin"
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        snprintf(out, out_size, "%s/%s", dirs[i], name);
        if (access(out, X_OK) == 0) {
            return true;
        }
    }
    const char *path_env = getenv("PATH");
    if (!path_env || !*path_env) return false;
    char *copy = strdup(path_env);
    if (!copy) return false;
    bool found = false;
    char *saveptr = NULL;
    for (char *tok = strtok_r(copy, ":", &saveptr); tok; tok = strtok_r(NULL, ":", &saveptr)) {
        snprintf(out, out_size, "%s/%s", tok, name);
        if (access(out, X_OK) == 0) {
            found = true;
            break;
        }
    }
    free(copy);
    return found;
}

static bool process_running(const char *name) {
    if (!name || !*name) return false;
#ifdef __NetBSD__
    int mib[6];
    mib[0] = CTL_KERN;
    mib[1] = KERN_PROC2;
    mib[2] = KERN_PROC_ALL;
    mib[3] = 0;
    mib[4] = sizeof(struct kinfo_proc2);
    mib[5] = 0;
    size_t len = 0;
    if (sysctl(mib, 6, NULL, &len, NULL, 0) < 0) return false;
    struct kinfo_proc2 *procs = malloc(len);
    if (!procs) return false;
    mib[5] = (int)(len / sizeof(struct kinfo_proc2));
    if (sysctl(mib, 6, procs, &len, NULL, 0) < 0) {
        free(procs);
        return false;
    }
    int count = (int)(len / sizeof(struct kinfo_proc2));
    size_t name_len = strlen(name);
    bool found = false;
    for (int i = 0; i < count; i++) {
        if (strlen(procs[i].p_comm) == name_len &&
            strncmp(procs[i].p_comm, name, name_len) == 0) {
            found = true;
            break;
        }
    }
    free(procs);
    return found;
#else
    DIR *dir = opendir("/proc");
    if (!dir) return false;
    size_t name_len = strlen(name);
    bool found = false;
    struct dirent *ent;
    while (!found && (ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') {
            continue;
        }
        char path[288];
        snprintf(path, sizeof(path), "/proc/%s/cmdline", ent->d_name);
        FILE *fp = fopen(path, "r");
        if (!fp) continue;
        char buf[512];
        size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
        fclose(fp);
        if (n == 0) continue;
        buf[n] = '\0';
        const char *base = strrchr(buf, '/');
        const char *cmd = base ? base + 1 : buf;
        if (strlen(cmd) == name_len && strncmp(cmd, name, name_len) == 0) {
            found = true;
        }
    }
    closedir(dir);
    return found;
#endif
}

static void ensure_portal_config(void) {
    char base[1024];
    const char *config_home = getenv("XDG_CONFIG_HOME");
    if (config_home && *config_home) {
        snprintf(base, sizeof(base), "%s/xdg-desktop-portal", config_home);
    } else {
        const char *home = getenv("HOME");
        if (!home || !*home) return;
        snprintf(base, sizeof(base), "%s/.config/xdg-desktop-portal", home);
    }
    char path[1280];
    snprintf(path, sizeof(path), "%s/portals.conf", base);
    if (access(path, F_OK) == 0) return;
    mkdir(base, 0755);
    FILE *fp = fopen(path, "w");
    if (!fp) return;
    fputs("[preferred]\n", fp);
    fputs("org.freedesktop.impl.portal.ScreenCast=wlr\n", fp);
    fputs("org.freedesktop.impl.portal.Screenshot=wlr\n", fp);
    fclose(fp);
}

static void spawn_portal_if_present(const char *name) {
    char path[512];
    if (!find_binary(name, path, sizeof(path))) return;
    if (process_running(name)) return;
    input_spawn_command(path);
}

static void spawn_session_portals(void *data) {
    (void)data;
    if (!getenv("DBUS_SESSION_BUS_ADDRESS")) return;
    char path[512];
    if (find_binary("xdg-desktop-portal-wlr", path, sizeof(path))) {
        ensure_portal_config();
        spawn_portal_if_present("xdg-desktop-portal-wlr");
    }
    spawn_portal_if_present("xdg-desktop-portal-gtk");
    spawn_portal_if_present("xdg-desktop-portal-kde");
    spawn_portal_if_present("xdg-desktop-portal");
}

static void spawn_exec_once(void *data) {
    Server *server = data;
    ConfigExecOnce *exec;
    wl_list_for_each(exec, &server->config.exec_once, link) {
        if (exec->command) {
            input_spawn_command(exec->command);
        }
    }
}

void server_run(Server *server) {
    const char *socket = wl_display_add_socket_auto(server->display);
    if (!socket) exit(1);

    if (!wlr_backend_start(server->backend)) exit(1);

    setenv("WAYLAND_DISPLAY", socket, 1);

    wl_event_loop_add_idle(server->loop, spawn_exec_once, server);
    wl_event_loop_add_idle(server->loop, spawn_session_portals, server);

    wl_display_run(server->display);
}

void server_destroy(Server *server) {
    if (!server) return;
    server->shutting_down = true;
    render_cleanup(server);
    listener_remove(&server->focused_surface_destroy);
    server->focused_surface = NULL;
    server->focused_view = NULL;

    ext_workspace_destroy(server);
    layer_shell_destroy(server);

#if defined(WYO_HAS_XWAYLAND)
    listener_remove(&server->xwayland_ready);
    listener_remove(&server->xwayland_new_surface);
    listener_remove(&server->xwayland_destroy);
#endif

    while (!wl_list_empty(&server->outputs)) {
        Output *output = wl_container_of(server->outputs.next, output, link);
        output_destroy(output);
    }

    while (!wl_list_empty(&server->views)) {
        View *view = wl_container_of(server->views.next, view, link);
        view_cleanup_for_shutdown(view);
    }

    PopupSurface *popup_surface;
    PopupSurface *popup_surface_tmp;
    wl_list_for_each_safe(popup_surface, popup_surface_tmp, &server->popup_surfaces, link) {
        listener_remove(&popup_surface->destroy);
        wl_list_remove(&popup_surface->link);
        wl_list_init(&popup_surface->link);
        free(popup_surface);
    }
    wl_list_init(&server->popup_surfaces);

    workspaces_destroy(server);

    listener_remove(&server->new_output);
    listener_remove(&server->new_toplevel);
    listener_remove(&server->request_set_selection);
    listener_remove(&server->xdg_activation_request_activate);
    listener_remove(&server->constraint_destroy);
    listener_remove(&server->new_constraint);
    server->active_constraint = NULL;

    listener_remove(&server->output_manager_apply);
    listener_remove(&server->output_manager_test);
    listener_remove(&server->output_manager_destroy);

    input_destroy(server);

    #ifdef __NetBSD__
        server_netbsd_reload_destroy(server);
    #else
        if (server->reload_source) {
            wl_event_source_remove(server->reload_source);
            server->reload_source = NULL;
        }
        if (server->reload_fd >= 0) {
            close(server->reload_fd);
            server->reload_fd = -1;
        }
    #endif

    listener_remove(&server->new_xdg_decoration);
    listener_remove(&server->request_set_cursor_shape);

    config_destroy(&server->config);

    if (server->wallpaper_buffer) {
        wlr_buffer_unlock(server->wallpaper_buffer);
        server->wallpaper_buffer = NULL;
    }

    ipc_destroy(&server->ipc);

    if (server->display) {
        wl_display_destroy_clients(server->display);
        wl_display_destroy(server->display);
        server->display = NULL;
    }
}

/*
 * xdg-activation and its token helper, ported in-tree from wlroots
 * 0.20.2 (MIT).
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define TOKEN_SIZE 33
bool generate_token(char out[static TOKEN_SIZE]);

#define XDG_ACTIVATION_V1_VERSION 1

static const struct xdg_activation_token_v1_interface token_impl;

static struct wyo_xdg_activation_token_v1 *token_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&xdg_activation_token_v1_interface, &token_impl));
	return wl_resource_get_user_data(resource);
}

void wyo_xdg_activation_token_v1_destroy(
		struct wyo_xdg_activation_token_v1 *token) {
	if (token == NULL) {
		return;
	}
	if (token->resource != NULL) {
		wl_resource_set_user_data(token->resource, NULL); // make inert
	}
	if (token->timeout != NULL) {
		wl_event_source_remove(token->timeout);
	}

	wl_signal_emit_mutable(&token->events.destroy, NULL);

	assert(wl_list_empty(&token->events.destroy.listener_list));

	wl_list_remove(&token->link);
	wl_list_remove(&token->seat_destroy.link);
	wl_list_remove(&token->surface_destroy.link);
	free(token->app_id);
	free(token->token);
	free(token);
}

static int token_handle_timeout(void *data) {
	struct wyo_xdg_activation_token_v1 *token = data;
	fprintf(stderr, "Activation token '%s' has expired", token->token);
	wyo_xdg_activation_token_v1_destroy(token);
	return 0;
}

static void token_handle_resource_destroy(struct wl_resource *resource) {
	struct wyo_xdg_activation_token_v1 *token = token_from_resource(resource);
	wyo_xdg_activation_token_v1_destroy(token);
}

static void token_handle_destroy(struct wl_client *client,
		struct wl_resource *token_resource) {
	wl_resource_destroy(token_resource);
}

static bool token_init( struct wyo_xdg_activation_token_v1 *token) {
	char token_str[TOKEN_SIZE] = {0};
	if (!generate_token(token_str)) {
		return false;
	}

	token->token = strdup(token_str);
	if (token->token == NULL) {
		return false;
	}

	if (token->activation->token_timeout_msec > 0) {
		// Needs wayland > 1.19
		// struct wl_display *display = wl_global_get_display(activation->global);
		struct wl_display *display = token->activation->display;
		struct wl_event_loop *loop = wl_display_get_event_loop(display);
		token->timeout =
			wl_event_loop_add_timer(loop, token_handle_timeout, token);
		if (token->timeout == NULL) {
			return false;
		}
		wl_event_source_timer_update(token->timeout,
			token->activation->token_timeout_msec);
	}

	assert(wl_list_empty(&token->link));
	wl_list_insert(&token->activation->tokens, &token->link);
	return true;
}

static void token_handle_commit(struct wl_client *client,
		struct wl_resource *token_resource) {
	struct wyo_xdg_activation_token_v1 *token =
		token_from_resource(token_resource);
	if (token == NULL) {
		wl_resource_post_error(token_resource,
			XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED,
			"The activation token has already been used");
		return;
	}

	// Make the token resource inert
	wl_resource_set_user_data(token->resource, NULL);
	token->resource = NULL;

	if (token->seat != NULL) {
		struct wyo_seat_client *seat_client =
			wyo_seat_client_for_wl_client(token->seat, client);
		if (seat_client == NULL ||
				!wyo_seat_client_validate_event_serial(seat_client, token->serial)) {
			fprintf(stderr, "Rejecting token commit request: "
				"serial %"PRIu32" was never given to client", token->serial);
			goto error;
		}

		if (token->surface != NULL &&
				token->surface != token->seat->keyboard_state.focused_surface &&
				token->surface != token->seat->pointer_state.focused_surface) {
			fprintf(stderr, "Rejecting token commit request: "
				"surface doesn't have focus");
			goto error;
		}
	}

	if (!token_init(token)) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_signal_emit_mutable(&token->activation->events.new_token, token);

	xdg_activation_token_v1_send_done(token_resource, token->token);

	return;

error:;
	// Here we send a generated token, but it's invalid and can't be used to
	// request activation.
	char token_str[TOKEN_SIZE] = {0};
	if (!generate_token(token_str)) {
		wl_client_post_no_memory(client);
		return;
	}

	xdg_activation_token_v1_send_done(token_resource, token_str);
	wyo_xdg_activation_token_v1_destroy(token);
}

static void token_handle_set_app_id(struct wl_client *client,
		struct wl_resource *token_resource, const char *app_id) {
	struct wyo_xdg_activation_token_v1 *token =
		token_from_resource(token_resource);
	if (token == NULL) {
		wl_resource_post_error(token_resource,
			XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED,
			"The activation token has already been used");
		return;
	}

	free(token->app_id);
	token->app_id = strdup(app_id);
}

static void token_handle_seat_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xdg_activation_token_v1 *token =
		wl_container_of(listener, token, seat_destroy);
	wl_list_remove(&token->seat_destroy.link);
	wl_list_init(&token->seat_destroy.link);
	token->serial = 0;
	token->seat = NULL;
}

static void token_handle_set_serial(struct wl_client *client,
		struct wl_resource *token_resource, uint32_t serial,
		struct wl_resource *seat_resource) {
	struct wyo_xdg_activation_token_v1 *token =
		token_from_resource(token_resource);
	if (token == NULL) {
		wl_resource_post_error(token_resource,
			XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED,
			"The activation token has already been used");
		return;
	}

	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_resource(seat_resource);
	if (seat_client == NULL) {
		fprintf(stderr, "Rejecting token set_serial request: seat is inert");
		return;
	}

	token->seat = seat_client->seat;
	token->serial = serial;

	token->seat_destroy.notify = token_handle_seat_destroy;
	wl_list_remove(&token->seat_destroy.link);
	wl_signal_add(&token->seat->events.destroy, &token->seat_destroy);
}

static void token_handle_surface_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xdg_activation_token_v1 *token =
		wl_container_of(listener, token, surface_destroy);
	wl_list_remove(&token->surface_destroy.link);
	wl_list_init(&token->surface_destroy.link);
	token->surface = NULL;
}

static void token_handle_set_surface(struct wl_client *client,
		struct wl_resource *token_resource,
		struct wl_resource *surface_resource) {
	struct wyo_xdg_activation_token_v1 *token =
		token_from_resource(token_resource);
	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);
	if (token == NULL) {
		wl_resource_post_error(token_resource,
			XDG_ACTIVATION_TOKEN_V1_ERROR_ALREADY_USED,
			"The activation token has already been used");
		return;
	}

	token->surface = surface;

	token->surface_destroy.notify = token_handle_surface_destroy;
	wl_list_remove(&token->surface_destroy.link);
	wl_signal_add(&surface->events.destroy, &token->surface_destroy);
}

static const struct xdg_activation_token_v1_interface token_impl = {
	.destroy = token_handle_destroy,
	.commit = token_handle_commit,
	.set_app_id = token_handle_set_app_id,
	.set_serial = token_handle_set_serial,
	.set_surface = token_handle_set_surface,
};

static const struct xdg_activation_v1_interface activation_impl;

static struct wyo_xdg_activation_v1 *activation_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&xdg_activation_v1_interface, &activation_impl));
	return wl_resource_get_user_data(resource);
}

static void activation_handle_destroy(struct wl_client *client,
		struct wl_resource *activation_resource) {
	wl_resource_destroy(activation_resource);
}

static struct wyo_xdg_activation_token_v1 *activation_token_create(
		struct wyo_xdg_activation_v1 *activation) {
	struct wyo_xdg_activation_token_v1 *token = calloc(1, sizeof(*token));
	if (token == NULL) {
		return NULL;
	}
	wl_list_init(&token->link);
	wl_list_init(&token->seat_destroy.link);
	wl_list_init(&token->surface_destroy.link);

	wl_signal_init(&token->events.destroy);

	token->activation = activation;

	return token;
}

static void activation_handle_get_activation_token(struct wl_client *client,
		struct wl_resource *activation_resource, uint32_t id) {
	struct wyo_xdg_activation_v1 *activation =
		activation_from_resource(activation_resource);

	struct wyo_xdg_activation_token_v1 *token = activation_token_create(activation);
	if (token == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	uint32_t version = wl_resource_get_version(activation_resource);
	token->resource = wl_resource_create(client,
		&xdg_activation_token_v1_interface, version, id);
	if (token->resource == NULL) {
		free(token);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(token->resource, &token_impl, token,
		token_handle_resource_destroy);
}

static void activation_handle_activate(struct wl_client *client,
		struct wl_resource *activation_resource, const char *token_str,
		struct wl_resource *surface_resource) {
	struct wyo_xdg_activation_v1 *activation =
		activation_from_resource(activation_resource);
	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);

	struct wyo_xdg_activation_token_v1 *token;
	bool found = false;
	wl_list_for_each(token, &activation->tokens, link) {
		if (strcmp(token_str, token->token) == 0) {
			found = true;
			break;
		}
	}
	if (!found) {
		fprintf(stderr, "Rejecting activate request: unknown token");
		return;
	}

	struct wyo_xdg_activation_v1_request_activate_event event = {
		.activation = activation,
		.token = token,
		.surface = surface,
	};
	wl_signal_emit_mutable(&activation->events.request_activate, &event);

	wyo_xdg_activation_token_v1_destroy(token);
}

static const struct xdg_activation_v1_interface activation_impl = {
	.destroy = activation_handle_destroy,
	.get_activation_token = activation_handle_get_activation_token,
	.activate = activation_handle_activate,
};

static void activation_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wyo_xdg_activation_v1 *activation = data;

	struct wl_resource *resource = wl_resource_create(client,
		&xdg_activation_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &activation_impl, activation, NULL);
}

static void handle_display_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xdg_activation_v1 *activation =
		wl_container_of(listener, activation, display_destroy);
	wl_signal_emit_mutable(&activation->events.destroy, NULL);

	assert(wl_list_empty(&activation->events.destroy.listener_list));
	assert(wl_list_empty(&activation->events.request_activate.listener_list));
	assert(wl_list_empty(&activation->events.new_token.listener_list));

	struct wyo_xdg_activation_token_v1 *token, *token_tmp;
	wl_list_for_each_safe(token, token_tmp, &activation->tokens, link) {
		wyo_xdg_activation_token_v1_destroy(token);
	}

	wl_list_remove(&activation->display_destroy.link);
	wl_global_destroy(activation->global);
	free(activation);
}

struct wyo_xdg_activation_v1 *wyo_xdg_activation_v1_create(
		struct wl_display *display) {
	struct wyo_xdg_activation_v1 *activation = calloc(1, sizeof(*activation));
	if (activation == NULL) {
		return NULL;
	}

	activation->token_timeout_msec = 30000; // 30s
	wl_list_init(&activation->tokens);

	wl_signal_init(&activation->events.destroy);
	wl_signal_init(&activation->events.request_activate);
	wl_signal_init(&activation->events.new_token);

	activation->global = wl_global_create(display,
		&xdg_activation_v1_interface, XDG_ACTIVATION_V1_VERSION, activation,
		activation_bind);
	if (activation->global == NULL) {
		free(activation);
		return NULL;
	}

	activation->display = display;

	activation->display_destroy.notify = handle_display_destroy;
	wl_display_add_destroy_listener(display, &activation->display_destroy);

	return activation;
}

struct wyo_xdg_activation_token_v1 *wyo_xdg_activation_token_v1_create(
		struct wyo_xdg_activation_v1 *activation) {
	struct wyo_xdg_activation_token_v1 *token = activation_token_create(activation);

	if (token == NULL) {
		return NULL;
	}

	if (!token_init(token)) {
		wyo_xdg_activation_token_v1_destroy(token);
		return NULL;
	}

	return token;
}

struct wyo_xdg_activation_token_v1 *wyo_xdg_activation_v1_find_token(
		struct wyo_xdg_activation_v1 *activation, const char *token_str) {
	struct wyo_xdg_activation_token_v1 *token;
	wl_list_for_each(token, &activation->tokens, link) {
		if (strcmp(token_str, token->token) == 0) {
			return token;
		}
	}
	return NULL;
}

const char *wyo_xdg_activation_token_v1_get_name(
		struct wyo_xdg_activation_token_v1 *token) {
	return token->token;
}

struct wyo_xdg_activation_token_v1 *wyo_xdg_activation_v1_add_token(
		struct wyo_xdg_activation_v1 *activation, const char *token_str) {
	assert(token_str);

	struct wyo_xdg_activation_token_v1 *token = activation_token_create(activation);
	if (token == NULL) {
		return NULL;
	}
	token->token = strdup(token_str);

	wl_list_insert(&activation->tokens, &token->link);

	return token;
}

bool generate_token(char out[static TOKEN_SIZE]) {
	static FILE *urandom = NULL;
	uint64_t data[2];

	if (!urandom) {
		int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
		if (fd < 0) {
			fprintf(stderr, "Failed to open random device");
			return false;
		}
		if (!(urandom = fdopen(fd, "r"))) {
			fprintf(stderr, "fdopen failed");
			close(fd);
			return false;
		}
	}
	if (fread(data, sizeof(data), 1, urandom) != 1) {
		fprintf(stderr, "Failed to read from random device");
		return false;
	}
	if (snprintf(out, TOKEN_SIZE, "%016" PRIx64 "%016" PRIx64, data[0], data[1]) != TOKEN_SIZE - 1) {
		fprintf(stderr, "Failed to format hex string token");
		return false;
	}
	return true;
}


#pragma GCC diagnostic pop

/* Compositor and subcompositor, ported in-tree from wlroots 0.20.2 (MIT). */
struct wl_resource *region_create(struct wl_client *client, uint32_t version, uint32_t id);
void array_remove_at(struct wl_array *arr, size_t offset, size_t size) {
	assert(arr->size >= offset + size);

	char *data = arr->data;
	memmove(&data[offset], &data[offset + size], arr->size - offset - size);
	arr->size -= size;
}
void subsurface_handle_parent_commit(struct wyo_subsurface *subsurface);
void subsurface_consider_map(struct wyo_subsurface *subsurface);
static int64_t timespec_to_msec(const struct timespec *ts) {
	return (int64_t)ts->tv_sec * 1000 + ts->tv_nsec / 1000000;
}
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define COMPOSITOR_VERSION 6
#define CALLBACK_VERSION 1

static int min(int fst, int snd) {
	if (fst < snd) {
		return fst;
	} else {
		return snd;
	}
}

static int max(int fst, int snd) {
	if (fst > snd) {
		return fst;
	} else {
		return snd;
	}
}

static void set_pending_buffer_resource(struct wyo_surface *surface,
		struct wl_resource *resource) {
	wl_list_remove(&surface->pending_buffer_resource_destroy.link);
	surface->pending_buffer_resource = resource;
	if (resource != NULL) {
		wl_resource_add_destroy_listener(resource, &surface->pending_buffer_resource_destroy);
	} else {
		wl_list_init(&surface->pending_buffer_resource_destroy.link);
	}
}

static void pending_buffer_resource_handle_destroy(struct wl_listener *listener, void *data) {
	struct wyo_surface *surface =
		wl_container_of(listener, surface, pending_buffer_resource_destroy);

	set_pending_buffer_resource(surface, NULL);
}

static void surface_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	struct wyo_surface *surface = wyo_surface_from_resource(resource);
	if (surface->role_resource != NULL) {
		wl_resource_post_error(resource,
			WL_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT,
			"surface was destroyed before its role object");
		return;
	}
	wl_resource_destroy(resource);
}

static void surface_handle_attach(struct wl_client *client,
		struct wl_resource *resource,
		struct wl_resource *buffer_resource, int32_t dx, int32_t dy) {
	struct wyo_surface *surface = wyo_surface_from_resource(resource);

	if (wl_resource_get_version(resource) >= WL_SURFACE_OFFSET_SINCE_VERSION &&
			(dx != 0 || dy != 0)) {
		wl_resource_post_error(resource, WL_SURFACE_ERROR_INVALID_OFFSET,
			"Offset must be zero on wl_surface.attach version >= %"PRIu32,
			WL_SURFACE_OFFSET_SINCE_VERSION);
		return;
	}

	surface->pending.committed |= WYO_SURFACE_STATE_BUFFER;
	set_pending_buffer_resource(surface, buffer_resource);

	if (wl_resource_get_version(resource) < WL_SURFACE_OFFSET_SINCE_VERSION) {
		surface->pending.committed |= WYO_SURFACE_STATE_OFFSET;
		surface->pending.dx = dx;
		surface->pending.dy = dy;
	}
}

static void surface_handle_damage(struct wl_client *client,
		struct wl_resource *resource,
		int32_t x, int32_t y, int32_t width, int32_t height) {
	struct wyo_surface *surface = wyo_surface_from_resource(resource);
	if (width < 0 || height < 0) {
		return;
	}
	surface->pending.committed |= WYO_SURFACE_STATE_SURFACE_DAMAGE;
	pixman_region32_union_rect(&surface->pending.surface_damage,
		&surface->pending.surface_damage,
		x, y, width, height);
}

static void callback_handle_resource_destroy(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
}

static void surface_handle_frame(struct wl_client *client,
		struct wl_resource *resource, uint32_t callback) {
	struct wyo_surface *surface = wyo_surface_from_resource(resource);

	struct wl_resource *callback_resource = wl_resource_create(client,
		&wl_callback_interface, CALLBACK_VERSION, callback);
	if (callback_resource == NULL) {
		wl_resource_post_no_memory(resource);
		return;
	}
	wl_resource_set_implementation(callback_resource, NULL, NULL,
		callback_handle_resource_destroy);

	wl_list_insert(surface->pending.frame_callback_list.prev,
		wl_resource_get_link(callback_resource));

	surface->pending.committed |= WYO_SURFACE_STATE_FRAME_CALLBACK_LIST;
}

static void surface_handle_set_opaque_region(struct wl_client *client,
		struct wl_resource *resource,
		struct wl_resource *region_resource) {
	struct wyo_surface *surface = wyo_surface_from_resource(resource);
	surface->pending.committed |= WYO_SURFACE_STATE_OPAQUE_REGION;
	if (region_resource) {
		const pixman_region32_t *region = wlr_region_from_resource(region_resource);
		pixman_region32_copy(&surface->pending.opaque, region);
	} else {
		pixman_region32_clear(&surface->pending.opaque);
	}
}

static void surface_handle_set_input_region(struct wl_client *client,
		struct wl_resource *resource,
		struct wl_resource *region_resource) {
	struct wyo_surface *surface = wyo_surface_from_resource(resource);
	surface->pending.committed |= WYO_SURFACE_STATE_INPUT_REGION;
	if (region_resource) {
		const pixman_region32_t *region = wlr_region_from_resource(region_resource);
		pixman_region32_copy(&surface->pending.input, region);
	} else {
		pixman_region32_fini(&surface->pending.input);
		pixman_region32_init_rect(&surface->pending.input,
			INT32_MIN, INT32_MIN, UINT32_MAX, UINT32_MAX);
	}
}

static void surface_state_transformed_buffer_size(struct wyo_surface_state *state,
		int *width, int *height) {
	*width = state->buffer_width;
	*height = state->buffer_height;
	wlr_output_transform_coords(state->transform, width, height);
}

/**
 * Computes the surface viewport source size, ie. the size after applying the
 * surface's scale, transform and cropping (via the viewport's source
 * rectangle) but before applying the viewport scaling (via the viewport's
 * destination rectangle).
 */
static void surface_state_viewport_src_size(struct wyo_surface_state *state,
		int *out_width, int *out_height) {
	if (state->buffer_width == 0 && state->buffer_height == 0) {
		*out_width = *out_height = 0;
		return;
	}

	if (state->viewport.has_src) {
		*out_width = state->viewport.src.width;
		*out_height = state->viewport.src.height;
	} else {
		surface_state_transformed_buffer_size(state,
			out_width, out_height);
		*out_width /= state->scale;
		*out_height /= state->scale;
	}
}

static void surface_finalize_pending(struct wyo_surface *surface) {
	struct wyo_surface_state *pending = &surface->pending;

	if ((pending->committed & WYO_SURFACE_STATE_BUFFER)) {
		struct wl_resource *buffer_resource = surface->pending_buffer_resource;
		if (buffer_resource != NULL) {
			set_pending_buffer_resource(surface, NULL);

			pending->buffer = wlr_buffer_try_from_resource(buffer_resource);
			if (pending->buffer == NULL) {
				wyo_surface_reject_pending(surface,
					buffer_resource, -1, "unknown buffer type");
			}
		}

		if (pending->buffer != NULL) {
			pending->buffer_width = pending->buffer->width;
			pending->buffer_height = pending->buffer->height;
		} else {
			pending->buffer_width = pending->buffer_height = 0;
		}
	}

	if (!pending->viewport.has_src &&
			(pending->buffer_width % pending->scale != 0 ||
			pending->buffer_height % pending->scale != 0)) {
		// TODO: send WL_SURFACE_ERROR_INVALID_SIZE error to cursor surfaces
		// once this issue is resolved:
		// https://gitlab.freedesktop.org/wayland/wayland/-/issues/194
		if (!surface->role
				|| strcmp(surface->role->name, "wl_pointer-cursor") == 0
				|| strcmp(surface->role->name, "wp_tablet_tool-cursor") == 0) {
			fprintf(stderr, "Client bug: submitted a buffer whose size (%dx%d) "
				"is not divisible by scale (%d)", pending->buffer_width,
				pending->buffer_height, pending->scale);
		} else {
			wyo_surface_reject_pending(surface, surface->resource,
				WL_SURFACE_ERROR_INVALID_SIZE,
				"Buffer size (%dx%d) is not divisible by scale (%d)",
				pending->buffer_width, pending->buffer_height, pending->scale);
		}
	}

	if (pending->viewport.has_dst) {
		if (pending->buffer_width == 0 && pending->buffer_height == 0) {
			pending->width = pending->height = 0;
		} else {
			pending->width = pending->viewport.dst_width;
			pending->height = pending->viewport.dst_height;
		}
	} else {
		surface_state_viewport_src_size(pending, &pending->width, &pending->height);
	}

	pixman_region32_intersect_rect(&pending->surface_damage,
		&pending->surface_damage, 0, 0, pending->width, pending->height);

	pixman_region32_intersect_rect(&pending->buffer_damage,
		&pending->buffer_damage, 0, 0, pending->buffer_width,
		pending->buffer_height);
}

static void surface_update_damage(pixman_region32_t *buffer_damage,
		struct wyo_surface_state *state) {
	pixman_region32_clear(buffer_damage);

	// Copy over surface damage + buffer damage
	pixman_region32_t surface_damage;
	pixman_region32_init(&surface_damage);

	pixman_region32_copy(&surface_damage, &state->surface_damage);

	if (state->viewport.has_dst) {
		int src_width, src_height;
		surface_state_viewport_src_size(state, &src_width, &src_height);
		float scale_x = (float)state->viewport.dst_width / src_width;
		float scale_y = (float)state->viewport.dst_height / src_height;
		wlr_region_scale_xy(&surface_damage, &surface_damage,
			1.0 / scale_x, 1.0 / scale_y);
	}
	if (state->viewport.has_src) {
		// This is lossy: do a best-effort conversion
		pixman_region32_translate(&surface_damage,
			floor(state->viewport.src.x),
			floor(state->viewport.src.y));
	}

	wlr_region_scale(&surface_damage, &surface_damage, state->scale);

	int width, height;
	surface_state_transformed_buffer_size(state, &width, &height);
	wlr_region_transform(&surface_damage, &surface_damage,
		wlr_output_transform_invert(state->transform),
		width, height);

	pixman_region32_union(buffer_damage,
		&state->buffer_damage, &surface_damage);

	pixman_region32_fini(&surface_damage);
}

static void *surface_synced_create_state(struct wyo_surface_synced *synced) {
	void *state = calloc(1, synced->impl->state_size);
	if (state == NULL) {
		return NULL;
	}
	if (synced->impl->init_state) {
		synced->impl->init_state(state);
	}
	return state;
}

static void surface_synced_destroy_state(struct wyo_surface_synced *synced,
		void *state) {
	if (state == NULL) {
		return;
	}
	if (synced->impl->finish_state) {
		synced->impl->finish_state(state);
	}
	free(state);
}

static void ssm_1(struct wyo_surface_synced *synced,
		void *dst, void *src) {
	if (synced->impl->move_state) {
		synced->impl->move_state(dst, src);
	} else {
		memcpy(dst, src, synced->impl->state_size);
	}
}

/**
 * Overwrite state with a copy of the next state, then clear the next state.
 */
static void surface_state_move(struct wyo_surface_state *state,
		struct wyo_surface_state *next, struct wyo_surface *surface) {
	state->width = next->width;
	state->height = next->height;
	state->buffer_width = next->buffer_width;
	state->buffer_height = next->buffer_height;

	if (next->committed & WYO_SURFACE_STATE_SCALE) {
		state->scale = next->scale;
	}
	if (next->committed & WYO_SURFACE_STATE_TRANSFORM) {
		state->transform = next->transform;
	}
	if (next->committed & WYO_SURFACE_STATE_OFFSET) {
		state->dx = next->dx;
		state->dy = next->dy;
		next->dx = next->dy = 0;
	} else {
		state->dx = state->dy = 0;
	}
	if (next->committed & WYO_SURFACE_STATE_BUFFER) {
		wlr_buffer_unlock(state->buffer);
		state->buffer = NULL;
		if (next->buffer) {
			state->buffer = wlr_buffer_lock(next->buffer);
		}
		wlr_buffer_unlock(next->buffer);
		next->buffer = NULL;
	}
	if (next->committed & WYO_SURFACE_STATE_SURFACE_DAMAGE) {
		pixman_region32_copy(&state->surface_damage, &next->surface_damage);
		pixman_region32_clear(&next->surface_damage);
	} else {
		pixman_region32_clear(&state->surface_damage);
	}
	if (next->committed & WYO_SURFACE_STATE_BUFFER_DAMAGE) {
		pixman_region32_copy(&state->buffer_damage, &next->buffer_damage);
		pixman_region32_clear(&next->buffer_damage);
	} else {
		pixman_region32_clear(&state->buffer_damage);
	}
	if (next->committed & WYO_SURFACE_STATE_OPAQUE_REGION) {
		pixman_region32_copy(&state->opaque, &next->opaque);
	}
	if (next->committed & WYO_SURFACE_STATE_INPUT_REGION) {
		pixman_region32_copy(&state->input, &next->input);
	}
	if (next->committed & WYO_SURFACE_STATE_VIEWPORT) {
		state->viewport = next->viewport;
	}
	if (next->committed & WYO_SURFACE_STATE_FRAME_CALLBACK_LIST) {
		wl_list_insert_list(&state->frame_callback_list,
			&next->frame_callback_list);
		wl_list_init(&next->frame_callback_list);
	}

	void **state_synced = state->synced.data;
	void **next_synced = next->synced.data;
	struct wyo_surface_synced *synced;
	wl_list_for_each(synced, &surface->synced, link) {
		ssm_1(synced,
			state_synced[synced->index], next_synced[synced->index]);
	}

	// commit subsurface order
	struct wyo_subsurface_parent_state *sub_state_next, *sub_state;
	wl_list_for_each(sub_state_next, &next->subsurfaces_below, link) {
		sub_state = wyo_surface_synced_get_state(sub_state_next->synced, state);
		wl_list_remove(&sub_state->link);
		wl_list_insert(state->subsurfaces_below.prev, &sub_state->link);
	}
	wl_list_for_each(sub_state_next, &next->subsurfaces_above, link) {
		sub_state = wyo_surface_synced_get_state(sub_state_next->synced, state);
		wl_list_remove(&sub_state->link);
		wl_list_insert(state->subsurfaces_above.prev, &sub_state->link);
	}

	state->committed = next->committed;
	next->committed = 0;

	state->seq = next->seq;

	state->cached_state_locks = next->cached_state_locks;
	next->cached_state_locks = 0;
}

static void surface_apply_damage(struct wyo_surface *surface) {
	if (surface->current.buffer == NULL) {
		// NULL commit
		if (surface->buffer != NULL) {
			wlr_buffer_unlock(&surface->buffer->base);
		}
		surface->buffer = NULL;
		surface->opaque = false;
		return;
	}

	surface->opaque = wlr_buffer_is_opaque(surface->current.buffer);

	if (surface->buffer != NULL) {
		if (wlr_client_buffer_apply_damage(surface->buffer,
				surface->current.buffer, &surface->buffer_damage)) {
			wlr_buffer_unlock(surface->current.buffer);
			surface->current.buffer = NULL;
			return;
		}
	}

	if (surface->compositor->renderer == NULL) {
		return;
	}

	struct wlr_client_buffer *buffer = wlr_client_buffer_create(
			surface->current.buffer, surface->compositor->renderer);

	if (buffer == NULL) {
		fprintf(stderr, "Failed to upload buffer");
		return;
	}

	if (surface->buffer != NULL) {
		wlr_buffer_unlock(&surface->buffer->base);
	}
	surface->buffer = buffer;
}

static void surface_update_opaque_region(struct wyo_surface *surface) {
	if (!wyo_surface_has_buffer(surface)) {
		pixman_region32_clear(&surface->opaque_region);
		return;
	}

	if (surface->opaque) {
		pixman_region32_fini(&surface->opaque_region);
		pixman_region32_init_rect(&surface->opaque_region,
			0, 0, surface->current.width, surface->current.height);
		return;
	}

	pixman_region32_intersect_rect(&surface->opaque_region,
		&surface->current.opaque,
		0, 0, surface->current.width, surface->current.height);
}

static void surface_update_input_region(struct wyo_surface *surface) {
	pixman_region32_intersect_rect(&surface->input_region,
		&surface->current.input,
		0, 0, surface->current.width, surface->current.height);
}

static bool surface_state_init(struct wyo_surface_state *state,
	struct wyo_surface *surface);
static void surface_state_finish(struct wyo_surface_state *state);

static void surface_cache_pending(struct wyo_surface *surface) {
	struct wyo_surface_state *cached = calloc(1, sizeof(*cached));
	if (!cached) {
		goto error;
	}

	if (!surface_state_init(cached, surface)) {
		goto error_cached;
	}

	void **cached_synced = cached->synced.data;
	struct wyo_surface_synced *synced;
	wl_list_for_each(synced, &surface->synced, link) {
		void *synced_state = surface_synced_create_state(synced);
		if (synced_state == NULL) {
			goto error_state;
		}
		cached_synced[synced->index] = synced_state;
	}

	surface_state_move(cached, &surface->pending, surface);

	wl_list_insert(surface->cached.prev, &cached->cached_state_link);

	surface->pending.seq++;

	return;

error_state:
	surface_state_finish(cached);
error_cached:
	free(cached);
error:
	wl_resource_post_no_memory(surface->resource);
}

static void surface_commit_state(struct wyo_surface *surface,
		struct wyo_surface_state *next) {
	assert(next->cached_state_locks == 0);

	bool invalid_buffer = next->committed & WYO_SURFACE_STATE_BUFFER;

	if (invalid_buffer && next->buffer == NULL) {
		surface->unmap_commit = surface->mapped;
		wyo_surface_unmap(surface);
	} else {
		surface->unmap_commit = false;
	}

	surface->previous.scale = surface->current.scale;
	surface->previous.transform = surface->current.transform;
	surface->previous.width = surface->current.width;
	surface->previous.height = surface->current.height;
	surface->previous.buffer_width = surface->current.buffer_width;
	surface->previous.buffer_height = surface->current.buffer_height;

	surface_state_move(&surface->current, next, surface);
	surface_update_damage(&surface->buffer_damage, &surface->current);

	if (invalid_buffer) {
		surface_apply_damage(surface);
	}
	surface_update_opaque_region(surface);
	surface_update_input_region(surface);

	struct wyo_subsurface *subsurface;
	wl_list_for_each(subsurface, &surface->current.subsurfaces_below, current.link) {
		subsurface_handle_parent_commit(subsurface);
	}
	wl_list_for_each(subsurface, &surface->current.subsurfaces_above, current.link) {
		subsurface_handle_parent_commit(subsurface);
	}

	// If we're committing the pending state, bump the pending sequence number
	// here, to allow commit listeners to lock the new pending state.
	if (next == &surface->pending) {
		surface->pending.seq++;
	}

	struct wyo_surface_synced *synced;
	wl_list_for_each(synced, &surface->synced, link) {
		if (synced->impl->commit) {
			synced->impl->commit(synced);
		}
	}

	if (surface->role != NULL && surface->role->commit != NULL &&
			(surface->role_resource != NULL || surface->role->no_object)) {
		surface->role->commit(surface);
	}

	wl_signal_emit_mutable(&surface->events.commit, surface);

	// Release the buffer after emitting the commit event, so that listeners can
	// access it. Don't leave the buffer locked so that wl_shm buffers can be
	// released immediately on commit when they are uploaded to the GPU.
	wlr_buffer_unlock(surface->current.buffer);
	surface->current.buffer = NULL;
}

static void surface_handle_commit(struct wl_client *client,
		struct wl_resource *resource) {
	struct wyo_surface *surface = wyo_surface_from_resource(resource);
	surface->handling_commit = true;

	surface_finalize_pending(surface);

	if (surface->role != NULL && surface->role->client_commit != NULL &&
			(surface->role_resource != NULL || surface->role->no_object)) {
		surface->role->client_commit(surface);
	}

	wl_signal_emit_mutable(&surface->events.client_commit, NULL);

	surface->handling_commit = false;
	if (surface->pending_rejected) {
		return;
	}

	if (surface->pending.cached_state_locks > 0 || !wl_list_empty(&surface->cached)) {
		surface_cache_pending(surface);
	} else {
		surface_commit_state(surface, &surface->pending);
	}
}

static void surface_handle_set_buffer_transform(struct wl_client *client,
		struct wl_resource *resource, int32_t transform) {
	if (transform < WL_OUTPUT_TRANSFORM_NORMAL ||
			transform > WL_OUTPUT_TRANSFORM_FLIPPED_270) {
		wl_resource_post_error(resource, WL_SURFACE_ERROR_INVALID_TRANSFORM,
			"Specified transform value (%d) is invalid", transform);
		return;
	}
	struct wyo_surface *surface = wyo_surface_from_resource(resource);
	surface->pending.committed |= WYO_SURFACE_STATE_TRANSFORM;
	surface->pending.transform = transform;
}

static void surface_handle_set_buffer_scale(struct wl_client *client,
		struct wl_resource *resource, int32_t scale) {
	if (scale <= 0) {
		wl_resource_post_error(resource, WL_SURFACE_ERROR_INVALID_SCALE,
			"Specified scale value (%d) is not positive", scale);
		return;
	}
	struct wyo_surface *surface = wyo_surface_from_resource(resource);
	surface->pending.committed |= WYO_SURFACE_STATE_SCALE;
	surface->pending.scale = scale;
}

static void surface_handle_damage_buffer(struct wl_client *client,
		struct wl_resource *resource,
		int32_t x, int32_t y, int32_t width,
		int32_t height) {
	struct wyo_surface *surface = wyo_surface_from_resource(resource);
	if (width < 0 || height < 0) {
		return;
	}
	surface->pending.committed |= WYO_SURFACE_STATE_BUFFER_DAMAGE;
	pixman_region32_union_rect(&surface->pending.buffer_damage,
		&surface->pending.buffer_damage,
		x, y, width, height);
}

static void surface_handle_offset(struct wl_client *client,
		struct wl_resource *resource, int32_t x, int32_t y) {
	struct wyo_surface *surface = wyo_surface_from_resource(resource);

	surface->pending.committed |= WYO_SURFACE_STATE_OFFSET;
	surface->pending.dx = x;
	surface->pending.dy = y;
}

static const struct wl_surface_interface surface_implementation = {
	.destroy = surface_handle_destroy,
	.attach = surface_handle_attach,
	.damage = surface_handle_damage,
	.frame = surface_handle_frame,
	.set_opaque_region = surface_handle_set_opaque_region,
	.set_input_region = surface_handle_set_input_region,
	.commit = surface_handle_commit,
	.set_buffer_transform = surface_handle_set_buffer_transform,
	.set_buffer_scale = surface_handle_set_buffer_scale,
	.damage_buffer = surface_handle_damage_buffer,
	.offset = surface_handle_offset,
};

struct wyo_surface *wyo_surface_from_resource(struct wl_resource *resource) {
	if (!wl_resource_instance_of(resource, &wl_surface_interface,
			&surface_implementation)) {
		fprintf(stderr, "wyowm: surface assert: interface=%s\n",
			wl_resource_get_interface(resource)->name);
	}
	assert(wl_resource_instance_of(resource, &wl_surface_interface,
		&surface_implementation));
	return wl_resource_get_user_data(resource);
}

static bool surface_state_init(struct wyo_surface_state *state,
		struct wyo_surface *surface) {
	*state = (struct wyo_surface_state){
		.scale = 1,
		.transform = WL_OUTPUT_TRANSFORM_NORMAL,
	};

	wl_list_init(&state->subsurfaces_above);
	wl_list_init(&state->subsurfaces_below);

	wl_list_init(&state->frame_callback_list);

	pixman_region32_init(&state->surface_damage);
	pixman_region32_init(&state->buffer_damage);
	pixman_region32_init(&state->opaque);
	pixman_region32_init_rect(&state->input,
		INT32_MIN, INT32_MIN, UINT32_MAX, UINT32_MAX);

	wl_array_init(&state->synced);
	void *ptr = wl_array_add(&state->synced, surface->synced_len * sizeof(void *));
	return ptr != NULL;
}

static void surface_state_finish(struct wyo_surface_state *state) {
	wlr_buffer_unlock(state->buffer);

	struct wl_resource *resource, *tmp;
	wl_resource_for_each_safe(resource, tmp, &state->frame_callback_list) {
		wl_resource_destroy(resource);
	}

	pixman_region32_fini(&state->surface_damage);
	pixman_region32_fini(&state->buffer_damage);
	pixman_region32_fini(&state->opaque);
	pixman_region32_fini(&state->input);

	wl_array_release(&state->synced);
}

static void surface_state_destroy_cached(struct wyo_surface_state *state,
		struct wyo_surface *surface) {
	void **synced_states = state->synced.data;
	struct wyo_surface_synced *synced;
	wl_list_for_each(synced, &surface->synced, link) {
		surface_synced_destroy_state(synced, synced_states[synced->index]);
	}

	surface_state_finish(state);
	wl_list_remove(&state->cached_state_link);
	free(state);
}

static void surface_output_destroy(struct wyo_surface_output *surface_output);
static void surface_destroy_role_object(struct wyo_surface *surface);

static void surface_handle_resource_destroy(struct wl_resource *resource) {
	struct wyo_surface *surface = wyo_surface_from_resource(resource);

	surface_destroy_role_object(surface);

	wl_signal_emit_mutable(&surface->events.destroy, surface);
	wlr_addon_set_finish(&surface->addons);

	assert(wl_list_empty(&surface->events.client_commit.listener_list));
	assert(wl_list_empty(&surface->events.commit.listener_list));
	assert(wl_list_empty(&surface->events.map.listener_list));
	assert(wl_list_empty(&surface->events.unmap.listener_list));
	assert(wl_list_empty(&surface->events.destroy.listener_list));
	assert(wl_list_empty(&surface->events.new_subsurface.listener_list));

	assert(wl_list_empty(&surface->synced));

	struct wyo_surface_state *cached, *cached_tmp;
	wl_list_for_each_safe(cached, cached_tmp, &surface->cached, cached_state_link) {
		surface_state_destroy_cached(cached, surface);
	}

	wl_list_remove(&surface->role_resource_destroy.link);

	wl_list_remove(&surface->pending_buffer_resource_destroy.link);

	surface_state_finish(&surface->pending);
	surface_state_finish(&surface->current);
	pixman_region32_fini(&surface->buffer_damage);
	pixman_region32_fini(&surface->opaque_region);
	pixman_region32_fini(&surface->input_region);
	if (surface->buffer != NULL) {
		wlr_buffer_unlock(&surface->buffer->base);
	}

	struct wyo_surface_output *surface_output, *surface_output_tmp;
	wl_list_for_each_safe(surface_output, surface_output_tmp,
			&surface->current_outputs, link) {
		surface_output_destroy(surface_output);
	}

	free(surface);
}

static struct wyo_surface *surface_create(struct wl_client *client,
		uint32_t version, uint32_t id, struct wyo_compositor *compositor) {
	struct wyo_surface *surface = calloc(1, sizeof(*surface));
	if (!surface) {
		wl_client_post_no_memory(client);
		return NULL;
	}
	surface->resource = wl_resource_create(client, &wl_surface_interface,
		version, id);
	if (surface->resource == NULL) {
		free(surface);
		wl_client_post_no_memory(client);
		return NULL;
	}
	wl_resource_set_implementation(surface->resource, &surface_implementation,
		surface, surface_handle_resource_destroy);

	fprintf(stderr, "New wyo_surface %p (res %p)", surface, surface->resource);

	surface->compositor = compositor;

	surface_state_init(&surface->current, surface);
	surface_state_init(&surface->pending, surface);
	surface->pending.seq = 1;

	wl_signal_init(&surface->events.client_commit);
	wl_signal_init(&surface->events.commit);
	wl_signal_init(&surface->events.map);
	wl_signal_init(&surface->events.unmap);
	wl_signal_init(&surface->events.destroy);
	wl_signal_init(&surface->events.new_subsurface);

	wl_list_init(&surface->current_outputs);
	wl_list_init(&surface->cached);
	pixman_region32_init(&surface->buffer_damage);
	pixman_region32_init(&surface->opaque_region);
	pixman_region32_init(&surface->input_region);
	wlr_addon_set_init(&surface->addons);
	wl_list_init(&surface->synced);

	wl_list_init(&surface->role_resource_destroy.link);

	surface->pending_buffer_resource_destroy.notify = pending_buffer_resource_handle_destroy;
	wl_list_init(&surface->pending_buffer_resource_destroy.link);

	return surface;
}

struct wlr_texture *wyo_surface_get_texture(struct wyo_surface *surface) {
	if (surface->buffer == NULL) {
		return NULL;
	}
	return surface->buffer->texture;
}

bool wyo_surface_has_buffer(struct wyo_surface *surface) {
	return wyo_surface_state_has_buffer(&surface->current);
}

bool wyo_surface_state_has_buffer(const struct wyo_surface_state *state) {
	return state->buffer_width > 0 && state->buffer_height > 0;
}

void wyo_surface_map(struct wyo_surface *surface) {
	if (surface->mapped) {
		return;
	}
	assert(wyo_surface_has_buffer(surface));
	surface->mapped = true;

	struct wyo_subsurface *subsurface;
	wl_list_for_each(subsurface, &surface->current.subsurfaces_below, current.link) {
		subsurface_consider_map(subsurface);
	}
	wl_list_for_each(subsurface, &surface->current.subsurfaces_above, current.link) {
		subsurface_consider_map(subsurface);
	}

	if (surface->role != NULL && surface->role->map != NULL &&
			(surface->role_resource != NULL || surface->role->no_object)) {
		surface->role->map(surface);
	}

	wl_signal_emit_mutable(&surface->events.map, NULL);
}

void wyo_surface_unmap(struct wyo_surface *surface) {
	if (!surface->mapped) {
		return;
	}
	surface->mapped = false;
	wl_signal_emit_mutable(&surface->events.unmap, NULL);
	if (surface->role != NULL && surface->role->unmap != NULL &&
			(surface->role_resource != NULL || surface->role->no_object)) {
		surface->role->unmap(surface);
	}

	struct wyo_subsurface *subsurface;
	wl_list_for_each(subsurface, &surface->current.subsurfaces_below, current.link) {
		wyo_surface_unmap(subsurface->surface);
	}
	wl_list_for_each(subsurface, &surface->current.subsurfaces_above, current.link) {
		wyo_surface_unmap(subsurface->surface);
	}
}

void wyo_surface_reject_pending(struct wyo_surface *surface, struct wl_resource *resource,
		uint32_t code, const char *msg, ...) {
	assert(surface->handling_commit);
	if (surface->pending_rejected) {
		return;
	}

	va_list args;
	va_start(args, msg);

	wl_resource_post_error_vargs(resource, code, msg, args);
	surface->pending_rejected = true;

	va_end(args);
}

bool wyo_surface_set_role(struct wyo_surface *surface, const struct wyo_surface_role *role,
		struct wl_resource *error_resource, uint32_t error_code) {
	assert(role != NULL);

	if (surface->role != NULL && surface->role != role) {
		if (error_resource != NULL) {
			wl_resource_post_error(error_resource, error_code,
				"Cannot assign role %s to wl_surface@%" PRIu32 ", already has role %s",
				role->name, wl_resource_get_id(surface->resource),
				surface->role->name);
		}
		return false;
	}
	if (surface->role_resource != NULL) {
		wl_resource_post_error(error_resource, error_code,
			"Cannot reassign role %s to wl_surface@%" PRIu32 ", role object still exists",
			role->name, wl_resource_get_id(surface->resource));
		return false;
	}

	surface->role = role;
	return true;
}

static void surface_handle_role_resource_destroy(struct wl_listener *listener, void *data) {
	struct wyo_surface *surface = wl_container_of(listener, surface, role_resource_destroy);
	surface_destroy_role_object(surface);
}

void wyo_surface_set_role_object(struct wyo_surface *surface, struct wl_resource *role_resource) {
	assert(surface->role != NULL);
	assert(!surface->role->no_object);
	assert(surface->role_resource == NULL);
	assert(role_resource != NULL);
	surface->role_resource = role_resource;
	surface->role_resource_destroy.notify = surface_handle_role_resource_destroy;
	wl_resource_add_destroy_listener(role_resource, &surface->role_resource_destroy);
}

static void surface_destroy_role_object(struct wyo_surface *surface) {
	if (surface->role_resource == NULL) {
		return;
	}
	wyo_surface_unmap(surface);
	if (surface->role->destroy != NULL) {
		surface->role->destroy(surface);
	}
	surface->role_resource = NULL;
	wl_list_remove(&surface->role_resource_destroy.link);
	wl_list_init(&surface->role_resource_destroy.link);
}

uint32_t wyo_surface_lock_pending(struct wyo_surface *surface) {
	surface->pending.cached_state_locks++;
	return surface->pending.seq;
}

void wyo_surface_unlock_cached(struct wyo_surface *surface, uint32_t seq) {
	if (surface->pending.seq == seq) {
		assert(surface->pending.cached_state_locks > 0);
		surface->pending.cached_state_locks--;
		return;
	}

	bool found = false;
	struct wyo_surface_state *cached;
	wl_list_for_each(cached, &surface->cached, cached_state_link) {
		if (cached->seq == seq) {
			found = true;
			break;
		}
	}
	assert(found);

	assert(cached->cached_state_locks > 0);
	cached->cached_state_locks--;

	if (cached->cached_state_locks != 0) {
		return;
	}

	if (cached->cached_state_link.prev != &surface->cached) {
		// This isn't the first cached state. This means we're blocked on a
		// previous cached state.
		return;
	}

	// TODO: consider merging all committed states together
	struct wyo_surface_state *next, *tmp;
	wl_list_for_each_safe(next, tmp, &surface->cached, cached_state_link) {
		if (next->cached_state_locks > 0) {
			break;
		}

		surface_commit_state(surface, next);
		surface_state_destroy_cached(next, surface);
	}
}

struct wyo_surface *wyo_surface_get_root_surface(struct wyo_surface *surface) {
	struct wyo_subsurface *subsurface;
	while ((subsurface = wyo_subsurface_try_from_wlr_surface(surface))) {
		surface = subsurface->parent;
	}
	return surface;
}

bool wyo_surface_point_accepts_input(struct wyo_surface *surface,
		double sx, double sy) {
	return sx >= 0 && sx < surface->current.width &&
		sy >= 0 && sy < surface->current.height &&
		pixman_region32_contains_point(&surface->input_region,
			floor(sx), floor(sy), NULL);
}

struct wyo_surface *wyo_surface_surface_at(struct wyo_surface *surface,
		double sx, double sy, double *sub_x, double *sub_y) {
	struct wyo_subsurface *subsurface;
	wl_list_for_each_reverse(subsurface, &surface->current.subsurfaces_above,
			current.link) {
		if (!subsurface->surface->mapped) {
			continue;
		}

		double _sub_x = subsurface->current.x;
		double _sub_y = subsurface->current.y;
		struct wyo_surface *sub = wyo_surface_surface_at(subsurface->surface,
			sx - _sub_x, sy - _sub_y, sub_x, sub_y);
		if (sub != NULL) {
			return sub;
		}
	}

	if (wyo_surface_point_accepts_input(surface, sx, sy)) {
		if (sub_x) {
			*sub_x = sx;
		}
		if (sub_y) {
			*sub_y = sy;
		}
		return surface;
	}

	wl_list_for_each_reverse(subsurface, &surface->current.subsurfaces_below,
			current.link) {
		if (!subsurface->surface->mapped) {
			continue;
		}

		double _sub_x = subsurface->current.x;
		double _sub_y = subsurface->current.y;
		struct wyo_surface *sub = wyo_surface_surface_at(subsurface->surface,
			sx - _sub_x, sy - _sub_y, sub_x, sub_y);
		if (sub != NULL) {
			return sub;
		}
	}

	return NULL;
}

static void surface_output_destroy(struct wyo_surface_output *surface_output) {
	wl_list_remove(&surface_output->bind.link);
	wl_list_remove(&surface_output->destroy.link);
	wl_list_remove(&surface_output->link);

	free(surface_output);
}

static void surface_handle_output_bind(struct wl_listener *listener,
		void *data) {
	struct wlr_output_event_bind *evt = data;
	struct wyo_surface_output *surface_output =
		wl_container_of(listener, surface_output, bind);
	struct wl_client *client = wl_resource_get_client(
			surface_output->surface->resource);
	if (client == wl_resource_get_client(evt->resource)) {
		wl_surface_send_enter(surface_output->surface->resource, evt->resource);
	}
}

static void surface_handle_output_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_surface_output *surface_output =
		wl_container_of(listener, surface_output, destroy);
	surface_output_destroy(surface_output);
}

void wyo_surface_send_enter(struct wyo_surface *surface,
		struct wlr_output *output) {
	struct wl_client *client = wl_resource_get_client(surface->resource);
	struct wyo_surface_output *surface_output;
	struct wl_resource *resource;

	wl_list_for_each(surface_output, &surface->current_outputs, link) {
		if (surface_output->output == output) {
			return;
		}
	}

	surface_output = calloc(1, sizeof(*surface_output));
	if (surface_output == NULL) {
		return;
	}
	surface_output->bind.notify = surface_handle_output_bind;
	surface_output->destroy.notify = surface_handle_output_destroy;

	wl_signal_add(&output->events.bind, &surface_output->bind);
	wl_signal_add(&output->events.destroy, &surface_output->destroy);

	surface_output->surface = surface;
	surface_output->output = output;
	wl_list_insert(&surface->current_outputs, &surface_output->link);

	wl_resource_for_each(resource, &output->resources) {
		if (client == wl_resource_get_client(resource)) {
			wl_surface_send_enter(surface->resource, resource);
		}
	}
}

void wyo_surface_send_leave(struct wyo_surface *surface,
		struct wlr_output *output) {
	struct wl_client *client = wl_resource_get_client(surface->resource);
	struct wyo_surface_output *surface_output, *tmp;
	struct wl_resource *resource;

	wl_list_for_each_safe(surface_output, tmp,
			&surface->current_outputs, link) {
		if (surface_output->output == output) {
			surface_output_destroy(surface_output);
			wl_resource_for_each(resource, &output->resources) {
				if (client == wl_resource_get_client(resource)) {
					wl_surface_send_leave(surface->resource, resource);
				}
			}
			break;
		}
	}
}

void wyo_surface_send_frame_done(struct wyo_surface *surface,
		const struct timespec *when) {
	struct wl_resource *resource, *tmp;
	wl_resource_for_each_safe(resource, tmp,
			&surface->current.frame_callback_list) {
		wl_callback_send_done(resource, timespec_to_msec(when));
		wl_resource_destroy(resource);
	}
}

static void surface_for_each_surface(struct wyo_surface *surface, int x, int y,
		wyo_surface_iterator_func_t iterator, void *user_data) {
	struct wyo_subsurface *subsurface;
	wl_list_for_each(subsurface, &surface->current.subsurfaces_below, current.link) {
		if (!subsurface->surface->mapped) {
			continue;
		}

		struct wyo_subsurface_parent_state *state = &subsurface->current;
		int sx = state->x;
		int sy = state->y;

		surface_for_each_surface(subsurface->surface, x + sx, y + sy,
			iterator, user_data);
	}

	iterator(surface, x, y, user_data);

	wl_list_for_each(subsurface, &surface->current.subsurfaces_above, current.link) {
		if (!subsurface->surface->mapped) {
			continue;
		}

		struct wyo_subsurface_parent_state *state = &subsurface->current;
		int sx = state->x;
		int sy = state->y;

		surface_for_each_surface(subsurface->surface, x + sx, y + sy,
			iterator, user_data);
	}
}

void wyo_surface_for_each_surface(struct wyo_surface *surface,
		wyo_surface_iterator_func_t iterator, void *user_data) {
	surface_for_each_surface(surface, 0, 0, iterator, user_data);
}

struct bound_acc {
	int32_t min_x, min_y;
	int32_t max_x, max_y;
};

static void handle_bounding_box_surface(struct wyo_surface *surface,
		int x, int y, void *data) {
	struct bound_acc *acc = data;

	acc->min_x = min(x, acc->min_x);
	acc->min_y = min(y, acc->min_y);

	acc->max_x = max(x + surface->current.width, acc->max_x);
	acc->max_y = max(y + surface->current.height, acc->max_y);
}

void wyo_surface_get_extents(struct wyo_surface *surface, struct wlr_box *box) {
	struct bound_acc acc = {
		.min_x = 0,
		.min_y = 0,
		.max_x = surface->current.width,
		.max_y = surface->current.height,
	};

	wyo_surface_for_each_surface(surface, handle_bounding_box_surface, &acc);

	box->x = acc.min_x;
	box->y = acc.min_y;
	box->width = acc.max_x - acc.min_x;
	box->height = acc.max_y - acc.min_y;
}

static void crop_region(pixman_region32_t *dst, pixman_region32_t *src,
		const struct wlr_box *box) {
	pixman_region32_intersect_rect(dst, src,
		box->x, box->y, box->width, box->height);
	pixman_region32_translate(dst, -box->x, -box->y);
}

void wyo_surface_get_effective_damage(struct wyo_surface *surface,
		pixman_region32_t *damage) {
	pixman_region32_clear(damage);

	// Transform and copy the buffer damage in terms of surface coordinates.
	wlr_region_transform(damage, &surface->buffer_damage,
		surface->current.transform, surface->current.buffer_width,
		surface->current.buffer_height);
	wlr_region_scale(damage, damage, 1.0 / (float)surface->current.scale);

	if (surface->current.viewport.has_src) {
		struct wlr_box src_box = {
			.x = floor(surface->current.viewport.src.x),
			.y = floor(surface->current.viewport.src.y),
			.width = ceil(surface->current.viewport.src.width),
			.height = ceil(surface->current.viewport.src.height),
		};
		crop_region(damage, damage, &src_box);
	}
	if (surface->current.viewport.has_dst) {
		int src_width, src_height;
		surface_state_viewport_src_size(&surface->current,
			&src_width, &src_height);
		float scale_x = (float)surface->current.viewport.dst_width / src_width;
		float scale_y = (float)surface->current.viewport.dst_height / src_height;
		wlr_region_scale_xy(damage, damage, scale_x, scale_y);
	}
}

void wyo_surface_get_buffer_source_box(struct wyo_surface *surface,
		struct wlr_fbox *box) {
	box->x = box->y = 0;
	box->width = surface->current.buffer_width;
	box->height = surface->current.buffer_height;

	if (surface->current.viewport.has_src) {
		box->x = surface->current.viewport.src.x * surface->current.scale;
		box->y = surface->current.viewport.src.y * surface->current.scale;
		box->width = surface->current.viewport.src.width * surface->current.scale;
		box->height = surface->current.viewport.src.height * surface->current.scale;

		int width, height;
		surface_state_transformed_buffer_size(&surface->current, &width, &height);
		wlr_fbox_transform(box, box,
			wlr_output_transform_invert(surface->current.transform),
			width, height);
	}
}

void wyo_surface_set_preferred_buffer_scale(struct wyo_surface *surface,
		int32_t scale) {
	assert(scale > 0);

	if (wl_resource_get_version(surface->resource) <
			WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION) {
		return;
	}

	if (surface->preferred_buffer_scale == scale) {
		return;
	}

	wl_surface_send_preferred_buffer_scale(surface->resource, scale);
	surface->preferred_buffer_scale = scale;
}

void wyo_surface_set_preferred_buffer_transform(struct wyo_surface *surface,
		enum wl_output_transform transform) {
	if (wl_resource_get_version(surface->resource) <
			WL_SURFACE_PREFERRED_BUFFER_TRANSFORM_SINCE_VERSION) {
		return;
	}

	if (surface->preferred_buffer_transform == transform &&
			surface->preferred_buffer_transform_sent) {
		return;
	}

	wl_surface_send_preferred_buffer_transform(surface->resource, transform);
	surface->preferred_buffer_transform_sent = true;
	surface->preferred_buffer_transform = transform;
}

static const struct wl_compositor_interface compositor_impl;

static struct wyo_compositor *compositor_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wl_compositor_interface,
		&compositor_impl));
	return wl_resource_get_user_data(resource);
}

static void compositor_create_surface(struct wl_client *client,
		struct wl_resource *resource, uint32_t id) {
	struct wyo_compositor *compositor = compositor_from_resource(resource);

	struct wyo_surface *surface = surface_create(client,
		wl_resource_get_version(resource), id, compositor);
	if (surface == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_signal_emit_mutable(&compositor->events.new_surface, surface);
}

static void compositor_create_region(struct wl_client *client,
		struct wl_resource *resource, uint32_t id) {
	region_create(client, wl_resource_get_version(resource), id);
}

static const struct wl_compositor_interface compositor_impl = {
	.create_surface = compositor_create_surface,
	.create_region = compositor_create_region,
};

static void compositor_bind(struct wl_client *wl_client, void *data,
		uint32_t version, uint32_t id) {
	struct wyo_compositor *compositor = data;

	struct wl_resource *resource =
		wl_resource_create(wl_client, &wl_compositor_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}
	wl_resource_set_implementation(resource, &compositor_impl, compositor, NULL);
}

static void compositor_handle_display_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_compositor *compositor =
		wl_container_of(listener, compositor, display_destroy);
	wl_signal_emit_mutable(&compositor->events.destroy, NULL);

	assert(wl_list_empty(&compositor->events.new_surface.listener_list));
	assert(wl_list_empty(&compositor->events.destroy.listener_list));

	wl_list_remove(&compositor->display_destroy.link);
	wl_list_remove(&compositor->renderer_destroy.link);
	wl_global_destroy(compositor->global);
	free(compositor);
}

static void compositor_handle_renderer_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_compositor *compositor =
		wl_container_of(listener, compositor, renderer_destroy);
	wyo_compositor_set_renderer(compositor, NULL);
}

struct wyo_compositor *wyo_compositor_create(struct wl_display *display,
		uint32_t version, struct wlr_renderer *renderer) {
	assert(version <= COMPOSITOR_VERSION);

	struct wyo_compositor *compositor = calloc(1, sizeof(*compositor));
	if (!compositor) {
		return NULL;
	}

	compositor->global = wl_global_create(display, &wl_compositor_interface,
		version, compositor, compositor_bind);
	if (!compositor->global) {
		free(compositor);
		return NULL;
	}

	wl_signal_init(&compositor->events.new_surface);
	wl_signal_init(&compositor->events.destroy);

	wl_list_init(&compositor->renderer_destroy.link);

	compositor->display_destroy.notify = compositor_handle_display_destroy;
	wl_display_add_destroy_listener(display, &compositor->display_destroy);

	wyo_compositor_set_renderer(compositor, renderer);

	return compositor;
}

void wyo_compositor_set_renderer(struct wyo_compositor *compositor,
		struct wlr_renderer *renderer) {
	wl_list_remove(&compositor->renderer_destroy.link);
	compositor->renderer = renderer;

	if (renderer != NULL) {
		compositor->renderer_destroy.notify = compositor_handle_renderer_destroy;
		wl_signal_add(&renderer->events.destroy, &compositor->renderer_destroy);
	} else {
		wl_list_init(&compositor->renderer_destroy.link);
	}
}

static bool surface_state_add_synced(struct wyo_surface_state *state, void *value) {
	void **ptr = wl_array_add(&state->synced, sizeof(void *));
	if (ptr == NULL) {
		return false;
	}
	*ptr = value;
	return true;
}

static void *surface_state_remove_synced(struct wyo_surface_state *state,
		struct wyo_surface_synced *synced) {
	void **synced_states = state->synced.data;
	void *synced_state = synced_states[synced->index];
	array_remove_at(&state->synced, synced->index * sizeof(void *), sizeof(void *));
	return synced_state;
}

static void surface_state_remove_and_destroy_synced(struct wyo_surface_state *state,
		struct wyo_surface_synced *synced) {
	void *synced_state = surface_state_remove_synced(state, synced);
	surface_synced_destroy_state(synced, synced_state);
}

bool wyo_surface_synced_init(struct wyo_surface_synced *synced,
		struct wyo_surface *surface, const struct wyo_surface_synced_impl *impl,
		void *pending, void *current) {
	assert(impl->state_size > 0);

	struct wyo_surface_synced *other;
	wl_list_for_each(other, &surface->synced, link) {
		assert(synced != other);
	}

	memset(pending, 0, impl->state_size);
	memset(current, 0, impl->state_size);
	if (impl->init_state) {
		impl->init_state(pending);
		impl->init_state(current);
	}
	if (!surface_state_add_synced(&surface->pending, pending)) {
		goto error_init;
	}
	if (!surface_state_add_synced(&surface->current, current)) {
		goto error_pending;
	}

	*synced = (struct wyo_surface_synced){
		.surface = surface,
		.impl = impl,
		.index = surface->synced_len,
	};

	struct wyo_surface_state *cached;
	wl_list_for_each(cached, &surface->cached, cached_state_link) {
		void *synced_state = surface_synced_create_state(synced);
		if (synced_state == NULL ||
				!surface_state_add_synced(cached, synced_state)) {
			surface_synced_destroy_state(synced, synced_state);
			goto error_cached;
		}
	}

	wl_list_insert(&surface->synced, &synced->link);
	surface->synced_len++;

	return true;

error_cached:;
	struct wyo_surface_state *failed_at = cached;
	wl_list_for_each(cached, &surface->cached, cached_state_link) {
		if (cached == failed_at) {
			break;
		}
		surface_state_remove_and_destroy_synced(cached, synced);
	}
	surface_state_remove_synced(&surface->current, synced);
error_pending:
	surface_state_remove_synced(&surface->pending, synced);
error_init:
	if (synced->impl->finish_state) {
		synced->impl->finish_state(pending);
		synced->impl->finish_state(current);
	}
	return false;
}

void wyo_surface_synced_finish(struct wyo_surface_synced *synced) {
	struct wyo_surface *surface = synced->surface;

	bool found = false;
	struct wyo_surface_synced *other;
	wl_list_for_each(other, &surface->synced, link) {
		if (other == synced) {
			found = true;
		} else if (other->index > synced->index) {
			other->index--;
		}
	}
	assert(found);

	struct wyo_surface_state *cached;
	wl_list_for_each(cached, &surface->cached, cached_state_link) {
		surface_state_remove_and_destroy_synced(cached, synced);
	}

	void *pending = surface_state_remove_synced(&surface->pending, synced);
	void *current = surface_state_remove_synced(&surface->current, synced);
	if (synced->impl->finish_state) {
		synced->impl->finish_state(pending);
		synced->impl->finish_state(current);
	}

	wl_list_remove(&synced->link);
	synced->surface->synced_len--;
}

void *wyo_surface_synced_get_state(struct wyo_surface_synced *synced,
		const struct wyo_surface_state *state) {
	void **synced_states = state->synced.data;
	return synced_states[synced->index];
}

// Note: wl_subsurface becomes inert on parent surface destroy

#define SUBCOMPOSITOR_VERSION 1

static bool subsurface_is_synchronized(struct wyo_subsurface *subsurface) {
	while (subsurface != NULL) {
		if (subsurface->synchronized) {
			return true;
		}

		subsurface = wyo_subsurface_try_from_wlr_surface(subsurface->parent);
	}

	return false;
}

static const struct wl_subsurface_interface subsurface_implementation;

static void subsurface_destroy(struct wyo_subsurface *subsurface) {
	if (subsurface->has_cache) {
		wyo_surface_unlock_cached(subsurface->surface, subsurface->cached_seq);
	}

	wyo_surface_unmap(subsurface->surface);

	wl_signal_emit_mutable(&subsurface->events.destroy, subsurface);

	assert(wl_list_empty(&subsurface->events.destroy.listener_list));

	wyo_surface_synced_finish(&subsurface->parent_synced);

	wl_list_remove(&subsurface->surface_client_commit.link);
	wl_list_remove(&subsurface->parent_destroy.link);

	wl_resource_set_user_data(subsurface->resource, NULL);
	free(subsurface);
}

/**
 * Get a wyo_subsurface from a wl_subsurface resource.
 *
 * Returns NULL if the subsurface is inert (e.g. the wl_surface object or the
 * parent surface got destroyed).
 */
static struct wyo_subsurface *subsurface_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wl_subsurface_interface,
		&subsurface_implementation));
	return wl_resource_get_user_data(resource);
}

static void subsurface_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void subsurface_handle_set_position(struct wl_client *client,
		struct wl_resource *resource, int32_t x, int32_t y) {
	struct wyo_subsurface *subsurface = subsurface_from_resource(resource);
	if (subsurface == NULL) {
		return;
	}

	subsurface->pending.x = x;
	subsurface->pending.y = y;
}

static struct wyo_subsurface *subsurface_find_sibling(
		struct wyo_subsurface *subsurface, struct wyo_surface *surface) {
	struct wyo_surface *parent = subsurface->parent;

	struct wyo_subsurface *sibling;
	wl_list_for_each(sibling, &parent->pending.subsurfaces_below, pending.link) {
		if (sibling->surface == surface && sibling != subsurface) {
			return sibling;
		}
	}
	wl_list_for_each(sibling, &parent->pending.subsurfaces_above, pending.link) {
		if (sibling->surface == surface && sibling != subsurface) {
			return sibling;
		}
	}

	return NULL;
}

static void subsurface_handle_place_above(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *sibling_resource) {
	struct wyo_subsurface *subsurface = subsurface_from_resource(resource);
	if (subsurface == NULL) {
		return;
	}

	struct wyo_surface *sibling_surface =
		wyo_surface_from_resource(sibling_resource);

	struct wl_list *node;
	if (sibling_surface == subsurface->parent) {
		node = &subsurface->parent->pending.subsurfaces_above;
	} else {
		struct wyo_subsurface *sibling =
			subsurface_find_sibling(subsurface, sibling_surface);
		if (!sibling) {
			wl_resource_post_error(subsurface->resource,
				WL_SUBSURFACE_ERROR_BAD_SURFACE,
				"%s: wl_surface@%" PRIu32 "is not a parent or sibling",
				"place_above", wl_resource_get_id(sibling_resource));
			return;
		}
		node = &sibling->pending.link;
	}

	wl_list_remove(&subsurface->pending.link);
	wl_list_insert(node, &subsurface->pending.link);
}

static void subsurface_handle_place_below(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *sibling_resource) {
	struct wyo_subsurface *subsurface = subsurface_from_resource(resource);
	if (subsurface == NULL) {
		return;
	}

	struct wyo_surface *sibling_surface =
		wyo_surface_from_resource(sibling_resource);

	struct wl_list *node;
	if (sibling_surface == subsurface->parent) {
		node = &subsurface->parent->pending.subsurfaces_below;
	} else {
		struct wyo_subsurface *sibling =
			subsurface_find_sibling(subsurface, sibling_surface);
		if (!sibling) {
			wl_resource_post_error(subsurface->resource,
				WL_SUBSURFACE_ERROR_BAD_SURFACE,
				"%s: wl_surface@%" PRIu32 " is not a parent or sibling",
				"place_below", wl_resource_get_id(sibling_resource));
			return;
		}
		node = &sibling->pending.link;
	}

	wl_list_remove(&subsurface->pending.link);
	wl_list_insert(node->prev, &subsurface->pending.link);
}

static void subsurface_handle_set_sync(struct wl_client *client,
		struct wl_resource *resource) {
	struct wyo_subsurface *subsurface = subsurface_from_resource(resource);
	if (subsurface == NULL) {
		return;
	}

	subsurface->synchronized = true;
}

static void subsurface_handle_set_desync(struct wl_client *client,
		struct wl_resource *resource) {
	struct wyo_subsurface *subsurface = subsurface_from_resource(resource);
	if (subsurface == NULL) {
		return;
	}

	if (subsurface->synchronized) {
		subsurface->synchronized = false;

		if (!subsurface_is_synchronized(subsurface) &&
				subsurface->has_cache) {
			wyo_surface_unlock_cached(subsurface->surface,
				subsurface->cached_seq);
			subsurface->has_cache = false;
		}
	}
}

static const struct wl_subsurface_interface subsurface_implementation = {
	.destroy = subsurface_handle_destroy,
	.set_position = subsurface_handle_set_position,
	.place_above = subsurface_handle_place_above,
	.place_below = subsurface_handle_place_below,
	.set_sync = subsurface_handle_set_sync,
	.set_desync = subsurface_handle_set_desync,
};

const struct wyo_surface_role subsurface_role;

void subsurface_consider_map(struct wyo_subsurface *subsurface) {
	if (subsurface->added && subsurface->parent->mapped &&
			wyo_surface_has_buffer(subsurface->surface)) {
		wyo_surface_map(subsurface->surface);
	}
}

static void subsurface_role_commit(struct wyo_surface *surface) {
	struct wyo_subsurface *subsurface = wyo_subsurface_try_from_wlr_surface(surface);
	if (subsurface == NULL) {
		return;
	}

	subsurface_consider_map(subsurface);
}

static void subsurface_role_destroy(struct wyo_surface *surface) {
	struct wyo_subsurface *subsurface = wyo_subsurface_try_from_wlr_surface(surface);
	if (subsurface == NULL) {
		return;
	}

	subsurface_destroy(subsurface);
}

const struct wyo_surface_role subsurface_role = {
	.name = "wl_subsurface",
	.commit = subsurface_role_commit,
	.destroy = subsurface_role_destroy,
};

static void surface_synced_init_state(void *_state) {
	struct wyo_subsurface_parent_state *state = _state;
	wl_list_init(&state->link);
}

static void surface_synced_finish_state(void *_state) {
	struct wyo_subsurface_parent_state *state = _state;
	wl_list_remove(&state->link);
}

static void ssm_1b(void *_dst, void *_src) {
	struct wyo_subsurface_parent_state *dst = _dst, *src = _src;
	dst->x = src->x;
	dst->y = src->y;
	dst->synced = src->synced;

	// For the sake of simplicity, copying the position in list is done by the
	// parent itself
}

static struct wyo_surface_synced_impl surface_synced_impl = {
	.state_size = sizeof(struct wyo_subsurface_parent_state),
	.init_state = surface_synced_init_state,
	.finish_state = surface_synced_finish_state,
	.move_state = ssm_1b,
};

static void subsurface_handle_parent_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_subsurface *subsurface =
		wl_container_of(listener, subsurface, parent_destroy);
	// Once the parent is destroyed, the client has no way to use the
	// wl_subsurface object anymore, so we can destroy it.
	subsurface_destroy(subsurface);
}

static void subsurface_handle_surface_client_commit(
		struct wl_listener *listener, void *data) {
	struct wyo_subsurface *subsurface =
		wl_container_of(listener, subsurface, surface_client_commit);
	struct wyo_surface *surface = subsurface->surface;

	if (subsurface_is_synchronized(subsurface)) {
		if (subsurface->has_cache) {
			// We already lock a previous commit. The prevents any future
			// commit to be applied before we release the previous commit.
			return;
		}
		subsurface->has_cache = true;
		subsurface->cached_seq = wyo_surface_lock_pending(surface);
	} else if (subsurface->has_cache) {
		wyo_surface_unlock_cached(surface, subsurface->cached_seq);
		subsurface->has_cache = false;
	}
}

void subsurface_handle_parent_commit(struct wyo_subsurface *subsurface) {
	if (subsurface->synchronized && subsurface->has_cache) {
		wyo_surface_unlock_cached(subsurface->surface, subsurface->cached_seq);
		subsurface->has_cache = false;
	}

	if (!subsurface->added) {
		subsurface->added = true;
		wl_signal_emit_mutable(&subsurface->parent->events.new_subsurface,
			subsurface);
		subsurface_consider_map(subsurface);
	}
}

struct wyo_subsurface *wyo_subsurface_try_from_wlr_surface(struct wyo_surface *surface) {
	if (surface->role != &subsurface_role || surface->role_resource == NULL) {
		return NULL;
	}
	return subsurface_from_resource(surface->role_resource);
}

static void subcompositor_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void subcompositor_handle_get_subsurface(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *surface_resource,
		struct wl_resource *parent_resource) {
	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);
	struct wyo_surface *parent = wyo_surface_from_resource(parent_resource);

	struct wyo_subsurface *subsurface = calloc(1, sizeof(*subsurface));
	if (!subsurface) {
		wl_client_post_no_memory(client);
		return;
	}

	if (!wyo_surface_set_role(surface, &subsurface_role,
			resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE)) {
		free(subsurface);
		return;
	}

	if (wyo_surface_get_root_surface(parent) == surface) {
		wl_resource_post_error(resource,
			WL_SUBCOMPOSITOR_ERROR_BAD_PARENT,
			"wl_subsurface@%" PRIu32
			" cannot be a parent of itself or its ancestor", id);
		free(subsurface);
		return;
	}

	if (!wyo_surface_synced_init(&subsurface->parent_synced, parent, &surface_synced_impl,
			&subsurface->pending, &subsurface->current)) {
		free(subsurface);
		wl_client_post_no_memory(client);
		return;
	}

	subsurface->synchronized = true;
	subsurface->surface = surface;
	subsurface->resource = wl_resource_create(client, &wl_subsurface_interface,
		wl_resource_get_version(resource), id);
	if (subsurface->resource == NULL) {
		wyo_surface_synced_finish(&subsurface->parent_synced);
		free(subsurface);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(subsurface->resource,
		&subsurface_implementation, subsurface, NULL);

	// In surface_state_move() we commit sub-surface order. To do so we need to
	// iterate over the list of sub-surfaces from a struct wyo_surface_state.
	// Store a pointer to struct wyo_surface_synced to facilitate this.
	subsurface->pending.synced = &subsurface->parent_synced;
	subsurface->current.synced = &subsurface->parent_synced;

	struct wyo_surface_state *cached;
	wl_list_for_each(cached, &parent->cached, cached_state_link) {
		struct wyo_subsurface_parent_state *sub_state =
			wyo_surface_synced_get_state(&subsurface->parent_synced, cached);
		sub_state->synced = &subsurface->parent_synced;
	}

	wyo_surface_set_role_object(surface, subsurface->resource);

	wl_signal_init(&subsurface->events.destroy);

	wl_signal_add(&surface->events.client_commit,
		&subsurface->surface_client_commit);
	subsurface->surface_client_commit.notify =
		subsurface_handle_surface_client_commit;

	// link parent
	subsurface->parent = parent;
	wl_signal_add(&parent->events.destroy, &subsurface->parent_destroy);
	subsurface->parent_destroy.notify = subsurface_handle_parent_destroy;

	wl_list_remove(&subsurface->pending.link);
	wl_list_insert(parent->pending.subsurfaces_above.prev,
		&subsurface->pending.link);
}

static const struct wl_subcompositor_interface subcompositor_impl = {
	.destroy = subcompositor_handle_destroy,
	.get_subsurface = subcompositor_handle_get_subsurface,
};

static void subcompositor_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wyo_subcompositor *subcompositor = data;
	struct wl_resource *resource =
		wl_resource_create(client, &wl_subcompositor_interface, 1, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &subcompositor_impl,
		subcompositor, NULL);
}

static void subcompositor_handle_display_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_subcompositor *subcompositor =
		wl_container_of(listener, subcompositor, display_destroy);
	wl_signal_emit_mutable(&subcompositor->events.destroy, NULL);

	assert(wl_list_empty(&subcompositor->events.destroy.listener_list));

	wl_list_remove(&subcompositor->display_destroy.link);
	wl_global_destroy(subcompositor->global);
	free(subcompositor);
}

struct wyo_subcompositor *wyo_subcompositor_create(struct wl_display *display) {
	struct wyo_subcompositor *subcompositor = calloc(1, sizeof(*subcompositor));
	if (!subcompositor) {
		return NULL;
	}

	subcompositor->global = wl_global_create(display,
		&wl_subcompositor_interface, SUBCOMPOSITOR_VERSION,
		subcompositor, subcompositor_bind);
	if (!subcompositor->global) {
		free(subcompositor);
		return NULL;
	}

	wl_signal_init(&subcompositor->events.destroy);

	subcompositor->display_destroy.notify = subcompositor_handle_display_destroy;
	wl_display_add_destroy_listener(display, &subcompositor->display_destroy);

	return subcompositor;
}

#pragma GCC diagnostic pop

/* Region protocol, ported in-tree from wlroots 0.20.2 (MIT). */
static const struct wl_region_interface region_impl;

static pixman_region32_t *region_from_resource(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wl_region_interface,
		&region_impl));
	return wl_resource_get_user_data(resource);
}

const pixman_region32_t *wyo_region_from_resource(struct wl_resource *resource) {
	return region_from_resource(resource);
}

static void region_add(struct wl_client *client, struct wl_resource *resource,
		int32_t x, int32_t y, int32_t width, int32_t height) {
	pixman_region32_t *region = region_from_resource(resource);
	pixman_region32_union_rect(region, region, x, y, width, height);
}

static void region_subtract(struct wl_client *client, struct wl_resource *resource,
		int32_t x, int32_t y, int32_t width, int32_t height) {
	pixman_region32_t *region = region_from_resource(resource);
	pixman_region32_union_rect(region, region, x, y, width, height);

	pixman_region32_t rect;
	pixman_region32_init_rect(&rect, x, y, width, height);
	pixman_region32_subtract(region, region, &rect);
	pixman_region32_fini(&rect);
}

static void region_destroy(struct wl_client *client, struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wl_region_interface region_impl = {
	.destroy = region_destroy,
	.add = region_add,
	.subtract = region_subtract,
};

static void region_handle_resource_destroy(struct wl_resource *resource) {
	pixman_region32_t *reg = region_from_resource(resource);
	pixman_region32_fini(reg);
	free(reg);
}

struct wl_resource *region_create(struct wl_client *client,
		uint32_t version, uint32_t id) {
	pixman_region32_t *region = calloc(1, sizeof(*region));
	if (region == NULL) {
		wl_client_post_no_memory(client);
		return NULL;
	}

	pixman_region32_init(region);

	struct wl_resource *region_resource = wl_resource_create(client,
		&wl_region_interface, version, id);
	if (region_resource == NULL) {
		free(region);
		wl_client_post_no_memory(client);
		return NULL;
	}
	wl_resource_set_implementation(region_resource, &region_impl, region,
		region_handle_resource_destroy);

	return region_resource;
}
