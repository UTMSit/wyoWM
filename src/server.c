#include <sys/socket.h>
#include <poll.h>
#include "server.h"
#include "xwayland-shell-v1-protocol.h"
#include "view.h"
#include "input.h"
#include "wallpaper.h"
#define XWAYLAND_PATH "/usr/bin/Xwayland"
#define HAVE_XWAYLAND_LISTENFD 1
#define HAVE_XWAYLAND_TERMINATE_DELAY 1
#define HAVE_XWAYLAND_NO_TOUCH_POINTER_EMULATION 1
#define HAVE_XWAYLAND_FORCE_XRANDR_EMULATION 1
#include <stdnoreturn.h>
#include <sys/wait.h>
#include <wlr/util/log.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/mman.h>
#include <wlr/interfaces/wlr_buffer.h>
#include "linux-dmabuf-v1-protocol.h"
#include <xf86drm.h>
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

    bool ok = wyo_backend_test(server->backend, states, states_len);
    if (ok) {
        ok = wyo_backend_commit(server->backend, states, states_len);
    }

    if (ok) {
        struct wyo_output_configuration_head_v1 *head;
        wl_list_for_each(head, &config->heads, link) {
            struct wyo_output *wyo_output = head->state.output;
            if (!head->state.enabled) {
                wyo_output_layout_remove(server->output_layout, wyo_output);
            } else {
                wyo_output_layout_add(
                    server->output_layout, wyo_output,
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

    bool ok = wyo_backend_test(server->backend, states, states_len);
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
        struct wyo_output *wyo_output = output->wyo_output;
        struct wyo_output_configuration_head_v1 *head =
            wyo_output_configuration_head_v1_create(config, wyo_output);
        if (!head) continue;

        struct wlr_box box = {0};
        wyo_output_layout_get_box(server->output_layout, wyo_output, &box);
        head->state.x = box.x;
        head->state.y = box.y;
        head->state.enabled = wyo_output->enabled;
        head->state.mode = wyo_output->current_mode;
        head->state.scale = wyo_output->scale;
        head->state.transform = wyo_output->transform;
    }

    wyo_output_manager_v1_set_configuration(server->output_manager, config);
}

void server_apply_output_rules(Server *server) {
    if (!server || server->shutting_down) return;

    for (int i = 0; i < server->config.output_rule_count; i++) {
        const ConfigOutputRule *rule = &server->config.output_rules[i];
        Output *output = output_find_by_name(server, rule->name);
        if (!output || !output->wyo_output) continue;

        struct wyo_output_state state;
        wyo_output_state_init(&state);

        if (!rule->enabled) {
            wyo_output_state_set_enabled(&state, false);
            wyo_output_commit_state(output->wyo_output, &state);
            wyo_output_state_finish(&state);
            wyo_output_layout_remove(server->output_layout, output->wyo_output);
            continue;
        }

        wyo_output_state_set_enabled(&state, true);

        if (!rule->use_preferred) {
            struct wyo_output_mode *mode;
            wl_list_for_each(mode, &output->wyo_output->modes, link) {
                if (mode->width == rule->mode_width &&
                    mode->height == rule->mode_height) {
                    if (rule->mode_refresh == 0 ||
                        mode->refresh == rule->mode_refresh) {
                        wyo_output_state_set_mode(&state, mode);
                        break;
                    }
                }
            }
        }

        bool ok = wyo_output_commit_state(output->wyo_output, &state);
        wyo_output_state_finish(&state);

        if (ok) {
            wyo_output_layout_add(
                server->output_layout, output->wyo_output,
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
                if (output->wyo_output) {
                    wyo_output_schedule_frame(output->wyo_output);
                }
            }
        }
    }

    if (old_wallpaper) {
        wyo_buffer_unlock(old_wallpaper);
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
    wyo_xwayland_set_seat(server->xwayland, (struct wlr_seat *)server->seat);
    server_xwayland_update_cursor(server);
}

void server_xwayland_update_cursor(Server *server) {
    if (!server || !server->xwayland || !server->xcursor_manager) return;
    WyoXCursor *xcursor = wyo_xcursor_manager_get_xcursor(server->xcursor_manager, "left_ptr", 1);
    if (!xcursor || xcursor->image_count == 0) return;
    WyoXCursorImage *image = xcursor->images[0];
    struct wlr_buffer *buf = input_cursor_image_to_buffer(server, image);
    if (!buf) return;
    wyo_xwayland_set_cursor(server->xwayland, buf, image->hotspot_x, image->hotspot_y);
    wyo_buffer_drop(buf);
}

static void handle_xwayland_new_surface(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, xwayland_new_surface);
    struct wyo_xwayland_surface *xsurface = data;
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
    if ((struct wyo_seat_client *)event->seat_client != server->seat->pointer_state.focused_client) {
        return;
    }
    if (server->xcursor_manager) {
        const char *name = wyo_cursor_shape_v1_name(event->shape);
        const char *fallback_name = cursor_shape_fallback(name);
        if (fallback_name && fallback_name[0]) {
            input_set_cursor(server, fallback_name);
        }
    }
}

static void handle_new_output(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, new_output);
    struct wyo_output *wyo_output = data;
    output_create(server, wyo_output);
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
        view->output && view->output->wyo_output ? view->output->wyo_output->name : "-",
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
            out->wyo_output && out->wyo_output->name[0] ? out->wyo_output->name : "?");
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
        if (output->wyo_output) {
            wyo_output_schedule_frame(output->wyo_output);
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
        wyo_cursor_set_surface(server->cursor, NULL, 0, 0);
        wyo_cursor_unset_image(server->cursor);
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
    server->backend = wyo_backend_autocreate(server->loop, &server->session);
    if (!server->backend) return false;

    server->renderer = wyo_renderer_autocreate(server->backend);
    if (!server->renderer) return false;
    wyo_renderer_init_wl_display(server->renderer, server->display);

    server->allocator = wyo_allocator_autocreate(server->backend, server->renderer);
    if (!server->allocator) return false;

    if (!wyo_linux_dmabuf_v1_create_with_renderer(server->display, 4, server->renderer)) {
    }

    wyo_tearing_control_manager_create(server->display, 1);
    if (false) wlr_primary_selection_v1_device_manager_create(server->display);
    if (false) wlr_idle_inhibit_v1_create(server->display);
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

    wyo_text_input_manager_v3_create(server->display);
    wyo_pointer_gestures_v1_create(server->display);
    if (false) wlr_screencopy_manager_v1_create(server->display);

    server->cursor_shape_manager = wyo_cursor_shape_manager_v1_create(server->display, 1);
    if (server->cursor_shape_manager) {
        server->request_set_cursor_shape.notify = handle_request_set_cursor_shape;
        wl_signal_add(&server->cursor_shape_manager->events.request_set_shape, &server->request_set_cursor_shape);
    }

    wyo_fractional_scale_manager_v1_create(server->display, 1);
    (void)wyo_xdg_toplevel_icon_manager_v1_create(server->display, 1);

    server->output_layout = wyo_output_layout_create(server->display);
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
    server->xwayland = wyo_xwayland_create(server->display, server->compositor, false);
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

    if (!wyo_backend_start(server->backend)) exit(1);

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
        wyo_buffer_unlock(server->wallpaper_buffer);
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

static void hd_destroy_0(struct wl_listener *listener, void *data) {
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

	activation->display_destroy.notify = hd_destroy_0;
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
		const pixman_region32_t *region = wyo_region_from_resource(region_resource);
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
		const pixman_region32_t *region = wyo_region_from_resource(region_resource);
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
	wyo_output_transform_coords(state->transform, width, height);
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

			pending->buffer = wyo_buffer_try_from_resource(buffer_resource);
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
		wyo_region_scale_xy(&surface_damage, &surface_damage,
			1.0 / scale_x, 1.0 / scale_y);
	}
	if (state->viewport.has_src) {
		// This is lossy: do a best-effort conversion
		pixman_region32_translate(&surface_damage,
			floor(state->viewport.src.x),
			floor(state->viewport.src.y));
	}

	wyo_region_scale(&surface_damage, &surface_damage, state->scale);

	int width, height;
	surface_state_transformed_buffer_size(state, &width, &height);
	wyo_region_transform(&surface_damage, &surface_damage,
		wyo_output_transform_invert(state->transform),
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
		wyo_buffer_unlock(state->buffer);
		state->buffer = NULL;
		if (next->buffer) {
			state->buffer = wyo_buffer_lock(next->buffer);
		}
		wyo_buffer_unlock(next->buffer);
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
			wyo_buffer_unlock(&surface->buffer->base);
		}
		surface->buffer = NULL;
		surface->opaque = false;
		return;
	}

	surface->opaque = wyo_buffer_is_opaque(surface->current.buffer);

	if (surface->buffer != NULL) {
		if (wyo_client_buffer_apply_damage(surface->buffer,
				surface->current.buffer, &surface->buffer_damage)) {
			wyo_buffer_unlock(surface->current.buffer);
			surface->current.buffer = NULL;
			return;
		}
	}

	if (surface->compositor->renderer == NULL) {
		return;
	}

	struct wlr_client_buffer *buffer = wyo_client_buffer_create(
			surface->current.buffer, surface->compositor->renderer);

	if (buffer == NULL) {
		fprintf(stderr, "Failed to upload buffer");
		return;
	}

	if (surface->buffer != NULL) {
		wyo_buffer_unlock(&surface->buffer->base);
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
	wyo_buffer_unlock(surface->current.buffer);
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
	wyo_buffer_unlock(state->buffer);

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
	wyo_addon_set_finish(&surface->addons);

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
		wyo_buffer_unlock(&surface->buffer->base);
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
	wyo_addon_set_init(&surface->addons);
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
	struct wyo_output_event_bind *evt = data;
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
		struct wyo_output *output) {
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
		struct wyo_output *output) {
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
	wyo_region_transform(damage, &surface->buffer_damage,
		surface->current.transform, surface->current.buffer_width,
		surface->current.buffer_height);
	wyo_region_scale(damage, damage, 1.0 / (float)surface->current.scale);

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
		wyo_region_scale_xy(damage, damage, scale_x, scale_y);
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
		wyo_fbox_transform(box, box,
			wyo_output_transform_invert(surface->current.transform),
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

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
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

/* Xwayland, ported in-tree from wlroots 0.20.2 (MIT). */
void unlink_display_sockets(int display);
int open_display_sockets(int socks[2]);
bool set_cloexec(int fd, bool cloexec) {
	int flags = fcntl(fd, F_GETFD);
	if (flags == -1) {
		fprintf(stderr, "fcntl failed");
		return false;
	}
	if (cloexec) {
		flags = flags | FD_CLOEXEC;
	} else {
		flags = flags & ~FD_CLOEXEC;
	}
	if (fcntl(fd, F_SETFD, flags) == -1) {
		fprintf(stderr, "fcntl failed");
		return false;
	}
	return true;
}
struct wyo_xwayland_shell_v1;
struct wyo_xwayland_shell_v1 *wyo_xwayland_shell_v1_create(struct wl_display *display, uint32_t version);
void wyo_xwayland_shell_v1_destroy(struct wyo_xwayland_shell_v1 *shell);
void wyo_xwayland_shell_v1_set_client(struct wyo_xwayland_shell_v1 *shell, struct wl_client *client);

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

static void handle_server_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xwayland *xwayland =
		wl_container_of(listener, xwayland, server_destroy);
	// Server is being destroyed so avoid destroying it once again.
	xwayland->server = NULL;
	wyo_xwayland_destroy(xwayland);
}

static void handle_server_start(struct wl_listener *listener, void *data) {
	struct wyo_xwayland *xwayland =
		wl_container_of(listener, xwayland, server_start);
	if (xwayland->shell_v1 != NULL) {
		wyo_xwayland_shell_v1_set_client(xwayland->shell_v1, xwayland->server->client);
	}
}

static void xwayland_mark_ready(struct wyo_xwayland *xwayland) {
	assert(xwayland->server->wm_fd[0] >= 0);
	xwayland->xwm = xwm_create(xwayland, xwayland->server->wm_fd[0]);
	// xwm_create takes ownership of wm_fd[0] under all circumstances
	xwayland->server->wm_fd[0] = -1;

	if (!xwayland->xwm) {
		return;
	}

	if (xwayland->seat) {
		xwm_set_seat(xwayland->xwm, xwayland->seat);
	}

	if (xwayland->cursor_buffer != NULL) {
		xwm_set_cursor(xwayland->xwm, xwayland->cursor_buffer,
			xwayland->cursor_hotspot.x, xwayland->cursor_hotspot.y);
	}

	wl_signal_emit_mutable(&xwayland->events.ready, NULL);
}

static void handle_server_ready(struct wl_listener *listener, void *data) {
	struct wyo_xwayland *xwayland =
		wl_container_of(listener, xwayland, server_ready);
	xwayland_mark_ready(xwayland);
}

static void handle_shell_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xwayland *xwayland =
		wl_container_of(listener, xwayland, shell_destroy);
	xwayland->shell_v1 = NULL;
	wl_list_remove(&xwayland->shell_destroy.link);
	// Will remove this list in handle_shell_destroy().
	// This ensures the link is always initialized and
	// avoids the need to keep check conditions in sync.
	wl_list_init(&xwayland->shell_destroy.link);
}

void wyo_xwayland_destroy(struct wyo_xwayland *xwayland) {
	if (!xwayland) {
		return;
	}

	wl_signal_emit_mutable(&xwayland->events.destroy, NULL);

	assert(wl_list_empty(&xwayland->events.destroy.listener_list));
	assert(wl_list_empty(&xwayland->events.new_surface.listener_list));
	assert(wl_list_empty(&xwayland->events.ready.listener_list));
	assert(wl_list_empty(&xwayland->events.remove_startup_info.listener_list));

	wl_list_remove(&xwayland->server_destroy.link);
	wl_list_remove(&xwayland->server_start.link);
	wl_list_remove(&xwayland->server_ready.link);
	wl_list_remove(&xwayland->shell_destroy.link);
	wyo_buffer_unlock(xwayland->cursor_buffer);

	wyo_xwayland_set_seat(xwayland, NULL);
	if (xwayland->own_server) {
		wyo_xwayland_server_destroy(xwayland->server);
	}
	xwayland->server = NULL;
	wyo_xwayland_shell_v1_destroy(xwayland->shell_v1);
	xwm_destroy(xwayland->xwm);
	free(xwayland);
}

struct wyo_xwayland *wyo_xwayland_create_with_server(struct wl_display *wl_display,
		struct wyo_compositor *compositor, struct wyo_xwayland_server *server) {
	struct wyo_xwayland *xwayland = calloc(1, sizeof(*xwayland));
	if (!xwayland) {
		return NULL;
	}

	xwayland->wl_display = wl_display;
	xwayland->compositor = compositor;

	wl_signal_init(&xwayland->events.destroy);
	wl_signal_init(&xwayland->events.new_surface);
	wl_signal_init(&xwayland->events.ready);
	wl_signal_init(&xwayland->events.remove_startup_info);

	xwayland->server = server;
	xwayland->display_name = xwayland->server->display_name;

	xwayland->server_destroy.notify = handle_server_destroy;
	wl_signal_add(&xwayland->server->events.destroy, &xwayland->server_destroy);

	xwayland->server_start.notify = handle_server_start;
	wl_signal_add(&xwayland->server->events.start, &xwayland->server_start);

	xwayland->server_ready.notify = handle_server_ready;
	wl_signal_add(&xwayland->server->events.ready, &xwayland->server_ready);

	wl_list_init(&xwayland->shell_destroy.link);

	if (server->ready) {
		xwayland_mark_ready(xwayland);
	}

	return xwayland;
}

struct wyo_xwayland *wyo_xwayland_create(struct wl_display *wl_display,
		struct wyo_compositor *compositor, bool lazy) {
	struct wyo_xwayland_shell_v1 *shell_v1 = wyo_xwayland_shell_v1_create(wl_display, 1);
	if (shell_v1 == NULL) {
		return NULL;
	}

	struct wyo_xwayland_server_options options = {
		.lazy = lazy,
		.enable_wm = true,
		.terminate_delay = lazy ? 10 : 0,
	};
	struct wyo_xwayland_server *server = wyo_xwayland_server_create(wl_display, &options);
	if (server == NULL) {
		goto error_shell_v1;
	}

	struct wyo_xwayland *xwayland = wyo_xwayland_create_with_server(wl_display, compositor, server);
	if (xwayland == NULL) {
		goto error_server;
	}

	xwayland->shell_v1 = shell_v1;
	xwayland->own_server = true;

	xwayland->shell_destroy.notify = handle_shell_destroy;
	wl_signal_add(&xwayland->shell_v1->events.destroy, &xwayland->shell_destroy);

	return xwayland;

error_server:
	wyo_xwayland_server_destroy(server);
error_shell_v1:
	wyo_xwayland_shell_v1_destroy(shell_v1);
	return NULL;
}

void wyo_xwayland_set_cursor(struct wyo_xwayland *xwayland,
		struct wlr_buffer *buffer, int32_t hotspot_x, int32_t hotspot_y) {
	if (xwayland->xwm != NULL) {
		xwm_set_cursor(xwayland->xwm, buffer, hotspot_x, hotspot_y);
		return;
	}

	wyo_buffer_unlock(xwayland->cursor_buffer);
	xwayland->cursor_buffer = wyo_buffer_lock(buffer);
	xwayland->cursor_hotspot.x = hotspot_x;
	xwayland->cursor_hotspot.y = hotspot_y;
}

static void xwayland_handle_seat_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_xwayland *xwayland =
		wl_container_of(listener, xwayland, seat_destroy);

	wyo_xwayland_set_seat(xwayland, NULL);
}

void wyo_xwayland_set_seat(struct wyo_xwayland *xwayland,
		struct wlr_seat *seat) {
	if (xwayland->seat) {
		wl_list_remove(&xwayland->seat_destroy.link);
	}

	xwayland->seat = seat;

	if (xwayland->xwm) {
		xwm_set_seat(xwayland->xwm, seat);
	}

	if (seat == NULL) {
		return;
	}

	xwayland->seat_destroy.notify = xwayland_handle_seat_destroy;
	wl_signal_add(&seat->events.destroy, &xwayland->seat_destroy);
}

static void safe_close(int fd) {
	if (fd >= 0) {
		close(fd);
	}
}

noreturn static void exec_xwayland(struct wyo_xwayland_server *server,
		int notify_fd) {
	if (!set_cloexec(server->x_fd[0], false) ||
			!set_cloexec(server->x_fd[1], false) ||
			!set_cloexec(server->wl_fd[1], false)) {
		fprintf(stderr, "Failed to unset CLOEXEC on FD");
		_exit(EXIT_FAILURE);
	}
	if (server->options.enable_wm && !set_cloexec(server->wm_fd[1], false)) {
		fprintf(stderr, "Failed to unset CLOEXEC on FD");
		_exit(EXIT_FAILURE);
	}

	char *argv[64] = {0};
	size_t i = 0;

	char listenfd0[16], listenfd1[16], displayfd[16];
	snprintf(listenfd0, sizeof(listenfd0), "%d", server->x_fd[0]);
	snprintf(listenfd1, sizeof(listenfd1), "%d", server->x_fd[1]);
	snprintf(displayfd, sizeof(displayfd), "%d", notify_fd);

	argv[i++] = "Xwayland";
	argv[i++] = server->display_name;
	argv[i++] = "-rootless";
	argv[i++] = "-core";

	argv[i++] = "-terminate";
#if HAVE_XWAYLAND_TERMINATE_DELAY
	char terminate_delay[16];
	if (server->options.terminate_delay > 0) {
		snprintf(terminate_delay, sizeof(terminate_delay), "%d",
			server->options.terminate_delay);
		argv[i++] = terminate_delay;
	}
#endif

#if HAVE_XWAYLAND_LISTENFD
	argv[i++] = "-listenfd";
	argv[i++] = listenfd0;
	argv[i++] = "-listenfd";
	argv[i++] = listenfd1;
#else
	argv[i++] = "-listen";
	argv[i++] = listenfd0;
	argv[i++] = "-listen";
	argv[i++] = listenfd1;
#endif
	argv[i++] = "-displayfd";
	argv[i++] = displayfd;

	char wmfd[16];
	if (server->options.enable_wm) {
		snprintf(wmfd, sizeof(wmfd), "%d", server->wm_fd[1]);
		argv[i++] = "-wm";
		argv[i++] = wmfd;
	}

#if HAVE_XWAYLAND_NO_TOUCH_POINTER_EMULATION
	if (server->options.no_touch_pointer_emulation) {
		argv[i++] = "-noTouchPointerEmulation";
	}
#else
	server->options.no_touch_pointer_emulation = false;
#endif

#if HAVE_XWAYLAND_FORCE_XRANDR_EMULATION
	if (server->options.force_xrandr_emulation) {
		argv[i++] = "-force-xrandr-emulation";
	}
#else
	server->options.force_xrandr_emulation = false;
#endif

	argv[i++] = NULL;

	assert(i <= sizeof(argv) / sizeof(argv[0]));

	char wayland_socket_str[16];
	snprintf(wayland_socket_str, sizeof(wayland_socket_str), "%d", server->wl_fd[1]);
	setenv("WAYLAND_SOCKET", wayland_socket_str, true);

	fprintf(stderr, "Starting Xwayland on :%d", server->display);

	// Closes stdout/stderr depending on log verbosity
	enum wlr_log_importance verbosity = wyo_log_get_verbosity();
	int devnull = open("/dev/null", O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
	if (devnull < 0) {
		fprintf(stderr, "XWayland: failed to open /dev/null");
		_exit(EXIT_FAILURE);
	}
	if (verbosity < WLR_INFO) {
		dup2(devnull, STDOUT_FILENO);
	}
	if (verbosity < WLR_ERROR) {
		dup2(devnull, STDERR_FILENO);
	}

	const char *xwayland_path = getenv("WYO_XWAYLAND");
	if (xwayland_path) {
		fprintf(stderr, "Using Xwayland binary '%s' due to WYO_XWAYLAND",
			xwayland_path);
	} else {
		xwayland_path = XWAYLAND_PATH;
	}

	// This returns if and only if the call fails
	execvp(xwayland_path, argv);

	fprintf(stderr, "failed to exec %s", xwayland_path);
	close(devnull);
	_exit(EXIT_FAILURE);
}

static void server_finish_process(struct wyo_xwayland_server *server) {
	if (!server || server->display == -1) {
		return;
	}

	if (server->x_fd_read_event[0]) {
		wl_event_source_remove(server->x_fd_read_event[0]);
		wl_event_source_remove(server->x_fd_read_event[1]);

		server->x_fd_read_event[0] = server->x_fd_read_event[1] = NULL;
	}

	if (server->client) {
		wl_list_remove(&server->client_destroy.link);
		wl_client_destroy(server->client);
	}
	if (server->pipe_source) {
		wl_event_source_remove(server->pipe_source);
	}

	safe_close(server->wl_fd[0]);
	safe_close(server->wl_fd[1]);
	safe_close(server->wm_fd[0]);
	safe_close(server->wm_fd[1]);
	memset(server, 0, offsetof(struct wyo_xwayland_server, display));
	server->wl_fd[0] = server->wl_fd[1] = -1;
	server->wm_fd[0] = server->wm_fd[1] = -1;

	/* We do not kill the Xwayland process, it dies to broken pipe
	 * after we close our side of the wm/wl fds. This is more reliable
	 * than trying to kill something that might no longer be Xwayland.
	 */
}

static void server_finish_display(struct wyo_xwayland_server *server) {
	if (!server) {
		return;
	}

	wl_list_remove(&server->display_destroy.link);
	wl_list_init(&server->display_destroy.link);

	if (server->display == -1) {
		return;
	}

	safe_close(server->x_fd[0]);
	safe_close(server->x_fd[1]);
	server->x_fd[0] = server->x_fd[1] = -1;

	unlink_display_sockets(server->display);
	server->display = -1;
	server->display_name[0] = '\0';
}

static bool server_start(struct wyo_xwayland_server *server);
static bool server_start_lazy(struct wyo_xwayland_server *server);

static void handle_client_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xwayland_server *server =
		wl_container_of(listener, server, client_destroy);

	if (server->pipe_source) {
		// Xwayland failed to start, let the readiness handler deal with it
		return;
	}

	// Don't call client destroy: it's being destroyed already
	server->client = NULL;
	wl_list_remove(&server->client_destroy.link);

	server_finish_process(server);

	if (time(NULL) - server->server_start > 5) {
		if (server->options.lazy) {
			fprintf(stderr, "Restarting Xwayland (lazy)");
			server_start_lazy(server);
		} else  {
			fprintf(stderr, "Restarting Xwayland");
			server_start(server);
		}
	}
}

static void hd_destroy_1(struct wl_listener *listener, void *data) {
	struct wyo_xwayland_server *server =
		wl_container_of(listener, server, display_destroy);

	// Don't call client destroy: the display is being destroyed, it's too late
	if (server->client) {
		server->client = NULL;
		wl_list_remove(&server->client_destroy.link);
	}

	wyo_xwayland_server_destroy(server);
}

static int xserver_handle_ready(int fd, uint32_t mask, void *data) {
	struct wyo_xwayland_server *server = data;

	if (mask & WL_EVENT_READABLE) {
		/* Xwayland writes to the pipe twice, so if we close it too early
		 * it's possible the second write will fail and Xwayland shuts down.
		 * Make sure we read until end of line marker to avoid this.
		 */
		char buf[64];
		ssize_t n = read(fd, buf, sizeof(buf));
		if (n < 0 && errno != EINTR) {
			/* Clear mask to signal start failure after reaping child */
			fprintf(stderr, "read from Xwayland display_fd failed");
			mask = 0;
		} else if (n <= 0 || buf[n-1] != '\n') {
			/* Returning 1 here means recheck and call us again if required. */
			return 1;
		}
	}

	while (waitpid(server->pid, NULL, 0) < 0) {
		if (errno == EINTR) {
			continue;
		}

		/* If some application has installed a SIGCHLD handler, they
		 * may race and waitpid() on our child, which will cause this
		 * waitpid() to fail. We have a signal from the
		 * notify pipe that things are ready, so this waitpid() is only
		 * to prevent zombies, which will have already been reaped by
		 * the application's SIGCHLD handler.
		 */
		if (errno == ECHILD) {
			break;
		}
		fprintf(stderr, "waitpid for Xwayland fork failed");
		goto error;
	}
	/* Xwayland will only write on the fd once it has finished its
	 * initial setup. Getting an event here without READABLE means
	 * the server end failed.
	 */
	if (!(mask & WL_EVENT_READABLE)) {
		assert(mask & WL_EVENT_HANGUP);
		fprintf(stderr, "Xwayland startup failed, not setting up xwm");
		goto error;
	}
	fprintf(stderr, "Xserver is ready");

	close(fd);
	wl_event_source_remove(server->pipe_source);
	server->pipe_source = NULL;
	server->ready = true;

	struct wyo_xwayland_server_ready_event event = {
		.server = server,
		.wm_fd = server->wm_fd[0],
	};
	wl_signal_emit_mutable(&server->events.ready, &event);

	/* We removed the source, so don't need recheck */
	return 0;

error:
	/* clean up */
	close(fd);
	server_finish_process(server);
	server_finish_display(server);
	return 0;
}

static bool server_start_display(struct wyo_xwayland_server *server,
		struct wl_display *wl_display) {
	server->display_destroy.notify = hd_destroy_1;
	wl_display_add_destroy_listener(wl_display, &server->display_destroy);

	server->display = open_display_sockets(server->x_fd);
	if (server->display < 0) {
		server_finish_display(server);
		return false;
	}

	snprintf(server->display_name, sizeof(server->display_name),
		":%d", server->display);
	return true;
}

static bool server_start(struct wyo_xwayland_server *server) {
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, server->wl_fd) != 0) {
		fprintf(stderr, "socketpair failed");
		server_finish_process(server);
		return false;
	}
	if (!set_cloexec(server->wl_fd[0], true) ||
			!set_cloexec(server->wl_fd[1], true)) {
		fprintf(stderr, "Failed to set O_CLOEXEC on socket");
		server_finish_process(server);
		return false;
	}
	if (server->options.enable_wm) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, server->wm_fd) != 0) {
			fprintf(stderr, "socketpair failed");
			server_finish_process(server);
			return false;
		}
		if (!set_cloexec(server->wm_fd[0], true) ||
				!set_cloexec(server->wm_fd[1], true)) {
			fprintf(stderr, "Failed to set O_CLOEXEC on socket");
			server_finish_process(server);
			return false;
		}
	}

	server->server_start = time(NULL);

	server->client = wl_client_create(server->wl_display, server->wl_fd[0]);
	if (!server->client) {
		fprintf(stderr, "wl_client_create failed");
		server_finish_process(server);
		return false;
	}

	server->wl_fd[0] = -1; /* not ours anymore */

	server->client_destroy.notify = handle_client_destroy;
	wl_client_add_destroy_listener(server->client, &server->client_destroy);

	int notify_fd[2];
	if (pipe(notify_fd) == -1) {
		fprintf(stderr, "pipe failed");
		server_finish_process(server);
		return false;
	}
	if (!set_cloexec(notify_fd[0], true)) {
		fprintf(stderr, "Failed to set CLOEXEC on FD");
		close(notify_fd[0]);
		close(notify_fd[1]);
		server_finish_process(server);
		return false;
	}

	struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);
	server->pipe_source = wl_event_loop_add_fd(loop, notify_fd[0],
		WL_EVENT_READABLE, xserver_handle_ready, server);

	wl_signal_emit_mutable(&server->events.start, NULL);

	server->pid = fork();
	if (server->pid < 0) {
		fprintf(stderr, "fork failed");
		close(notify_fd[0]);
		close(notify_fd[1]);
		server_finish_process(server);
		return false;
	} else if (server->pid == 0) {
		pid_t pid = fork();
		if (pid < 0) {
			fprintf(stderr, "second fork failed");
			_exit(EXIT_FAILURE);
		} else if (pid == 0) {
			exec_xwayland(server, notify_fd[1]);
		}

		_exit(EXIT_SUCCESS);
	}

	/* close child fds */
	/* remain managing x sockets for lazy start */
	close(notify_fd[1]);
	close(server->wl_fd[1]);
	safe_close(server->wm_fd[1]);
	server->wl_fd[1] = server->wm_fd[1] = -1;

	return true;
}

static int xwayland_socket_connected(int fd, uint32_t mask, void *data) {
	struct wyo_xwayland_server *server = data;

	wl_event_source_remove(server->x_fd_read_event[0]);
	wl_event_source_remove(server->x_fd_read_event[1]);
	server->x_fd_read_event[0] = server->x_fd_read_event[1] = NULL;

	server_start(server);

	return 0;
}

static bool server_start_lazy(struct wyo_xwayland_server *server) {
	struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);

	if (!(server->x_fd_read_event[0] = wl_event_loop_add_fd(loop, server->x_fd[0],
				WL_EVENT_READABLE, xwayland_socket_connected, server))) {
		return false;
	}

	if (!(server->x_fd_read_event[1] = wl_event_loop_add_fd(loop, server->x_fd[1],
				WL_EVENT_READABLE, xwayland_socket_connected, server))) {
		wl_event_source_remove(server->x_fd_read_event[0]);
		server->x_fd_read_event[0] = NULL;
		return false;
	}

	return true;
}

static void handle_idle(void *data) {
	struct wyo_xwayland_server *server = data;
	server->idle_source = NULL;
	server_start(server);
}

void wyo_xwayland_server_destroy(struct wyo_xwayland_server *server) {
	if (!server) {
		return;
	}

	if (server->idle_source != NULL) {
		wl_event_source_remove(server->idle_source);
	}
	server_finish_process(server);
	server_finish_display(server);

	wl_signal_emit_mutable(&server->events.destroy, NULL);

	assert(wl_list_empty(&server->events.start.listener_list));
	assert(wl_list_empty(&server->events.ready.listener_list));
	assert(wl_list_empty(&server->events.destroy.listener_list));

	free(server);
}

struct wyo_xwayland_server *wyo_xwayland_server_create(
		struct wl_display *wl_display,
		struct wyo_xwayland_server_options *options) {
	if (!getenv("WYO_XWAYLAND") && access(XWAYLAND_PATH, X_OK) != 0) {
		fprintf(stderr, "Cannot find Xwayland binary \"%s\"", XWAYLAND_PATH);
		return NULL;
	}

	struct wyo_xwayland_server *server = calloc(1, sizeof(*server));
	if (!server) {
		return NULL;
	}

	server->wl_display = wl_display;
	server->options = *options;

#if !HAVE_XWAYLAND_TERMINATE_DELAY
	server->options.terminate_delay = 0;
#endif

	server->x_fd[0] = server->x_fd[1] = -1;
	server->wl_fd[0] = server->wl_fd[1] = -1;
	server->wm_fd[0] = server->wm_fd[1] = -1;

	wl_signal_init(&server->events.start);
	wl_signal_init(&server->events.ready);
	wl_signal_init(&server->events.destroy);

	if (!server_start_display(server, wl_display)) {
		goto error_alloc;
	}

	if (server->options.lazy) {
		if (!server_start_lazy(server)) {
			goto error_display;
		}
	} else {
		struct wl_event_loop *loop = wl_display_get_event_loop(wl_display);
		server->idle_source = wl_event_loop_add_idle(loop, handle_idle, server);
		if (server->idle_source == NULL) {
			goto error_display;
		}
	}

	return server;

error_display:
	server_finish_display(server);
error_alloc:
	free(server);
	return NULL;
}

#undef _POSIX_C_SOURCE
#define _XOPEN_SOURCE 700 // for S_ISVTX
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <wlr/interfaces/wlr_buffer.h>
#include "linux-dmabuf-v1-protocol.h"
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>
#include <wlr/util/log.h>

void unlink_display_sockets(int display);
int open_display_sockets(int socks[2]);


static const char lock_fmt[] = "/tmp/.X%d-lock";
static const char socket_dir[] = "/tmp/.X11-unix";
static const char socket_fmt[] = "/tmp/.X11-unix/X%d";
#ifndef __linux__
static const char socket_fmt2[] = "/tmp/.X11-unix/X%d_";
#endif

static int open_socket(struct sockaddr_un *addr, size_t path_size) {
	int fd, rc;
	socklen_t size = offsetof(struct sockaddr_un, sun_path) + path_size + 1;

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		fprintf(stderr, "Failed to create socket %c%s",
			addr->sun_path[0] ? addr->sun_path[0] : '@',
			addr->sun_path + 1);
		return -1;
	}
	if (!set_cloexec(fd, true)) {
		close(fd);
		return -1;
	}

	if (addr->sun_path[0]) {
		unlink(addr->sun_path);
	}
	if (bind(fd, (struct sockaddr*)addr, size) < 0) {
		rc = errno;
		fprintf(stderr, "Failed to bind socket %c%s",
			addr->sun_path[0] ? addr->sun_path[0] : '@',
			addr->sun_path + 1);
		goto cleanup;
	}
	if (listen(fd, 1) < 0) {
		rc = errno;
		fprintf(stderr, "Failed to listen to socket %c%s",
			addr->sun_path[0] ? addr->sun_path[0] : '@',
			addr->sun_path + 1);
		goto cleanup;
	}

	return fd;

cleanup:
	close(fd);
	if (addr->sun_path[0]) {
		unlink(addr->sun_path);
	}
	errno = rc;
	return -1;
}

static bool check_socket_dir(void) {
	struct stat buf;

	if (lstat(socket_dir, &buf)) {
		fprintf(stderr, "Failed to stat %s", socket_dir);
		return false;
	}
	if (!(buf.st_mode & S_IFDIR)) {
		fprintf(stderr, "%s is not a directory", socket_dir);
		return false;
	}
	if (!((buf.st_uid == 0) || (buf.st_uid == getuid()))) {
		fprintf(stderr, "%s not owned by root or us", socket_dir);
		return false;
	}
	if (!(buf.st_mode & S_ISVTX)) {
		/* we can deal with no sticky bit... */
		if ((buf.st_mode & (S_IWGRP | S_IWOTH))) {
			/* but not if other users can mess with our sockets */
			fprintf(stderr, "sticky bit not set on %s", socket_dir);
			return false;
		}
	}
	return true;
}

static bool open_sockets(int socks[2], int display) {
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	size_t path_size;

	if (mkdir(socket_dir, 0755) == 0) {
		fprintf(stderr, "Created %s ourselves -- other users will "
			"be unable to create X11 UNIX sockets of their own",
			socket_dir);
	} else if (errno != EEXIST) {
		fprintf(stderr, "Unable to mkdir %s", socket_dir);
		return false;
	} else if (!check_socket_dir()) {
		return false;
	}

#ifdef __linux__
	addr.sun_path[0] = 0;
	path_size = snprintf(addr.sun_path + 1, sizeof(addr.sun_path) - 1, socket_fmt, display);
#else
	path_size = snprintf(addr.sun_path, sizeof(addr.sun_path), socket_fmt2, display);
#endif
	socks[0] = open_socket(&addr, path_size);
	if (socks[0] < 0) {
		return false;
	}

	path_size = snprintf(addr.sun_path, sizeof(addr.sun_path), socket_fmt, display);
	socks[1] = open_socket(&addr, path_size);
	if (socks[1] < 0) {
		close(socks[0]);
		socks[0] = -1;
		return false;
	}

	return true;
}

void unlink_display_sockets(int display) {
	char sun_path[64];

	snprintf(sun_path, sizeof(sun_path), socket_fmt, display);
	unlink(sun_path);

#ifndef __linux__
	snprintf(sun_path, sizeof(sun_path), socket_fmt2, display);
	unlink(sun_path);
#endif

	snprintf(sun_path, sizeof(sun_path), lock_fmt, display);
	unlink(sun_path);
}

int open_display_sockets(int socks[2]) {
	int lock_fd, display;
	char lock_name[64];

	for (display = 0; display <= 32; display++) {
		snprintf(lock_name, sizeof(lock_name), lock_fmt, display);
		if ((lock_fd = open(lock_name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0444)) >= 0) {
			if (!open_sockets(socks, display)) {
				unlink(lock_name);
				close(lock_fd);
				continue;
			}
			char pid[12];
			snprintf(pid, sizeof(pid), "%10d", getpid());
			if (write(lock_fd, pid, sizeof(pid) - 1) != sizeof(pid) - 1) {
				unlink(lock_name);
				close(lock_fd);
				continue;
			}
			close(lock_fd);
			break;
		}

		if ((lock_fd = open(lock_name, O_RDONLY | O_CLOEXEC)) < 0) {
			continue;
		}

		char pid[12] = { 0 }, *end_pid;
		ssize_t bytes = read(lock_fd, pid, sizeof(pid) - 1);
		close(lock_fd);

		if (bytes != sizeof(pid) - 1) {
			continue;
		}
		long int read_pid;
		read_pid = strtol(pid, &end_pid, 10);
		if (read_pid < 0 || read_pid > INT32_MAX || end_pid != pid + sizeof(pid) - 2) {
			continue;
		}
		errno = 0;
		if (kill((pid_t)read_pid, 0) != 0 && errno == ESRCH) {
			if (unlink(lock_name) != 0) {
				continue;
			}
			// retry
			display--;
			continue;
		}
	}

	if (display > 32) {
		fprintf(stderr, "No display available in the first 33");
		return -1;
	}

	return display;
}

#define SHELL_VERSION 1

static void destroy_resource(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct xwayland_shell_v1_interface shell_impl;
static const struct xwayland_surface_v1_interface xwl_surface_impl;

static void xwl_surface_destroy(struct wyo_xwayland_surface_v1 *xwl_surface) {
	wl_list_remove(&xwl_surface->link);
	wl_resource_set_user_data(xwl_surface->resource, NULL); // make inert
	free(xwl_surface);
}

/**
 * Get a struct wyo_xwayland_shell_v1 from a resource.
 */
static struct wyo_xwayland_shell_v1 *shell_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&xwayland_shell_v1_interface, &shell_impl));
	return wl_resource_get_user_data(resource);
}

/**
 * Get a struct wyo_xwayland_surface_v1 from a resource.
 *
 * Returns NULL if the Xwayland surface is inert.
 */
static struct wyo_xwayland_surface_v1 *xwl_surface_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&xwayland_surface_v1_interface, &xwl_surface_impl));
	return wl_resource_get_user_data(resource);
}

static void xwl_surface_role_commit(struct wyo_surface *surface) {
	struct wyo_xwayland_surface_v1 *xwl_surface = xwl_surface_from_resource(surface->role_resource);
	if (xwl_surface == NULL) {
		return;
	}

	if (xwl_surface->serial != 0 && !xwl_surface->added) {
		xwl_surface->added = true;
		wl_signal_emit_mutable(&xwl_surface->shell->events.new_surface,
			xwl_surface);
	}
}

static void xwl_surface_role_destroy(struct wyo_surface *surface) {
	struct wyo_xwayland_surface_v1 *xwl_surface = xwl_surface_from_resource(surface->role_resource);
	if (xwl_surface == NULL) {
		return;
	}

	xwl_surface_destroy(xwl_surface);
}

static const struct wyo_surface_role xwl_surface_role = {
	.name = "xwayland_surface_v1",
	.commit = xwl_surface_role_commit,
	.destroy = xwl_surface_role_destroy,
};

static void xwl_surface_handle_set_serial(struct wl_client *client,
		struct wl_resource *resource, uint32_t serial_lo, uint32_t serial_hi) {
	struct wyo_xwayland_surface_v1 *xwl_surface =
		xwl_surface_from_resource(resource);
	if (xwl_surface == NULL) {
		return;
	}

	if (xwl_surface->serial != 0) {
		wl_resource_post_error(resource,
			XWAYLAND_SURFACE_V1_ERROR_ALREADY_ASSOCIATED,
			"xwayland_surface_v1 is already associated with another X11 serial");
		return;
	}

	xwl_surface->serial = ((uint64_t)serial_hi << 32) | serial_lo;
}

static const struct xwayland_surface_v1_interface xwl_surface_impl = {
	.destroy = destroy_resource,
	.set_serial = xwl_surface_handle_set_serial,
};

static void shell_handle_get_xwayland_surface(struct wl_client *client,
		struct wl_resource *shell_resource, uint32_t id,
		struct wl_resource *surface_resource) {
	struct wyo_xwayland_shell_v1 *shell = shell_from_resource(shell_resource);
	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);

	struct wyo_xwayland_surface_v1 *xwl_surface = calloc(1, sizeof(*xwl_surface));
	if (xwl_surface == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	if (!wyo_surface_set_role(surface, &xwl_surface_role,
			shell_resource, XWAYLAND_SHELL_V1_ERROR_ROLE)) {
		free(xwl_surface);
		return;
	}

	xwl_surface->surface = surface;
	xwl_surface->shell = shell;

	uint32_t version = wl_resource_get_version(shell_resource);
	xwl_surface->resource = wl_resource_create(client,
		&xwayland_surface_v1_interface, version, id);
	if (xwl_surface->resource == NULL) {
		free(xwl_surface);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(xwl_surface->resource, &xwl_surface_impl,
		xwl_surface, NULL);

	wl_list_insert(&shell->surfaces, &xwl_surface->link);

	wyo_surface_set_role_object(surface, xwl_surface->resource);
}

static const struct xwayland_shell_v1_interface shell_impl = {
	.destroy = destroy_resource,
	.get_xwayland_surface = shell_handle_get_xwayland_surface,
};

static void shell_bind(struct wl_client *client, void *data, uint32_t version,
		uint32_t id) {
	struct wyo_xwayland_shell_v1 *shell = data;

	if (client != shell->client) {
		wl_client_post_implementation_error(client,
			"Permission denied to bind to %s", xwayland_shell_v1_interface.name);
		return;
	}

	struct wl_resource *resource = wl_resource_create(client,
		&xwayland_shell_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &shell_impl, shell, NULL);
}

static void hd_destroy_2(struct wl_listener *listener, void *data) {
	struct wyo_xwayland_shell_v1 *shell =
		wl_container_of(listener, shell, display_destroy);
	wyo_xwayland_shell_v1_destroy(shell);
}

struct wyo_xwayland_shell_v1 *wyo_xwayland_shell_v1_create(
		struct wl_display *display, uint32_t version) {
	assert(version <= SHELL_VERSION);

	struct wyo_xwayland_shell_v1 *shell = calloc(1, sizeof(*shell));
	if (shell == NULL) {
		return NULL;
	}

	shell->global = wl_global_create(display, &xwayland_shell_v1_interface,
		version, shell, shell_bind);
	if (shell->global == NULL) {
		free(shell);
		return NULL;
	}

	wl_list_init(&shell->surfaces);

	wl_signal_init(&shell->events.new_surface);
	wl_signal_init(&shell->events.destroy);

	shell->display_destroy.notify = hd_destroy_2;
	wl_display_add_destroy_listener(display, &shell->display_destroy);

	wl_list_init(&shell->client_destroy.link);

	return shell;
}

void wyo_xwayland_shell_v1_destroy(struct wyo_xwayland_shell_v1 *shell) {
	if (shell == NULL) {
		return;
	}

	wl_signal_emit_mutable(&shell->events.destroy, NULL);

	assert(wl_list_empty(&shell->events.new_surface.listener_list));
	assert(wl_list_empty(&shell->events.destroy.listener_list));

	struct wyo_xwayland_surface_v1 *xwl_surface, *tmp;
	wl_list_for_each_safe(xwl_surface, tmp, &shell->surfaces, link) {
		xwl_surface_destroy(xwl_surface);
	}

	wl_list_remove(&shell->display_destroy.link);
	wl_list_remove(&shell->client_destroy.link);
	wl_global_destroy(shell->global);
	free(shell);
}

static void shell_handle_client_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xwayland_shell_v1 *shell =
		wl_container_of(listener, shell, client_destroy);
	wyo_xwayland_shell_v1_set_client(shell, NULL);
}

void wyo_xwayland_shell_v1_set_client(struct wyo_xwayland_shell_v1 *shell,
		struct wl_client *client) {
	wl_list_remove(&shell->client_destroy.link);
	shell->client = client;
	if (client != NULL) {
		shell->client_destroy.notify = shell_handle_client_destroy;
		wl_client_add_destroy_listener(client, &shell->client_destroy);
	} else {
		wl_list_init(&shell->client_destroy.link);
	}
}

struct wyo_surface *wyo_xwayland_shell_v1_surface_from_serial(
		struct wyo_xwayland_shell_v1 *shell, uint64_t serial) {
	struct wyo_xwayland_surface_v1 *xwl_surface;
	wl_list_for_each(xwl_surface, &shell->surfaces, link) {
		if (xwl_surface->serial == serial) {
			return xwl_surface->surface;
		}
	}
	return NULL;
}

static const char *const atom_map[ATOM_LAST] = {
	[WL_SURFACE_ID] = "WL_SURFACE_ID",
	[WL_SURFACE_SERIAL] = "WL_SURFACE_SERIAL",
	[WM_DELETE_WINDOW] = "WM_DELETE_WINDOW",
	[WM_PROTOCOLS] = "WM_PROTOCOLS",
	[WM_HINTS] = "WM_HINTS",
	[WM_NORMAL_HINTS] = "WM_NORMAL_HINTS",
	[WM_SIZE_HINTS] = "WM_SIZE_HINTS",
	[WM_WINDOW_ROLE] = "WM_WINDOW_ROLE",
	[MOTIF_WM_HINTS] = "_MOTIF_WM_HINTS",
	[UTF8_STRING] = "UTF8_STRING",
	[WM_S0] = "WM_S0",
	[NET_SUPPORTED] = "_NET_SUPPORTED",
	[NET_WM_CM_S0] = "_NET_WM_CM_S0",
	[NET_WM_PID] = "_NET_WM_PID",
	[NET_WM_NAME] = "_NET_WM_NAME",
	[NET_WM_STATE] = "_NET_WM_STATE",
	[NET_WM_STRUT_PARTIAL] = "_NET_WM_STRUT_PARTIAL",
	[NET_WM_WINDOW_TYPE] = "_NET_WM_WINDOW_TYPE",
	[NET_WM_ICON] = "_NET_WM_ICON",
	[WM_TAKE_FOCUS] = "WM_TAKE_FOCUS",
	[WINDOW] = "WINDOW",
	[NET_ACTIVE_WINDOW] = "_NET_ACTIVE_WINDOW",
	[NET_CLOSE_WINDOW] = "_NET_CLOSE_WINDOW",
	[NET_WM_MOVERESIZE] = "_NET_WM_MOVERESIZE",
	[NET_SUPPORTING_WM_CHECK] = "_NET_SUPPORTING_WM_CHECK",
	[NET_WM_STATE_FOCUSED] = "_NET_WM_STATE_FOCUSED",
	[NET_WM_STATE_MODAL] = "_NET_WM_STATE_MODAL",
	[NET_WM_STATE_FULLSCREEN] = "_NET_WM_STATE_FULLSCREEN",
	[NET_WM_STATE_MAXIMIZED_VERT] = "_NET_WM_STATE_MAXIMIZED_VERT",
	[NET_WM_STATE_MAXIMIZED_HORZ] = "_NET_WM_STATE_MAXIMIZED_HORZ",
	[NET_WM_STATE_HIDDEN] = "_NET_WM_STATE_HIDDEN",
	[NET_WM_STATE_STICKY] = "_NET_WM_STATE_STICKY",
	[NET_WM_STATE_SHADED] = "_NET_WM_STATE_SHADED",
	[NET_WM_STATE_SKIP_TASKBAR] = "_NET_WM_STATE_SKIP_TASKBAR",
	[NET_WM_STATE_SKIP_PAGER] = "_NET_WM_STATE_SKIP_PAGER",
	[NET_WM_STATE_ABOVE] = "_NET_WM_STATE_ABOVE",
	[NET_WM_STATE_BELOW] = "_NET_WM_STATE_BELOW",
	[NET_WM_STATE_DEMANDS_ATTENTION] = "_NET_WM_STATE_DEMANDS_ATTENTION",
	[NET_WM_PING] = "_NET_WM_PING",
	[WM_CHANGE_STATE] = "WM_CHANGE_STATE",
	[WM_STATE] = "WM_STATE",
	[CLIPBOARD] = "CLIPBOARD",
	[PRIMARY] = "PRIMARY",
	[WL_SELECTION] = "_WL_SELECTION",
	[TARGETS] = "TARGETS",
	[CLIPBOARD_MANAGER] = "CLIPBOARD_MANAGER",
	[INCR] = "INCR",
	[TEXT] = "TEXT",
	[TIMESTAMP] = "TIMESTAMP",
	[DELETE] = "DELETE",
	[NET_STARTUP_ID] = "_NET_STARTUP_ID",
	[NET_STARTUP_INFO] = "_NET_STARTUP_INFO",
	[NET_STARTUP_INFO_BEGIN] = "_NET_STARTUP_INFO_BEGIN",
	[NET_WM_WINDOW_OPACITY] = "_NET_WM_WINDOW_OPACITY",
	[NET_WM_WINDOW_TYPE_NORMAL] = "_NET_WM_WINDOW_TYPE_NORMAL",
	[NET_WM_WINDOW_TYPE_UTILITY] = "_NET_WM_WINDOW_TYPE_UTILITY",
	[NET_WM_WINDOW_TYPE_TOOLTIP] = "_NET_WM_WINDOW_TYPE_TOOLTIP",
	[NET_WM_WINDOW_TYPE_DND] = "_NET_WM_WINDOW_TYPE_DND",
	[NET_WM_WINDOW_TYPE_DROPDOWN_MENU] = "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU",
	[NET_WM_WINDOW_TYPE_POPUP_MENU] = "_NET_WM_WINDOW_TYPE_POPUP_MENU",
	[NET_WM_WINDOW_TYPE_COMBO] = "_NET_WM_WINDOW_TYPE_COMBO",
	[NET_WM_WINDOW_TYPE_MENU] = "_NET_WM_WINDOW_TYPE_MENU",
	[NET_WM_WINDOW_TYPE_NOTIFICATION] = "_NET_WM_WINDOW_TYPE_NOTIFICATION",
	[NET_WM_WINDOW_TYPE_SPLASH] = "_NET_WM_WINDOW_TYPE_SPLASH",
	[NET_WM_WINDOW_TYPE_DESKTOP] = "_NET_WM_WINDOW_TYPE_DESKTOP",
	[NET_WM_WINDOW_TYPE_DOCK] = "_NET_WM_WINDOW_TYPE_DOCK",
	[NET_WM_WINDOW_TYPE_TOOLBAR] = "_NET_WM_WINDOW_TYPE_TOOLBAR",
	[NET_WM_WINDOW_TYPE_DIALOG] = "_NET_WM_WINDOW_TYPE_DIALOG",
	[DND_SELECTION] = "XdndSelection",
	[DND_AWARE] = "XdndAware",
	[DND_STATUS] = "XdndStatus",
	[DND_POSITION] = "XdndPosition",
	[DND_ENTER] = "XdndEnter",
	[DND_LEAVE] = "XdndLeave",
	[DND_DROP] = "XdndDrop",
	[DND_FINISHED] = "XdndFinished",
	[DND_PROXY] = "XdndProxy",
	[DND_TYPE_LIST] = "XdndTypeList",
	[DND_ACTION_MOVE] = "XdndActionMove",
	[DND_ACTION_COPY] = "XdndActionCopy",
	[DND_ACTION_ASK] = "XdndActionAsk",
	[DND_ACTION_PRIVATE] = "XdndActionPrivate",
	[NET_CLIENT_LIST] = "_NET_CLIENT_LIST",
	[NET_CLIENT_LIST_STACKING] = "_NET_CLIENT_LIST_STACKING",
	[NET_WORKAREA] = "_NET_WORKAREA",
};

#define STARTUP_INFO_REMOVE_PREFIX "remove: ID="
struct pending_startup_id {
	char *msg;
	size_t len;
	xcb_window_t window;
	struct wl_list link;
};

static const struct wlr_addon_interface surface_addon_impl;

struct wyo_xwayland_surface *wyo_xwayland_surface_try_from_surface(
		struct wyo_surface *surface) {
	struct wlr_addon *addon = wyo_addon_find(&surface->addons, NULL, &surface_addon_impl);
	if (addon == NULL) {
		return NULL;
	}
	struct wyo_xwayland_surface *xsurface = wl_container_of(addon, xsurface, surface_addon);
	return xsurface;
}

// TODO: replace this with hash table?
static struct wyo_xwayland_surface *lookup_surface(struct wyo_xwm *xwm,
		xcb_window_t window_id) {
	struct wyo_xwayland_surface *surface;
	wl_list_for_each(surface, &xwm->surfaces, link) {
		if (surface->window_id == window_id) {
			return surface;
		}
	}
	return NULL;
}

static int xwayland_surface_handle_ping_timeout(void *data) {
	struct wyo_xwayland_surface *surface = data;

	wl_signal_emit_mutable(&surface->events.ping_timeout, NULL);
	surface->pinging = false;
	return 1;
}

static void read_surface_client_id(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface,
		xcb_res_query_client_ids_cookie_t cookie) {
	xcb_res_query_client_ids_reply_t *reply = xcb_res_query_client_ids_reply(
		xwm->xcb_conn, cookie, NULL);
	if (reply == NULL) {
		return;
	}

	uint32_t *pid = NULL;
	xcb_res_client_id_value_iterator_t iter =
		xcb_res_query_client_ids_ids_iterator(reply);
	while (iter.rem > 0) {
		if (iter.data->spec.mask & XCB_RES_CLIENT_ID_MASK_LOCAL_CLIENT_PID &&
				xcb_res_client_id_value_value_length(iter.data) > 0) {
			pid = xcb_res_client_id_value_value(iter.data);
			break;
		}
		xcb_res_client_id_value_next(&iter);
	}
	if (pid == NULL) {
		free(reply);
		return;
	}
	xsurface->pid = *pid;
	free(reply);
}

static struct wyo_xwayland_surface *xwayland_surface_create(
		struct wyo_xwm *xwm, xcb_window_t window_id, int16_t x, int16_t y,
		uint16_t width, uint16_t height, bool override_redirect) {
	struct wyo_xwayland_surface *surface = calloc(1, sizeof(*surface));
	if (!surface) {
		fprintf(stderr, "Could not allocate wlr xwayland surface");
		return NULL;
	}

	xcb_get_geometry_cookie_t geometry_cookie =
		xcb_get_geometry(xwm->xcb_conn, window_id);

	xcb_res_query_client_ids_cookie_t client_id_cookie = { 0 };
	if (xwm->xres) {
		xcb_res_client_id_spec_t spec = {
			.client = window_id,
			.mask = XCB_RES_CLIENT_ID_MASK_LOCAL_CLIENT_PID
		};
		client_id_cookie = xcb_res_query_client_ids(xwm->xcb_conn, 1, &spec);
	}

	uint32_t values[1];
	values[0] =
		XCB_EVENT_MASK_FOCUS_CHANGE |
		XCB_EVENT_MASK_PROPERTY_CHANGE;
	xcb_change_window_attributes(xwm->xcb_conn, window_id,
		XCB_CW_EVENT_MASK, values);

	surface->xwm = xwm;
	surface->window_id = window_id;
	surface->x = x;
	surface->y = y;
	surface->width = width;
	surface->height = height;
	surface->override_redirect = override_redirect;
	surface->opacity = 1.0;
	wl_list_init(&surface->children);
	wl_list_init(&surface->stack_link);
	wl_list_init(&surface->parent_link);
	wl_list_init(&surface->unpaired_link);

	wl_signal_init(&surface->events.destroy);
	wl_signal_init(&surface->events.request_configure);
	wl_signal_init(&surface->events.request_move);
	wl_signal_init(&surface->events.request_resize);
	wl_signal_init(&surface->events.request_minimize);
	wl_signal_init(&surface->events.request_maximize);
	wl_signal_init(&surface->events.request_fullscreen);
	wl_signal_init(&surface->events.request_activate);
	wl_signal_init(&surface->events.request_close);
	wl_signal_init(&surface->events.request_sticky);
	wl_signal_init(&surface->events.request_shaded);
	wl_signal_init(&surface->events.request_skip_taskbar);
	wl_signal_init(&surface->events.request_skip_pager);
	wl_signal_init(&surface->events.request_above);
	wl_signal_init(&surface->events.request_below);
	wl_signal_init(&surface->events.request_demands_attention);
	wl_signal_init(&surface->events.associate);
	wl_signal_init(&surface->events.dissociate);
	wl_signal_init(&surface->events.set_class);
	wl_signal_init(&surface->events.set_role);
	wl_signal_init(&surface->events.set_title);
	wl_signal_init(&surface->events.set_parent);
	wl_signal_init(&surface->events.set_startup_id);
	wl_signal_init(&surface->events.set_window_type);
	wl_signal_init(&surface->events.set_hints);
	wl_signal_init(&surface->events.set_size_hints);
	wl_signal_init(&surface->events.set_decorations);
	wl_signal_init(&surface->events.set_strut_partial);
	wl_signal_init(&surface->events.set_override_redirect);
	wl_signal_init(&surface->events.set_geometry);
	wl_signal_init(&surface->events.set_opacity);
	wl_signal_init(&surface->events.set_icon);
	wl_signal_init(&surface->events.focus_in);
	wl_signal_init(&surface->events.grab_focus);
	wl_signal_init(&surface->events.map_request);
	wl_signal_init(&surface->events.ping_timeout);

	xcb_get_geometry_reply_t *geometry_reply =
		xcb_get_geometry_reply(xwm->xcb_conn, geometry_cookie, NULL);
	if (geometry_reply != NULL) {
		surface->has_alpha = geometry_reply->depth == 32;
	}
	free(geometry_reply);

	struct wl_display *display = xwm->xwayland->wl_display;
	struct wl_event_loop *loop = wl_display_get_event_loop(display);
	surface->ping_timer = wl_event_loop_add_timer(loop,
		xwayland_surface_handle_ping_timeout, surface);
	if (surface->ping_timer == NULL) {
		free(surface);
		fprintf(stderr, "Could not add timer to event loop");
		return NULL;
	}

	wl_list_insert(&xwm->surfaces, &surface->link);

	if (xwm->xres) {
		read_surface_client_id(xwm, surface, client_id_cookie);
	}

	wl_signal_emit_mutable(&xwm->xwayland->events.new_surface, surface);

	return surface;
}

static void xwm_set_net_active_window(struct wyo_xwm *xwm,
		xcb_window_t window) {
	xcb_change_property(xwm->xcb_conn, XCB_PROP_MODE_REPLACE,
			xwm->screen->root, xwm->atoms[NET_ACTIVE_WINDOW],
			xwm->atoms[WINDOW], 32, 1, &window);
}

/*
 * Wrapper for xcb_send_event, which ensures that the event data is 32 byte big.
 */
xcb_void_cookie_t xwm_send_event_with_size(xcb_connection_t *c,
		uint8_t propagate, xcb_window_t destination,
		uint32_t event_mask, const void *event, uint32_t length) {
	if (length == 32) {
		return xcb_send_event(c, propagate, destination, event_mask, event);
	} else if (length < 32) {
		char buf[32];
		memcpy(buf, event, length);
		memset(buf + length, 0, 32 - length);
		return xcb_send_event(c, propagate, destination, event_mask, buf);
	} else {
		assert(false && "Event too long");
	}
}

static void xwm_send_wm_message(struct wyo_xwayland_surface *surface,
		xcb_client_message_data_t *data, uint32_t event_mask) {
	struct wyo_xwm *xwm = surface->xwm;

	xcb_client_message_event_t event = {
		.response_type = XCB_CLIENT_MESSAGE,
		.format = 32,
		.sequence = 0,
		.window = surface->window_id,
		.type = xwm->atoms[WM_PROTOCOLS],
		.data = *data,
	};

	xwm_send_event_with_size(xwm->xcb_conn,
		0, // propagate
		surface->window_id,
		event_mask,
		&event,
		sizeof(event));
	xwm_schedule_flush(xwm);
}

static void xwm_set_net_client_list(struct wyo_xwm *xwm) {
	// FIXME: _NET_CLIENT_LIST is expected to be ordered by map time, but the
	// order of surfaces in `xwm->surfaces` is by creation time. The order of
	// windows _NET_CLIENT_LIST exposed by wlroots is wrong.

	size_t mapped_surfaces = 0;
	struct wyo_xwayland_surface *surface;
	wl_list_for_each(surface, &xwm->surfaces, link) {
		if (surface->surface != NULL && surface->surface->mapped) {
			mapped_surfaces++;
		}
	}

	xcb_window_t *windows = NULL;
	if (mapped_surfaces > 0) {
		windows = malloc(sizeof(*windows) * mapped_surfaces);
		if (!windows) {
			return;
		}

		size_t index = 0;
		wl_list_for_each(surface, &xwm->surfaces, link) {
			if (surface->surface != NULL && surface->surface->mapped) {
				windows[index++] = surface->window_id;
			}
		}
	}

	xcb_change_property(xwm->xcb_conn, XCB_PROP_MODE_REPLACE,
			xwm->screen->root, xwm->atoms[NET_CLIENT_LIST],
			XCB_ATOM_WINDOW, 32, mapped_surfaces, windows);
	free(windows);
}

static void xwm_set_net_client_list_stacking(struct wyo_xwm *xwm) {
	size_t num_surfaces = wl_list_length(&xwm->surfaces_in_stack_order);
	xcb_window_t *windows = malloc(sizeof(xcb_window_t) * num_surfaces);
	if (!windows) {
		return;
	}

	size_t i = 0;
	struct wyo_xwayland_surface *xsurface;
	wl_list_for_each(xsurface, &xwm->surfaces_in_stack_order, stack_link) {
		windows[i++] = xsurface->window_id;
	}

	xcb_change_property(xwm->xcb_conn, XCB_PROP_MODE_REPLACE, xwm->screen->root,
			xwm->atoms[NET_CLIENT_LIST_STACKING], XCB_ATOM_WINDOW, 32, num_surfaces,
			windows);
	free(windows);
}

static void xsurface_set_net_wm_state(struct wyo_xwayland_surface *xsurface);

// Gives input (keyboard) focus to a window.
// Normally followed by xwm_set_focused_window().
static void xwm_focus_window(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface) {

	// We handle cases where focus_surface == xsurface because we
	// want to be able to deny FocusIn events.
	if (!xsurface) {
		// XCB_POINTER_ROOT is described in xcb documentation but isn't
		// actually defined in the headers. It's distinct from XCB_NONE
		// (which disables keyboard input entirely and causes issues
		// with keyboard grabs for e.g. popups).
		xcb_set_input_focus_checked(xwm->xcb_conn,
			XCB_INPUT_FOCUS_POINTER_ROOT,
			1L /*XCB_POINTER_ROOT*/, XCB_CURRENT_TIME);
		return;
	}

	if (xsurface->override_redirect) {
		return;
	}

	xcb_client_message_data_t message_data = { 0 };
	message_data.data32[0] = xwm->atoms[WM_TAKE_FOCUS];
	message_data.data32[1] = XCB_TIME_CURRENT_TIME;

	if (xsurface->hints && !xsurface->hints->input) {
		// if the surface doesn't allow the focus request, we will send him
		// only the take focus event. It will get the focus by itself.
		xwm_send_wm_message(xsurface, &message_data, XCB_EVENT_MASK_NO_EVENT);
	} else {
		xwm_send_wm_message(xsurface, &message_data, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT);

		xcb_void_cookie_t cookie = xcb_set_input_focus(xwm->xcb_conn,
			XCB_INPUT_FOCUS_POINTER_ROOT, xsurface->window_id, XCB_CURRENT_TIME);
		xwm->last_focus_seq = cookie.sequence;
	}
}

// Updates _NET_ACTIVE_WINDOW and _NET_WM_STATE when focus changes.
static void xwm_set_focused_window(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface) {
	struct wyo_xwayland_surface *unfocus_surface = xwm->focus_surface;

	if (xsurface && xsurface->override_redirect) {
		return;
	}

	xwm->focus_surface = xsurface;
	// cancel any pending focus offer
	xwm->offered_focus = xsurface;

	if (xsurface == unfocus_surface) {
		return;
	}

	if (unfocus_surface) {
		xsurface_set_net_wm_state(unfocus_surface);
	}

	if (xsurface) {
		xsurface_set_net_wm_state(xsurface);
		xwm_set_net_active_window(xwm, xsurface->window_id);
	} else {
		xwm_set_net_active_window(xwm, xwm->no_focus_window);
	}
}

void wyo_xwayland_surface_offer_focus(struct wyo_xwayland_surface *xsurface) {
	if (!xsurface || xsurface->override_redirect) {
		return;
	}

	struct wyo_xwm *xwm = xsurface->xwm;
	if (!xwm_atoms_contains(xwm, xsurface->protocols,
			xsurface->protocols_len, WM_TAKE_FOCUS)) {
		return;
	}

	xwm->offered_focus = xsurface;

	xcb_client_message_data_t message_data = { 0 };
	message_data.data32[0] = xwm->atoms[WM_TAKE_FOCUS];
	message_data.data32[1] = XCB_TIME_CURRENT_TIME;
	xwm_send_wm_message(xsurface, &message_data, XCB_EVENT_MASK_NO_EVENT);

	xcb_flush(xwm->xcb_conn);
}

static void xwm_surface_activate(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface) {
	if (xsurface && xsurface->override_redirect) {
		return;
	}

	if (xsurface != xwm->focus_surface && xsurface != xwm->offered_focus) {
		xwm_focus_window(xwm, xsurface);
	}

	xwm_set_focused_window(xwm, xsurface);
	xwm_schedule_flush(xwm);
}

static void xsurface_set_net_wm_state(struct wyo_xwayland_surface *xsurface) {
	struct wyo_xwm *xwm = xsurface->xwm;

	// EWMH says _NET_WM_STATE should be unset if the window is withdrawn
	if (xsurface->withdrawn) {
		xcb_delete_property(xwm->xcb_conn,
			xsurface->window_id,
			xwm->atoms[NET_WM_STATE]);
		return;
	}

	uint32_t property[13];
	size_t i = 0;
	if (xsurface->modal) {
		property[i++] = xwm->atoms[NET_WM_STATE_MODAL];
	}
	if (xsurface->fullscreen) {
		property[i++] = xwm->atoms[NET_WM_STATE_FULLSCREEN];
	}
	if (xsurface->maximized_vert) {
		property[i++] = xwm->atoms[NET_WM_STATE_MAXIMIZED_VERT];
	}
	if (xsurface->maximized_horz) {
		property[i++] = xwm->atoms[NET_WM_STATE_MAXIMIZED_HORZ];
	}
	if (xsurface->minimized) {
		property[i++] = xwm->atoms[NET_WM_STATE_HIDDEN];
	}
	if (xsurface->sticky) {
		property[i++] = xwm->atoms[NET_WM_STATE_STICKY];
	}
	if (xsurface->shaded) {
		property[i++] = xwm->atoms[NET_WM_STATE_SHADED];
	}
	if (xsurface->skip_taskbar) {
		property[i++] = xwm->atoms[NET_WM_STATE_SKIP_TASKBAR];
	}
	if (xsurface->skip_pager) {
		property[i++] = xwm->atoms[NET_WM_STATE_SKIP_PAGER];
	}
	if (xsurface->above) {
		property[i++] = xwm->atoms[NET_WM_STATE_ABOVE];
	}
	if (xsurface->below) {
		property[i++] = xwm->atoms[NET_WM_STATE_BELOW];
	}
	if (xsurface->demands_attention) {
		property[i++] = xwm->atoms[NET_WM_STATE_DEMANDS_ATTENTION];
	}
	if (xsurface == xwm->focus_surface) {
		property[i++] = xwm->atoms[NET_WM_STATE_FOCUSED];
	}
	assert(i <= sizeof(property) / sizeof(property[0]));

	xcb_change_property(xwm->xcb_conn,
		XCB_PROP_MODE_REPLACE,
		xsurface->window_id,
		xwm->atoms[NET_WM_STATE],
		XCB_ATOM_ATOM,
		32, // format
		i, property);
}

static void xwayland_surface_dissociate(struct wyo_xwayland_surface *xsurface) {
	if (xsurface->surface != NULL) {
		wyo_surface_unmap(xsurface->surface);
		wl_signal_emit_mutable(&xsurface->events.dissociate, NULL);

		wl_list_remove(&xsurface->surface_commit.link);
		wl_list_remove(&xsurface->surface_map.link);
		wl_list_remove(&xsurface->surface_unmap.link);
		wyo_addon_finish(&xsurface->surface_addon);
		xsurface->surface = NULL;
	}

	// Make sure we're not on the unpaired surface list or we
	// could be assigned a surface during surface creation that
	// was mapped before this unmap request.
	wl_list_remove(&xsurface->unpaired_link);
	wl_list_init(&xsurface->unpaired_link);
	xsurface->surface_id = 0;
	xsurface->serial = 0;

	wl_list_remove(&xsurface->stack_link);
	wl_list_init(&xsurface->stack_link);
	xwm_set_net_client_list_stacking(xsurface->xwm);
}

static void xwayland_surface_destroy(struct wyo_xwayland_surface *xsurface) {
	xwayland_surface_dissociate(xsurface);

	wl_signal_emit_mutable(&xsurface->events.destroy, NULL);

	assert(wl_list_empty(&xsurface->events.destroy.listener_list));
	assert(wl_list_empty(&xsurface->events.request_configure.listener_list));
	assert(wl_list_empty(&xsurface->events.request_move.listener_list));
	assert(wl_list_empty(&xsurface->events.request_resize.listener_list));
	assert(wl_list_empty(&xsurface->events.request_minimize.listener_list));
	assert(wl_list_empty(&xsurface->events.request_maximize.listener_list));
	assert(wl_list_empty(&xsurface->events.request_fullscreen.listener_list));
	assert(wl_list_empty(&xsurface->events.request_activate.listener_list));
	assert(wl_list_empty(&xsurface->events.request_close.listener_list));
	assert(wl_list_empty(&xsurface->events.request_sticky.listener_list));
	assert(wl_list_empty(&xsurface->events.request_shaded.listener_list));
	assert(wl_list_empty(&xsurface->events.request_skip_taskbar.listener_list));
	assert(wl_list_empty(&xsurface->events.request_skip_pager.listener_list));
	assert(wl_list_empty(&xsurface->events.request_above.listener_list));
	assert(wl_list_empty(&xsurface->events.request_below.listener_list));
	assert(wl_list_empty(&xsurface->events.request_demands_attention.listener_list));
	assert(wl_list_empty(&xsurface->events.associate.listener_list));
	assert(wl_list_empty(&xsurface->events.dissociate.listener_list));
	assert(wl_list_empty(&xsurface->events.set_class.listener_list));
	assert(wl_list_empty(&xsurface->events.set_role.listener_list));
	assert(wl_list_empty(&xsurface->events.set_title.listener_list));
	assert(wl_list_empty(&xsurface->events.set_parent.listener_list));
	assert(wl_list_empty(&xsurface->events.set_startup_id.listener_list));
	assert(wl_list_empty(&xsurface->events.set_window_type.listener_list));
	assert(wl_list_empty(&xsurface->events.set_hints.listener_list));
	assert(wl_list_empty(&xsurface->events.set_size_hints.listener_list));
	assert(wl_list_empty(&xsurface->events.set_decorations.listener_list));
	assert(wl_list_empty(&xsurface->events.set_strut_partial.listener_list));
	assert(wl_list_empty(&xsurface->events.set_override_redirect.listener_list));
	assert(wl_list_empty(&xsurface->events.set_geometry.listener_list));
	assert(wl_list_empty(&xsurface->events.set_opacity.listener_list));
	assert(wl_list_empty(&xsurface->events.set_icon.listener_list));
	assert(wl_list_empty(&xsurface->events.focus_in.listener_list));
	assert(wl_list_empty(&xsurface->events.grab_focus.listener_list));
	assert(wl_list_empty(&xsurface->events.map_request.listener_list));
	assert(wl_list_empty(&xsurface->events.ping_timeout.listener_list));

	if (xsurface == xsurface->xwm->focus_surface) {
		xwm_surface_activate(xsurface->xwm, NULL);
	}
	if (xsurface == xsurface->xwm->offered_focus) {
		xsurface->xwm->offered_focus = NULL;
	}

	wl_list_remove(&xsurface->link);
	wl_list_remove(&xsurface->parent_link);

	struct wyo_xwayland_surface *child, *next;
	wl_list_for_each_safe(child, next, &xsurface->children, parent_link) {
		wl_list_remove(&child->parent_link);
		wl_list_init(&child->parent_link);
		child->parent = NULL;
		wl_signal_emit_mutable(&child->events.set_parent, NULL);
	}

	wl_list_remove(&xsurface->unpaired_link);

	wl_event_source_remove(xsurface->ping_timer);

	free(xsurface->wm_name);
	free(xsurface->net_wm_name);
	free(xsurface->class);
	free(xsurface->instance);
	free(xsurface->role);
	free(xsurface->window_type);
	free(xsurface->protocols);
	free(xsurface->startup_id);
	free(xsurface->hints);
	free(xsurface->size_hints);
	free(xsurface->strut_partial);
	free(xsurface);
}

static void read_surface_class(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *surface, xcb_get_property_reply_t *reply) {
	if (reply->type != XCB_ATOM_STRING && reply->type != xwm->atoms[UTF8_STRING] &&
			reply->type != XCB_ATOM_NONE) {
		fprintf(stderr, "Invalid WM_CLASS property type");
		return;
	}

	size_t len = xcb_get_property_value_length(reply);
	const char *class = xcb_get_property_value(reply);

	// Unpack two sequentially stored strings: instance, class
	size_t instance_len = strnlen(class, len);
	free(surface->instance);
	if (len > 0 && instance_len < len) {
		surface->instance = strndup(class, instance_len);
		class += instance_len + 1;
		len -= instance_len + 1;
	} else {
		surface->instance = NULL;
	}
	free(surface->class);
	if (len > 0) {
		surface->class = strndup(class, len);
	} else {
		surface->class = NULL;
	}

	wl_signal_emit_mutable(&surface->events.set_class, NULL);
}

static void read_surface_startup_id(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface,
		xcb_get_property_reply_t *reply) {
	if (reply->type != XCB_ATOM_STRING && reply->type != xwm->atoms[UTF8_STRING] &&
			reply->type != XCB_ATOM_NONE) {
		fprintf(stderr, "Invalid NET_STARTUP_ID property type");
		return;
	}

	size_t len = xcb_get_property_value_length(reply);
	const char *startup_id = xcb_get_property_value(reply);

	free(xsurface->startup_id);
	if (len > 0) {
		xsurface->startup_id = strndup(startup_id, len);
	} else {
		xsurface->startup_id = NULL;
	}

	fprintf(stderr, "XCB_ATOM_NET_STARTUP_ID: %s",
		xsurface->startup_id ? xsurface->startup_id: "(null)");
	wl_signal_emit_mutable(&xsurface->events.set_startup_id, NULL);
}

static void read_surface_opacity(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface,
		xcb_get_property_reply_t *reply) {
	if (reply->type == XCB_ATOM_NONE) {
		xsurface->opacity = 1.0;
		wl_signal_emit_mutable(&xsurface->events.set_opacity, NULL);
		return;
	}

	if (reply->type != XCB_ATOM_CARDINAL || reply->format != 32 ||
			xcb_get_property_value_length(reply) != sizeof(uint32_t)) {
		fprintf(stderr, "Invalid NET_WINDOW_OPACITY property type");
		return;
	}

	const uint32_t *val = xcb_get_property_value(reply);
	xsurface->opacity = (double)*val / UINT32_MAX;
	wl_signal_emit_mutable(&xsurface->events.set_opacity, NULL);
}

static void read_surface_role(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface,
		xcb_get_property_reply_t *reply) {
	if (reply->type != XCB_ATOM_STRING && reply->type != xwm->atoms[UTF8_STRING] &&
			reply->type != XCB_ATOM_NONE) {
		fprintf(stderr, "Invalid WM_WINDOW_ROLE property type");
		return;
	}

	size_t len = xcb_get_property_value_length(reply);
	const char *role = xcb_get_property_value(reply);

	free(xsurface->role);
	if (len > 0) {
		xsurface->role = strndup(role, len);
	} else {
		xsurface->role = NULL;
	}

	wl_signal_emit_mutable(&xsurface->events.set_role, NULL);
}

static void read_surface_title(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface, xcb_atom_t property,
		xcb_get_property_reply_t *reply) {
	if (reply->type != XCB_ATOM_STRING && reply->type != xwm->atoms[UTF8_STRING] &&
			reply->type != XCB_ATOM_NONE) {
		fprintf(stderr, "Invalid WM_NAME/NET_WM_NAME property type");
		return;
	}

	size_t len = xcb_get_property_value_length(reply);
	const char *title_buffer = xcb_get_property_value(reply);
	char *title = NULL;
	if (len > 0) {
		title = strndup(title_buffer, len);
	}

	if (property == XCB_ATOM_WM_NAME) {
		free(xsurface->wm_name);
		xsurface->wm_name = title;
	} else if (property == xwm->atoms[NET_WM_NAME]) {
		free(xsurface->net_wm_name);
		xsurface->net_wm_name = title;
	} else {
		abort(); // unreachable
	}

	// Prefer _NET_WM_NAME over WM_NAME if available
	if (xsurface->net_wm_name != NULL) {
		xsurface->title = xsurface->net_wm_name;
	} else if (xsurface->wm_name != NULL) {
		xsurface->title = xsurface->wm_name;
	} else {
		xsurface->title = NULL;
	}

	wl_signal_emit_mutable(&xsurface->events.set_title, NULL);
}

static bool has_parent(struct wyo_xwayland_surface *parent,
		struct wyo_xwayland_surface *child) {
	while (parent) {
		if (child == parent) {
			return true;
		}

		parent = parent->parent;
	}

	return false;
}

static void read_surface_parent(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface,
		xcb_get_property_reply_t *reply) {
	if (reply->type != XCB_ATOM_WINDOW && reply->type != XCB_ATOM_NONE) {
		fprintf(stderr, "Invalid WM_TRANSIENT_FOR property type");
		return;
	}

	struct wyo_xwayland_surface *found_parent = NULL;
	if (reply->type != XCB_ATOM_NONE) {
		if (xcb_get_property_value_length(reply) != sizeof(xcb_window_t)) {
			fprintf(stderr, "Invalid WM_TRANSIENT_FOR property length");
			return;
		}
		const xcb_window_t *xid = xcb_get_property_value(reply);
		found_parent = lookup_surface(xwm, *xid);
		if (!has_parent(found_parent, xsurface)) {
			xsurface->parent = found_parent;
		} else {
			fprintf(stderr, "%p with %p would create a loop", xsurface,
						found_parent);
		}
	} else {
		xsurface->parent = NULL;
	}

	wl_list_remove(&xsurface->parent_link);
	if (xsurface->parent != NULL) {
		wl_list_insert(&xsurface->parent->children, &xsurface->parent_link);
	} else {
		wl_list_init(&xsurface->parent_link);
	}

	wl_signal_emit_mutable(&xsurface->events.set_parent, NULL);
}

static void read_surface_window_type(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface,
		xcb_get_property_reply_t *reply) {
	if (reply->type != XCB_ATOM_ATOM && reply->type != XCB_ATOM_NONE) {
		fprintf(stderr, "Invalid NET_WM_WINDOW_TYPE property type");
		return;
	}

	const xcb_atom_t *atoms = xcb_get_property_value(reply);
	size_t atoms_len = xcb_get_property_value_length(reply) / sizeof(atoms[0]);
	size_t atoms_size = sizeof(atoms[0]) * atoms_len;

	free(xsurface->window_type);
	if (atoms_len > 0) {
		xsurface->window_type = malloc(atoms_size);
		if (xsurface->window_type == NULL) {
			return;
		}
		memcpy(xsurface->window_type, atoms, atoms_size);
	} else {
		xsurface->window_type = NULL;
	}
	xsurface->window_type_len = atoms_len;

	wl_signal_emit_mutable(&xsurface->events.set_window_type, NULL);
}

static void read_surface_protocols(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface,
		xcb_get_property_reply_t *reply) {
	if (reply->type != XCB_ATOM_ATOM && reply->type != XCB_ATOM_NONE) {
		fprintf(stderr, "Invalid WM_PROTOCOLS property type");
		return;
	}

	const xcb_atom_t *atoms = xcb_get_property_value(reply);
	size_t atoms_len = xcb_get_property_value_length(reply) / sizeof(atoms[0]);
	size_t atoms_size = sizeof(atoms[0]) * atoms_len;

	free(xsurface->protocols);
	if (atoms_len > 0) {
		xsurface->protocols = malloc(atoms_size);
		if (xsurface->protocols == NULL) {
			return;
		}
		memcpy(xsurface->protocols, atoms, atoms_size);
	} else {
		xsurface->protocols = NULL;
	}
	xsurface->protocols_len = atoms_len;
}

static void read_surface_hints(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface,
		xcb_get_property_reply_t *reply) {
	// According to the docs, reply->type == xwm->atoms[WM_HINTS]
	// In practice, reply->type == XCB_ATOM_ATOM
	if (reply->type != xwm->atoms[WM_HINTS] && reply->type != XCB_ATOM_ATOM &&
			reply->type != XCB_ATOM_NONE) {
		fprintf(stderr, "Invalid WM_HINTS property type");
		return;
	}

	free(xsurface->hints);
	if (xcb_get_property_value_length(reply) > 0) {
		xsurface->hints = calloc(1, sizeof(*xsurface->hints));
		if (xsurface->hints == NULL) {
			return;
		}
		xcb_icccm_get_wm_hints_from_reply(xsurface->hints, reply);

		if (!(xsurface->hints->flags & XCB_ICCCM_WM_HINT_INPUT)) {
			// The client didn't specify whether it wants input.
			// Assume it does.
			xsurface->hints->input = true;
		}
	} else {
		xsurface->hints = NULL;
	}

	wl_signal_emit_mutable(&xsurface->events.set_hints, NULL);
}

static void read_surface_normal_hints(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface,
		xcb_get_property_reply_t *reply) {
	if (reply->type != xwm->atoms[WM_SIZE_HINTS] && reply->type != XCB_ATOM_NONE) {
		fprintf(stderr, "Invalid WM_NORMAL_HINTS property type");
		return;
	}

	free(xsurface->size_hints);
	xsurface->size_hints = NULL;

	if (xcb_get_property_value_length(reply) == 0) {
		return;
	}

	xsurface->size_hints = calloc(1, sizeof(*xsurface->size_hints));
	if (xsurface->size_hints == NULL) {
		return;
	}
	xcb_icccm_get_wm_size_hints_from_reply(xsurface->size_hints, reply);

	int32_t flags = xsurface->size_hints->flags;
	bool has_min_size_hints = (flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE) != 0;
	bool has_base_size_hints = (flags & XCB_ICCCM_SIZE_HINT_BASE_SIZE) != 0;
	/* ICCCM says that if absent, min size is equal to base size and vice versa */
	if (!has_min_size_hints && !has_base_size_hints) {
		xsurface->size_hints->min_width = -1;
		xsurface->size_hints->min_height = -1;
		xsurface->size_hints->base_width = -1;
		xsurface->size_hints->base_height = -1;
	} else if (!has_base_size_hints) {
		xsurface->size_hints->base_width = xsurface->size_hints->min_width;
		xsurface->size_hints->base_height = xsurface->size_hints->min_height;
	} else if (!has_min_size_hints) {
		xsurface->size_hints->min_width = xsurface->size_hints->base_width;
		xsurface->size_hints->min_height = xsurface->size_hints->base_height;
	}

	if ((flags & XCB_ICCCM_SIZE_HINT_P_MAX_SIZE) == 0) {
		xsurface->size_hints->max_width = -1;
		xsurface->size_hints->max_height = -1;
	}

	wl_signal_emit_mutable(&xsurface->events.set_size_hints, NULL);
}

#define MWM_HINTS_FLAGS_FIELD 0
#define MWM_HINTS_DECORATIONS_FIELD 2

#define MWM_HINTS_DECORATIONS (1 << 1)

#define MWM_DECOR_ALL (1 << 0)
#define MWM_DECOR_BORDER (1 << 1)
#define MWM_DECOR_TITLE (1 << 3)

static void read_surface_motif_hints(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface,
		xcb_get_property_reply_t *reply) {
	if (xcb_get_property_value_length(reply) == 0) {
		xsurface->decorations = 0;
		wl_signal_emit_mutable(&xsurface->events.set_decorations, NULL);
		return;
	}

	const uint32_t *motif_hints = xcb_get_property_value(reply);
	int motif_hints_len = xcb_get_property_value_length(reply) / sizeof(motif_hints[0]);
	if (motif_hints_len < 5) {
		fprintf(stderr, "Invalid MOTIF_WM_HINTS property type");
		return;
	}

	if (motif_hints[MWM_HINTS_FLAGS_FIELD] & MWM_HINTS_DECORATIONS) {
		xsurface->decorations = WYO_XWAYLAND_SURFACE_DECORATIONS_ALL;
		uint32_t decorations = motif_hints[MWM_HINTS_DECORATIONS_FIELD];
		if ((decorations & MWM_DECOR_ALL) == 0) {
			if ((decorations & MWM_DECOR_BORDER) == 0) {
				xsurface->decorations |=
					WYO_XWAYLAND_SURFACE_DECORATIONS_NO_BORDER;
			}
			if ((decorations & MWM_DECOR_TITLE) == 0) {
				xsurface->decorations |=
					WYO_XWAYLAND_SURFACE_DECORATIONS_NO_TITLE;
			}
		}
		wl_signal_emit_mutable(&xsurface->events.set_decorations, NULL);
	}
}

static void read_surface_strut_partial(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface,
		xcb_get_property_reply_t *reply) {
	free(xsurface->strut_partial);
	xsurface->strut_partial = NULL;

	if (reply->type == XCB_ATOM_NONE) {
		wl_signal_emit_mutable(&xsurface->events.set_strut_partial, NULL);
		return;
	}

	if (reply->type != XCB_ATOM_CARDINAL || reply->format != 32 ||
			xcb_get_property_value_length(reply) !=
			sizeof(xcb_ewmh_wm_strut_partial_t)) {
		fprintf(stderr, "Invalid NET_WM_STRUT_PARTIAL property type");
		return;
	}

	xsurface->strut_partial = calloc(1, sizeof(*xsurface->strut_partial));
	if (xsurface->strut_partial == NULL) {
		return;
	}
	xcb_ewmh_get_wm_strut_partial_from_reply(xsurface->strut_partial, reply);
	wl_signal_emit_mutable(&xsurface->events.set_strut_partial, NULL);
}

static void read_surface_net_wm_state(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface,
		xcb_get_property_reply_t *reply) {
	xsurface->fullscreen = 0;
	const xcb_atom_t *atoms = xcb_get_property_value(reply);
	uint32_t atoms_len = xcb_get_property_value_length(reply) / sizeof(atoms[0]);
	for (uint32_t i = 0; i < atoms_len; i++) {
		if (atoms[i] == xwm->atoms[NET_WM_STATE_MODAL]) {
			xsurface->modal = true;
		} else if (atoms[i] == xwm->atoms[NET_WM_STATE_FULLSCREEN]) {
			xsurface->fullscreen = true;
		} else if (atoms[i] == xwm->atoms[NET_WM_STATE_MAXIMIZED_VERT]) {
			xsurface->maximized_vert = true;
		} else if (atoms[i] == xwm->atoms[NET_WM_STATE_MAXIMIZED_HORZ]) {
			xsurface->maximized_horz = true;
		} else if (atoms[i] == xwm->atoms[NET_WM_STATE_HIDDEN]) {
			xsurface->minimized = true;
		} else if (atoms[i] == xwm->atoms[NET_WM_STATE_STICKY]) {
			xsurface->sticky = true;
		} else if (atoms[i] == xwm->atoms[NET_WM_STATE_SHADED]) {
			xsurface->shaded = true;
		} else if (atoms[i] == xwm->atoms[NET_WM_STATE_SKIP_TASKBAR]) {
			xsurface->skip_taskbar = true;
		} else if (atoms[i] == xwm->atoms[NET_WM_STATE_SKIP_PAGER]) {
			xsurface->skip_pager = true;
		} else if (atoms[i] == xwm->atoms[NET_WM_STATE_ABOVE]) {
			xsurface->above = true;
		} else if (atoms[i] == xwm->atoms[NET_WM_STATE_BELOW]) {
			xsurface->below = true;
		} else if (atoms[i] == xwm->atoms[NET_WM_STATE_DEMANDS_ATTENTION]) {
			xsurface->demands_attention = true;
		}
	}
}

char *xwm_get_atom_name(struct wyo_xwm *xwm, xcb_atom_t atom) {
	xcb_get_atom_name_cookie_t name_cookie =
		xcb_get_atom_name(xwm->xcb_conn, atom);
	xcb_get_atom_name_reply_t *name_reply =
		xcb_get_atom_name_reply(xwm->xcb_conn, name_cookie, NULL);
	if (name_reply == NULL) {
		return NULL;
	}
	size_t len = xcb_get_atom_name_name_length(name_reply);
	char *buf = xcb_get_atom_name_name(name_reply); // not a C string
	char *name = strndup(buf, len);
	free(name_reply);
	return name;
}

static void read_surface_property(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface, xcb_atom_t property,
		xcb_get_property_reply_t *reply) {
	if (property == XCB_ATOM_WM_CLASS) {
		read_surface_class(xwm, xsurface, reply);
	} else if (property == XCB_ATOM_WM_NAME ||
			property == xwm->atoms[NET_WM_NAME]) {
		read_surface_title(xwm, xsurface, property, reply);
	} else if (property == XCB_ATOM_WM_TRANSIENT_FOR) {
		read_surface_parent(xwm, xsurface, reply);
	} else if (property == xwm->atoms[NET_WM_PID]) {
		// intentionally ignored
	} else if (property == xwm->atoms[NET_WM_WINDOW_TYPE]) {
		read_surface_window_type(xwm, xsurface, reply);
	} else if (property == xwm->atoms[NET_WM_ICON]) {
		wl_signal_emit_mutable(&xsurface->events.set_icon, NULL);
	} else if (property == xwm->atoms[WM_PROTOCOLS]) {
		read_surface_protocols(xwm, xsurface, reply);
	} else if (property == xwm->atoms[NET_WM_STATE]) {
		read_surface_net_wm_state(xwm, xsurface, reply);
	} else if (property == xwm->atoms[WM_HINTS]) {
		read_surface_hints(xwm, xsurface, reply);
	} else if (property == xwm->atoms[WM_NORMAL_HINTS]) {
		read_surface_normal_hints(xwm, xsurface, reply);
	} else if (property == xwm->atoms[MOTIF_WM_HINTS]) {
		read_surface_motif_hints(xwm, xsurface, reply);
	} else if (property == xwm->atoms[NET_WM_STRUT_PARTIAL]) {
		read_surface_strut_partial(xwm, xsurface, reply);
	} else if (property == xwm->atoms[WM_WINDOW_ROLE]) {
		read_surface_role(xwm, xsurface, reply);
	} else if (property == xwm->atoms[NET_STARTUP_ID]) {
		read_surface_startup_id(xwm, xsurface, reply);
	} else if (property == xwm->atoms[NET_WM_WINDOW_OPACITY]) {
		read_surface_opacity(xwm, xsurface, reply);
	} else if (wyo_log_get_verbosity() >= WLR_DEBUG) {
		char *prop_name = xwm_get_atom_name(xwm, property);
		fprintf(stderr, "unhandled X11 property %" PRIu32 " (%s) for window %" PRIu32,
			property, prop_name ? prop_name : "(null)", xsurface->window_id);
		free(prop_name);
	}
}

static void xwayland_surface_handle_commit(struct wl_listener *listener, void *data) {
	struct wyo_xwayland_surface *xsurface = wl_container_of(listener, xsurface, surface_commit);
	if (wyo_surface_has_buffer(xsurface->surface)) {
		wyo_surface_map(xsurface->surface);
	}
}

static void xwayland_surface_handle_map(struct wl_listener *listener, void *data) {
	struct wyo_xwayland_surface *xsurface = wl_container_of(listener, xsurface, surface_map);
	xwm_set_net_client_list(xsurface->xwm);
}

static void xwayland_surface_handle_unmap(struct wl_listener *listener, void *data) {
	struct wyo_xwayland_surface *xsurface = wl_container_of(listener, xsurface, surface_unmap);
	xwm_set_net_client_list(xsurface->xwm);
}

static void xwayland_surface_handle_addon_destroy(struct wlr_addon *addon) {
	struct wyo_xwayland_surface *xsurface = wl_container_of(addon, xsurface, surface_addon);
	xwayland_surface_dissociate(xsurface);
}

static const struct wlr_addon_interface surface_addon_impl = {
	.name = "wyo_xwayland_surface",
	.destroy = xwayland_surface_handle_addon_destroy,
};

bool wyo_xwayland_surface_fetch_icon(
		const struct wyo_xwayland_surface *xsurface,
		xcb_ewmh_get_wm_icon_reply_t *icon_reply) {
	struct wyo_xwm *xwm = xsurface->xwm;

	xcb_get_property_cookie_t cookie = xcb_get_property(xwm->xcb_conn, 0,
		xsurface->window_id, xwm->atoms[NET_WM_ICON], XCB_ATOM_CARDINAL,
		0, UINT32_MAX);
	xcb_get_property_reply_t *reply =
		xcb_get_property_reply(xwm->xcb_conn, cookie, NULL);
	if (!reply) {
		return false;
	}

	if (!xcb_ewmh_get_wm_icon_from_reply(icon_reply, reply)) {
		free(reply);
		return false;
	}

	return true;
}

static xcb_get_property_cookie_t get_property(struct wyo_xwm *xwm,
		xcb_window_t window_id, xcb_atom_t atom) {
	uint32_t len = 2048;
	if (atom == xwm->atoms[NET_WM_ICON]) {
		/* Compositors need to fetch icon data wyo_xwayland_surface_fetch_icon() */
		len = 0;
	}
	return xcb_get_property(xwm->xcb_conn, 0, window_id, atom, XCB_ATOM_ANY, 0, len);
}

static void xwayland_surface_associate(struct wyo_xwm *xwm,
		struct wyo_xwayland_surface *xsurface, struct wyo_surface *surface) {
	assert(xsurface->surface == NULL);

	wl_list_remove(&xsurface->unpaired_link);
	wl_list_init(&xsurface->unpaired_link);
	xsurface->surface_id = 0;

	xsurface->surface = surface;
	wyo_addon_init(&xsurface->surface_addon, &surface->addons, NULL, &surface_addon_impl);

	xsurface->surface_commit.notify = xwayland_surface_handle_commit;
	wl_signal_add(&surface->events.commit, &xsurface->surface_commit);

	xsurface->surface_map.notify = xwayland_surface_handle_map;
	wl_signal_add(&surface->events.map, &xsurface->surface_map);

	xsurface->surface_unmap.notify = xwayland_surface_handle_unmap;
	wl_signal_add(&surface->events.unmap, &xsurface->surface_unmap);

	// read all surface properties
	const xcb_atom_t props[] = {
		XCB_ATOM_WM_CLASS,
		XCB_ATOM_WM_NAME,
		XCB_ATOM_WM_TRANSIENT_FOR,
		xwm->atoms[WM_PROTOCOLS],
		xwm->atoms[WM_HINTS],
		xwm->atoms[WM_NORMAL_HINTS],
		xwm->atoms[MOTIF_WM_HINTS],
		xwm->atoms[NET_STARTUP_ID],
		xwm->atoms[NET_WM_STATE],
		xwm->atoms[NET_WM_STRUT_PARTIAL],
		xwm->atoms[NET_WM_WINDOW_TYPE],
		xwm->atoms[NET_WM_NAME],
		xwm->atoms[NET_WM_ICON],
	};

	xcb_get_property_cookie_t cookies[sizeof(props) / sizeof(props[0])] = {0};
	for (size_t i = 0; i < sizeof(props) / sizeof(props[0]); i++) {
		cookies[i] = get_property(xwm, xsurface->window_id, props[i]);
	}

	for (size_t i = 0; i < sizeof(props) / sizeof(props[0]); i++) {
		xcb_get_property_reply_t *reply =
			xcb_get_property_reply(xwm->xcb_conn, cookies[i], NULL);
		if (reply == NULL) {
			fprintf(stderr, "Failed to get window property");
			continue;
		}
		read_surface_property(xwm, xsurface, props[i], reply);
		free(reply);
	}

	wl_signal_emit_mutable(&xsurface->events.associate, NULL);
}

static void xwm_handle_create_notify(struct wyo_xwm *xwm,
		xcb_create_notify_event_t *ev) {
	if (ev->window == xwm->window ||
			ev->window == xwm->primary_selection.window ||
			ev->window == xwm->clipboard_selection.window ||
			ev->window == xwm->dnd_selection.window) {
		return;
	}

	xwayland_surface_create(xwm, ev->window, ev->x, ev->y,
		ev->width, ev->height, ev->override_redirect);
}

static void xwm_handle_destroy_notify(struct wyo_xwm *xwm,
		xcb_destroy_notify_event_t *ev) {
	struct wyo_xwayland_surface *xsurface = lookup_surface(xwm, ev->window);
	if (xsurface == NULL) {
		return;
	}
	xwayland_surface_destroy(xsurface);
	xwm_handle_selection_destroy_notify(xwm, ev);
}

static void xwm_handle_configure_request(struct wyo_xwm *xwm,
		xcb_configure_request_event_t *ev) {
	struct wyo_xwayland_surface *surface = lookup_surface(xwm, ev->window);
	if (surface == NULL) {
		return;
	}

	// TODO: handle ev->{parent,sibling}?

	uint16_t mask = ev->value_mask;
	uint16_t geo_mask = XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
		XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT;
	if ((mask & geo_mask) == 0) {
		return;
	}

	struct wyo_xwayland_surface_configure_event wlr_event = {
		.surface = surface,
		.x = mask & XCB_CONFIG_WINDOW_X ? ev->x : surface->x,
		.y = mask & XCB_CONFIG_WINDOW_Y ? ev->y : surface->y,
		.width = mask & XCB_CONFIG_WINDOW_WIDTH ? ev->width : surface->width,
		.height = mask & XCB_CONFIG_WINDOW_HEIGHT ? ev->height : surface->height,
		.mask = mask,
	};

	wl_signal_emit_mutable(&surface->events.request_configure, &wlr_event);
}

static void xwm_update_override_redirect(struct wyo_xwayland_surface *xsurface,
		bool override_redirect) {
	if (xsurface->override_redirect == override_redirect) {
		return;
	}
	xsurface->override_redirect = override_redirect;

	if (override_redirect) {
		wl_list_remove(&xsurface->stack_link);
		wl_list_init(&xsurface->stack_link);
		xwm_set_net_client_list_stacking(xsurface->xwm);
	} else if (xsurface->surface != NULL && xsurface->surface->mapped) {
		wyo_xwayland_surface_restack(xsurface, NULL, XCB_STACK_MODE_BELOW);
	}

	wl_signal_emit_mutable(&xsurface->events.set_override_redirect, NULL);
}

static void xwm_handle_configure_notify(struct wyo_xwm *xwm,
		xcb_configure_notify_event_t *ev) {
	struct wyo_xwayland_surface *xsurface = lookup_surface(xwm, ev->window);
	if (!xsurface) {
		return;
	}

	bool geometry_changed =
		(xsurface->x != ev->x || xsurface->y != ev->y ||
		 xsurface->width != ev->width || xsurface->height != ev->height);

	if (geometry_changed) {
		xsurface->x = ev->x;
		xsurface->y = ev->y;
		xsurface->width = ev->width;
		xsurface->height = ev->height;
	}

	xwm_update_override_redirect(xsurface, ev->override_redirect);

	if (geometry_changed) {
		wl_signal_emit_mutable(&xsurface->events.set_geometry, NULL);
	}
}

static void xsurface_set_wm_state(struct wyo_xwayland_surface *xsurface) {
	struct wyo_xwm *xwm = xsurface->xwm;
	uint32_t property[] = { XCB_ICCCM_WM_STATE_NORMAL, XCB_WINDOW_NONE };

	if (xsurface->withdrawn) {
		property[0] = XCB_ICCCM_WM_STATE_WITHDRAWN;
	} else if (xsurface->minimized) {
		property[0] = XCB_ICCCM_WM_STATE_ICONIC;
	} else {
		property[0] = XCB_ICCCM_WM_STATE_NORMAL;
	}

	xcb_change_property(xwm->xcb_conn,
		XCB_PROP_MODE_REPLACE,
		xsurface->window_id,
		xwm->atoms[WM_STATE],
		xwm->atoms[WM_STATE],
		32, // format
		sizeof(property) / sizeof(property[0]), property);
}

void wyo_xwayland_surface_restack(struct wyo_xwayland_surface *xsurface,
		struct wyo_xwayland_surface *sibling, enum xcb_stack_mode_t mode) {
	struct wyo_xwm *xwm = xsurface->xwm;
	uint32_t values[2];
	size_t idx = 0;
	uint32_t flags = XCB_CONFIG_WINDOW_STACK_MODE;

	assert(!xsurface->override_redirect);

	// X11 clients expect their override_redirect windows to stay on top.
	// Avoid interfering by restacking above the topmost managed surface.
	if (mode == XCB_STACK_MODE_ABOVE && !sibling) {
		sibling = wl_container_of(xwm->surfaces_in_stack_order.prev, sibling, stack_link);
	}

	if (sibling == xsurface) {
		return;
	}

	if (sibling != NULL) {
		values[idx++] = sibling->window_id;
		flags |= XCB_CONFIG_WINDOW_SIBLING;
	}
	values[idx++] = mode;

	xcb_configure_window(xwm->xcb_conn, xsurface->window_id, flags, values);

	wl_list_remove(&xsurface->stack_link);

	struct wl_list *node;
	if (mode == XCB_STACK_MODE_ABOVE) {
		node = &sibling->stack_link;
	} else if (mode == XCB_STACK_MODE_BELOW) {
		if (sibling) {
			node = sibling->stack_link.prev;
		} else {
			node = &xwm->surfaces_in_stack_order;
		}
	} else {
		// Not implementing XCB_STACK_MODE_TOP_IF | XCB_STACK_MODE_BOTTOM_IF |
		// XCB_STACK_MODE_OPPOSITE.
		abort();
	}

	wl_list_insert(node, &xsurface->stack_link);
	xwm_set_net_client_list_stacking(xwm);
	xwm_schedule_flush(xwm);
}

static void xwm_handle_map_request(struct wyo_xwm *xwm,
		xcb_map_request_event_t *ev) {
	struct wyo_xwayland_surface *xsurface = lookup_surface(xwm, ev->window);
	if (!xsurface) {
		return;
	}

	wl_signal_emit_mutable(&xsurface->events.map_request, NULL);
	xcb_map_window(xwm->xcb_conn, ev->window);
}

static void xwm_handle_map_notify(struct wyo_xwm *xwm,
		xcb_map_notify_event_t *ev) {
	struct wyo_xwayland_surface *xsurface = lookup_surface(xwm, ev->window);
	if (!xsurface) {
		return;
	}

	xwm_update_override_redirect(xsurface, ev->override_redirect);

	if (!xsurface->override_redirect) {
		wyo_xwayland_surface_set_withdrawn(xsurface, false);
		wyo_xwayland_surface_restack(xsurface, NULL, XCB_STACK_MODE_BELOW);
	}
}

static void xwm_handle_unmap_notify(struct wyo_xwm *xwm,
		xcb_unmap_notify_event_t *ev) {
	struct wyo_xwayland_surface *xsurface = lookup_surface(xwm, ev->window);
	if (xsurface == NULL) {
		return;
	}

	xwayland_surface_dissociate(xsurface);

	if (!xsurface->override_redirect) {
		wyo_xwayland_surface_set_withdrawn(xsurface, true);
	}
}

static void xwm_handle_property_notify(struct wyo_xwm *xwm,
		xcb_property_notify_event_t *ev) {
	struct wyo_xwayland_surface *xsurface = lookup_surface(xwm, ev->window);
	if (xsurface == NULL) {
		return;
	}

	xcb_get_property_cookie_t cookie = get_property(xwm, xsurface->window_id, ev->atom);
	xcb_get_property_reply_t *reply =
		xcb_get_property_reply(xwm->xcb_conn, cookie, NULL);
	if (reply == NULL) {
		fprintf(stderr, "Failed to get window property");
		return;
	}

	read_surface_property(xwm, xsurface, ev->atom, reply);
	free(reply);
}

static void xwm_handle_surface_id_message(struct wyo_xwm *xwm,
		xcb_client_message_event_t *ev) {
	struct wyo_xwayland_surface *xsurface = lookup_surface(xwm, ev->window);
	if (xsurface == NULL) {
		fprintf(stderr,
			"Received client message WL_SURFACE_ID but no X11 window %u",
			ev->window);
		return;
	}
	if (xsurface->surface != NULL) {
		fprintf(stderr, "Received multiple client messages WL_SURFACE_ID "
			"for an already-associated X11 window %u", ev->window);
		return;
	}

	uint32_t id = ev->data.data32[0];

	// Because the X11 and Wayland connections are separate sockets, the
	// WL_SURFACE_ID and wl_compositor.create_surface messages may be received
	// in any order.
	struct wl_resource *resource =
		wl_client_get_object(xwm->xwayland->server->client, id);
	if (resource) {
		if (wl_resource_get_interface(resource) != &wl_surface_interface) {
			fprintf(stderr, "Received client message WL_SURFACE_ID "
				"for X11 window %u but Wayland object is not a wl_surface",
				ev->window);
			return;
		}

		struct wyo_surface *surface = wyo_surface_from_resource(resource);
		xwayland_surface_associate(xwm, xsurface, surface);
	} else {
		xsurface->surface_id = id;
		wl_list_remove(&xsurface->unpaired_link);
		wl_list_insert(&xwm->unpaired_surfaces, &xsurface->unpaired_link);
	}
}

static void xwm_handle_surface_serial_message(struct wyo_xwm *xwm,
		xcb_client_message_event_t *ev) {
	struct wyo_xwayland_surface *xsurface = lookup_surface(xwm, ev->window);
	if (xsurface == NULL) {
		fprintf(stderr,
			"Received client message WL_SURFACE_SERIAL but no X11 window %u",
			ev->window);
		return;
	}
	if (xsurface->serial != 0) {
		fprintf(stderr, "Received multiple client messages WL_SURFACE_SERIAL "
			"for the same X11 window %u", ev->window);
		return;
	}

	uint32_t serial_lo = ev->data.data32[0];
	uint32_t serial_hi = ev->data.data32[1];
	xsurface->serial = ((uint64_t)serial_hi << 32) | serial_lo;

	struct wyo_surface *surface = wyo_xwayland_shell_v1_surface_from_serial(
		xwm->xwayland->shell_v1, xsurface->serial);
	if (surface != NULL) {
		xwayland_surface_associate(xwm, xsurface, surface);
	} else {
		wl_list_remove(&xsurface->unpaired_link);
		wl_list_insert(&xwm->unpaired_surfaces, &xsurface->unpaired_link);
	}
}

#define _NET_WM_MOVERESIZE_SIZE_TOPLEFT 0
#define _NET_WM_MOVERESIZE_SIZE_TOP 1
#define _NET_WM_MOVERESIZE_SIZE_TOPRIGHT 2
#define _NET_WM_MOVERESIZE_SIZE_RIGHT 3
#define _NET_WM_MOVERESIZE_SIZE_BOTTOMRIGHT 4
#define _NET_WM_MOVERESIZE_SIZE_BOTTOM 5
#define _NET_WM_MOVERESIZE_SIZE_BOTTOMLEFT 6
#define _NET_WM_MOVERESIZE_SIZE_LEFT 7
#define _NET_WM_MOVERESIZE_MOVE 8  // movement only
#define _NET_WM_MOVERESIZE_SIZE_KEYBOARD 9  // size via keyboard
#define _NET_WM_MOVERESIZE_MOVE_KEYBOARD 10  // move via keyboard
#define _NET_WM_MOVERESIZE_CANCEL 11  // cancel operation

static enum wlr_edges net_wm_edges_to_wlr(uint32_t net_wm_edges) {
	switch(net_wm_edges) {
	case _NET_WM_MOVERESIZE_SIZE_TOPLEFT:
		return WLR_EDGE_TOP | WLR_EDGE_LEFT;
	case _NET_WM_MOVERESIZE_SIZE_TOP:
		return WLR_EDGE_TOP;
	case _NET_WM_MOVERESIZE_SIZE_TOPRIGHT:
		return WLR_EDGE_TOP | WLR_EDGE_RIGHT;
	case _NET_WM_MOVERESIZE_SIZE_RIGHT:
		return WLR_EDGE_RIGHT;
	case _NET_WM_MOVERESIZE_SIZE_BOTTOMRIGHT:
		return WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT;
	case _NET_WM_MOVERESIZE_SIZE_BOTTOM:
		return WLR_EDGE_BOTTOM;
	case _NET_WM_MOVERESIZE_SIZE_BOTTOMLEFT:
		return WLR_EDGE_BOTTOM | WLR_EDGE_LEFT;
	case _NET_WM_MOVERESIZE_SIZE_LEFT:
		return WLR_EDGE_LEFT;
	default:
		return WLR_EDGE_NONE;
	}
}

static void xwm_handle_net_wm_moveresize_message(struct wyo_xwm *xwm,
		xcb_client_message_event_t *ev) {
	struct wyo_xwayland_surface *xsurface = lookup_surface(xwm, ev->window);
	if (!xsurface) {
		return;
	}

	int detail = ev->data.data32[2];
	switch (detail) {
	case _NET_WM_MOVERESIZE_MOVE:
		wl_signal_emit_mutable(&xsurface->events.request_move, NULL);
		break;
	case _NET_WM_MOVERESIZE_SIZE_TOPLEFT:
	case _NET_WM_MOVERESIZE_SIZE_TOP:
	case _NET_WM_MOVERESIZE_SIZE_TOPRIGHT:
	case _NET_WM_MOVERESIZE_SIZE_RIGHT:
	case _NET_WM_MOVERESIZE_SIZE_BOTTOMRIGHT:
	case _NET_WM_MOVERESIZE_SIZE_BOTTOM:
	case _NET_WM_MOVERESIZE_SIZE_BOTTOMLEFT:
	case _NET_WM_MOVERESIZE_SIZE_LEFT:;
		struct wyo_xwayland_resize_event resize_event = {
			.surface = xsurface,
			.edges = net_wm_edges_to_wlr(detail),
		};
		wl_signal_emit_mutable(&xsurface->events.request_resize, &resize_event);
		break;
	case _NET_WM_MOVERESIZE_CANCEL:
		// handled by the compositor
		break;
	}
}

#define _NET_WM_STATE_REMOVE 0
#define _NET_WM_STATE_ADD 1
#define _NET_WM_STATE_TOGGLE 2

static bool update_state(int action, bool *state) {
	int new_state, changed;

	switch (action) {
	case _NET_WM_STATE_REMOVE:
		new_state = false;
		break;
	case _NET_WM_STATE_ADD:
		new_state = true;
		break;
	case _NET_WM_STATE_TOGGLE:
		new_state = !*state;
		break;
	default:
		return false;
	}

	changed = (*state != new_state);
	*state = new_state;

	return changed;
}

static void xwm_handle_net_wm_state_message(struct wyo_xwm *xwm,
		xcb_client_message_event_t *client_message) {
	struct wyo_xwayland_surface *xsurface =
		lookup_surface(xwm, client_message->window);
	if (!xsurface) {
		return;
	}
	if (client_message->format != 32) {
		return;
	}

	bool fullscreen = xsurface->fullscreen;
	bool maximized_vert = xsurface->maximized_vert;
	bool maximized_horz = xsurface->maximized_horz;
	bool minimized = xsurface->minimized;
	bool sticky = xsurface->sticky;
	bool shaded = xsurface->shaded;
	bool skip_taskbar = xsurface->skip_taskbar;
	bool skip_pager = xsurface->skip_pager;
	bool above = xsurface->above;
	bool below = xsurface->below;
	bool demands_attention = xsurface->demands_attention;

	uint32_t action = client_message->data.data32[0];
	for (size_t i = 0; i < 2; ++i) {
		xcb_atom_t property = client_message->data.data32[1 + i];

		bool changed = false;
		if (property == xwm->atoms[NET_WM_STATE_MODAL]) {
			changed = update_state(action, &xsurface->modal);
		} else if (property == xwm->atoms[NET_WM_STATE_FULLSCREEN]) {
			changed = update_state(action, &xsurface->fullscreen);
		} else if (property == xwm->atoms[NET_WM_STATE_MAXIMIZED_VERT]) {
			changed = update_state(action, &xsurface->maximized_vert);
		} else if (property == xwm->atoms[NET_WM_STATE_MAXIMIZED_HORZ]) {
			changed = update_state(action, &xsurface->maximized_horz);
		} else if (property == xwm->atoms[NET_WM_STATE_HIDDEN]) {
			changed = update_state(action, &xsurface->minimized);
		} else if (property == xwm->atoms[NET_WM_STATE_STICKY]) {
			changed = update_state(action, &xsurface->sticky);
		} else if (property == xwm->atoms[NET_WM_STATE_SHADED]) {
			changed = update_state(action, &xsurface->shaded);
		} else if (property == xwm->atoms[NET_WM_STATE_SKIP_TASKBAR]) {
			changed = update_state(action, &xsurface->skip_taskbar);
		} else if (property == xwm->atoms[NET_WM_STATE_SKIP_PAGER]) {
			changed = update_state(action, &xsurface->skip_pager);
		} else if (property == xwm->atoms[NET_WM_STATE_ABOVE]) {
			changed = update_state(action, &xsurface->above);
		} else if (property == xwm->atoms[NET_WM_STATE_BELOW]) {
			changed = update_state(action, &xsurface->below);
		} else if (property == xwm->atoms[NET_WM_STATE_DEMANDS_ATTENTION]) {
			changed = update_state(action, &xsurface->demands_attention);
		} else if (property != XCB_ATOM_NONE && wyo_log_get_verbosity() >= WLR_DEBUG) {
			char *prop_name = xwm_get_atom_name(xwm, property);
			fprintf(stderr, "Unhandled NET_WM_STATE property change "
				"%"PRIu32" (%s)", property, prop_name ? prop_name : "(null)");
			free(prop_name);
		}

		if (changed) {
			xsurface_set_net_wm_state(xsurface);
		}
	}
	// client_message->data.data32[3] is the source indication
	// all other values are set to 0

	if (fullscreen != xsurface->fullscreen) {
		wl_signal_emit_mutable(&xsurface->events.request_fullscreen, NULL);
	}

	if (maximized_vert != xsurface->maximized_vert
			|| maximized_horz != xsurface->maximized_horz) {
		wl_signal_emit_mutable(&xsurface->events.request_maximize, NULL);
	}

	if (minimized != xsurface->minimized) {
		struct wyo_xwayland_minimize_event minimize_event = {
			.surface = xsurface,
			.minimize = xsurface->minimized,
		};
		wl_signal_emit_mutable(&xsurface->events.request_minimize, &minimize_event);
	}

	if (sticky != xsurface->sticky) {
		wl_signal_emit_mutable(&xsurface->events.request_sticky, NULL);
	}

	if (shaded != xsurface->shaded) {
		wl_signal_emit_mutable(&xsurface->events.request_shaded, NULL);
	}

	if (skip_taskbar != xsurface->skip_taskbar) {
		wl_signal_emit_mutable(&xsurface->events.request_skip_taskbar, NULL);
	}

	if (skip_pager != xsurface->skip_pager) {
		wl_signal_emit_mutable(&xsurface->events.request_skip_pager, NULL);
	}

	if (above != xsurface->above) {
		wl_signal_emit_mutable(&xsurface->events.request_above, NULL);
	}

	if (below != xsurface->below) {
		wl_signal_emit_mutable(&xsurface->events.request_below, NULL);
	}

	if (demands_attention != xsurface->demands_attention) {
		wl_signal_emit_mutable(&xsurface->events.request_demands_attention, NULL);
	}
}

static void xwm_handle_wm_protocols_message(struct wyo_xwm *xwm,
		xcb_client_message_event_t *ev) {
	xcb_atom_t type = ev->data.data32[0];

	if (type == xwm->atoms[NET_WM_PING]) {
		xcb_window_t window_id = ev->data.data32[2];

		struct wyo_xwayland_surface *surface = lookup_surface(xwm, window_id);
		if (surface == NULL) {
			return;
		}

		if (!surface->pinging) {
			return;
		}

		wl_event_source_timer_update(surface->ping_timer, 0);
		surface->pinging = false;
	} else if (wyo_log_get_verbosity() >= WLR_DEBUG) {
		char *type_name = xwm_get_atom_name(xwm, type);
		fprintf(stderr, "unhandled WM_PROTOCOLS client message %" PRIu32 " (%s)",
			type, type_name ? type_name : "(null)");
		free(type_name);
	}
}

static void xwm_handle_net_active_window_message(struct wyo_xwm *xwm,
		xcb_client_message_event_t *ev) {
	struct wyo_xwayland_surface *surface = lookup_surface(xwm, ev->window);
	if (surface == NULL) {
		return;
	}
	wl_signal_emit_mutable(&surface->events.request_activate, NULL);
}

static void xwm_handle_net_close_window_message(struct wyo_xwm *xwm,
		xcb_client_message_event_t *ev) {
	struct wyo_xwayland_surface *surface = lookup_surface(xwm, ev->window);
	if (surface == NULL) {
		return;
	}
	wl_signal_emit_mutable(&surface->events.request_close, NULL);
}

static void pending_startup_id_destroy(struct pending_startup_id *pending) {
	wl_list_remove(&pending->link);
	free(pending->msg);
	free(pending);
}

static void xwm_handle_net_startup_info_message(struct wyo_xwm *xwm,
		xcb_client_message_event_t *ev) {
	struct pending_startup_id *pending, *curr = NULL;
	wl_list_for_each(pending, &xwm->pending_startup_ids, link) {
		if (pending->window == ev->window) {
			curr = pending;
			break;
		}
	}

	char *start;
	size_t buf_len = sizeof(ev->data);
	if (curr) {
		char *msg = realloc(curr->msg, curr->len + buf_len);
		if (!msg) {
			pending_startup_id_destroy(curr);
			return;
		}
		curr->msg = msg;
		start = curr->msg + curr->len;
		curr->len += buf_len;
	} else {
		curr = calloc(1, sizeof(*curr));
		if (!curr)
			return;
		curr->window = ev->window;
		curr->msg = malloc(buf_len);
		if (!curr->msg) {
			free(curr);
			return;
		}
		start = curr->msg;
		curr->len = buf_len;
		wl_list_insert(&xwm->pending_startup_ids, &curr->link);
	}

	char *id = NULL;
	const char *data = (const char *)ev->data.data8;
	for (size_t i = 0; i < buf_len; i++) {
		start[i] = data[i];
		if (start[i] == '\0') {
			if (strncmp(curr->msg, STARTUP_INFO_REMOVE_PREFIX,
					strlen(STARTUP_INFO_REMOVE_PREFIX)) == 0 &&
					strlen(curr->msg) > strlen(STARTUP_INFO_REMOVE_PREFIX)) {
				id = curr->msg + strlen(STARTUP_INFO_REMOVE_PREFIX);
				break;
			} else {
				fprintf(stderr, "Unhandled message '%s'\n", curr->msg);
				pending_startup_id_destroy(curr);
				return;
			}
		}
	}

	if (id) {
		struct wyo_xwayland_remove_startup_info_event data = { id, ev->window };
		fprintf(stderr, "Got startup id: %s", id);
		wl_signal_emit_mutable(&xwm->xwayland->events.remove_startup_info, &data);
		pending_startup_id_destroy(curr);
	}
}

static void xwm_handle_wm_change_state_message(struct wyo_xwm *xwm,
		xcb_client_message_event_t *ev) {
	struct wyo_xwayland_surface *xsurface = lookup_surface(xwm, ev->window);
	uint32_t detail = ev->data.data32[0];

	if (xsurface == NULL) {
		return;
	}

	bool minimize;
	if (detail == XCB_ICCCM_WM_STATE_ICONIC) {
		minimize = true;
	} else if (detail == XCB_ICCCM_WM_STATE_NORMAL) {
		minimize = false;
	} else {
		fprintf(stderr, "unhandled wm_change_state event %u", detail);
		return;
	}

	struct wyo_xwayland_minimize_event minimize_event = {
		.surface = xsurface,
		.minimize = minimize,
	};
	wl_signal_emit_mutable(&xsurface->events.request_minimize, &minimize_event);
}

static void xwm_handle_client_message(struct wyo_xwm *xwm,
		xcb_client_message_event_t *ev) {
	if (ev->type == xwm->atoms[WL_SURFACE_ID]) {
		xwm_handle_surface_id_message(xwm, ev);
	} else if (ev->type == xwm->atoms[WL_SURFACE_SERIAL]) {
		xwm_handle_surface_serial_message(xwm, ev);
	} else if (ev->type == xwm->atoms[NET_WM_STATE]) {
		xwm_handle_net_wm_state_message(xwm, ev);
	} else if (ev->type == xwm->atoms[NET_WM_MOVERESIZE]) {
		xwm_handle_net_wm_moveresize_message(xwm, ev);
	} else if (ev->type == xwm->atoms[WM_PROTOCOLS]) {
		xwm_handle_wm_protocols_message(xwm, ev);
	} else if (ev->type == xwm->atoms[NET_ACTIVE_WINDOW]) {
		xwm_handle_net_active_window_message(xwm, ev);
	} else if (ev->type == xwm->atoms[NET_CLOSE_WINDOW]) {
		xwm_handle_net_close_window_message(xwm, ev);
	} else if (ev->type == xwm->atoms[NET_STARTUP_INFO] ||
			ev->type == xwm->atoms[NET_STARTUP_INFO_BEGIN]) {
		xwm_handle_net_startup_info_message(xwm, ev);
	} else if (ev->type == xwm->atoms[WM_CHANGE_STATE]) {
		xwm_handle_wm_change_state_message(xwm, ev);
	} else if (!xwm_handle_selection_client_message(xwm, ev) &&
			wyo_log_get_verbosity() >= WLR_DEBUG) {
		char *type_name = xwm_get_atom_name(xwm, ev->type);
		fprintf(stderr, "unhandled x11 client message %" PRIu32 " (%s)", ev->type,
			type_name ? type_name : "(null)");
		free(type_name);
	}
}

static bool validate_focus_serial(uint16_t last_focus_seq, uint16_t event_seq) {
	uint16_t rev_dist = event_seq - last_focus_seq;
	if (rev_dist >= UINT16_MAX / 2) {
		// Probably overflow or too old
		return false;
	}

	return true;
}

static void xwm_handle_focus_in(struct wyo_xwm *xwm,
		xcb_focus_in_event_t *ev) {
	// Ignore pointer focus change events
	if (ev->detail == XCB_NOTIFY_DETAIL_POINTER) {
		return;
	}

	// Do not interfere with keyboard grabs, but notify the
	// compositor. Note that many legitimate X11 applications use
	// keyboard grabs to "steal" focus for e.g. popup menus.
	struct wyo_xwayland_surface *xsurface = lookup_surface(xwm, ev->event);
	if (ev->mode == XCB_NOTIFY_MODE_GRAB) {
		if (xsurface) {
			wl_signal_emit_mutable(&xsurface->events.grab_focus, NULL);
		}
		return;
	}
	if (ev->mode == XCB_NOTIFY_MODE_UNGRAB) {
		/* Do we need an ungrab_focus event? */
		return;
	}

	// Ignore any out-of-date FocusIn event (older than the last
	// known WM-initiated focus change) to avoid race conditions.
	// https://github.com/swaywm/wlroots/issues/2324
	if (!validate_focus_serial(xwm->last_focus_seq, ev->sequence)) {
		return;
	}

	// Allow focus changes between surfaces belonging to the same
	// application. Steam for example relies on this:
	// https://github.com/swaywm/sway/issues/1865
	if (xsurface && ((xwm->focus_surface && xsurface->pid == xwm->focus_surface->pid) ||
			(xwm->offered_focus && xsurface->pid == xwm->offered_focus->pid))) {
		xwm_set_focused_window(xwm, xsurface);
		wl_signal_emit_mutable(&xsurface->events.focus_in, NULL);
	} else {
		// Try to prevent clients from changing focus between
		// applications, by refocusing the previous surface.
		xwm_focus_window(xwm, xwm->focus_surface);
	}
}

static void xwm_handle_xcb_error(struct wyo_xwm *xwm, xcb_value_error_t *ev) {
#if HAVE_XCB_ERRORS
	const char *major_name =
		xcb_errors_get_name_for_major_code(xwm->errors_context,
			ev->major_opcode);
	if (!major_name) {
		fprintf(stderr, "xcb error happened, but could not get major name");
		goto log_raw;
	}

	const char *minor_name =
		xcb_errors_get_name_for_minor_code(xwm->errors_context,
			ev->major_opcode, ev->minor_opcode);

	const char *extension;
	const char *error_name =
		xcb_errors_get_name_for_error(xwm->errors_context,
			ev->error_code, &extension);
	if (!error_name) {
		fprintf(stderr, "xcb error happened, but could not get error name");
		goto log_raw;
	}

	fprintf(stderr, "xcb error: op %s (%s), code %s (%s), sequence %"PRIu16", value %"PRIu32,
		major_name, minor_name ? minor_name : "no minor",
		error_name, extension ? extension : "no extension",
		ev->sequence, ev->bad_value);

	return;
log_raw:
#endif
	fprintf(stderr,
		"xcb error: op %"PRIu8":%"PRIu16", code %"PRIu8", sequence %"PRIu16", value %"PRIu32,
		ev->major_opcode, ev->minor_opcode, ev->error_code,
		ev->sequence, ev->bad_value);

}

static void xwm_handle_unhandled_event(struct wyo_xwm *xwm, xcb_generic_event_t *ev) {
#if HAVE_XCB_ERRORS
	const char *extension;
	const char *event_name =
		xcb_errors_get_name_for_xcb_event(xwm->errors_context,
			ev, &extension);
	if (!event_name) {
		fprintf(stderr, "no name for unhandled event: %u",
			ev->response_type);
		return;
	}

	fprintf(stderr, "unhandled X11 event: %s (%u)", event_name, ev->response_type);
#else
	fprintf(stderr, "unhandled X11 event: %u", ev->response_type);
#endif
}

static int read_x11_events(struct wyo_xwm *xwm) {
	int count = 0;

	xcb_generic_event_t *event;
	while ((event = xcb_poll_for_event(xwm->xcb_conn))) {
		count++;

		if (xwm->xwayland->user_event_handler &&
				xwm->xwayland->user_event_handler(xwm->xwayland, event)) {
			free(event);
			continue;
		}

		if (xwm_handle_selection_event(xwm, event)) {
			free(event);
			continue;
		}

		switch (event->response_type & XCB_EVENT_RESPONSE_TYPE_MASK) {
		case XCB_CREATE_NOTIFY:
			xwm_handle_create_notify(xwm, (xcb_create_notify_event_t *)event);
			break;
		case XCB_DESTROY_NOTIFY:
			xwm_handle_destroy_notify(xwm, (xcb_destroy_notify_event_t *)event);
			break;
		case XCB_CONFIGURE_REQUEST:
			xwm_handle_configure_request(xwm,
				(xcb_configure_request_event_t *)event);
			break;
		case XCB_CONFIGURE_NOTIFY:
			xwm_handle_configure_notify(xwm,
				(xcb_configure_notify_event_t *)event);
			break;
		case XCB_MAP_REQUEST:
			xwm_handle_map_request(xwm, (xcb_map_request_event_t *)event);
			break;
		case XCB_MAP_NOTIFY:
			xwm_handle_map_notify(xwm, (xcb_map_notify_event_t *)event);
			break;
		case XCB_UNMAP_NOTIFY:
			xwm_handle_unmap_notify(xwm, (xcb_unmap_notify_event_t *)event);
			break;
		case XCB_PROPERTY_NOTIFY:
			xwm_handle_property_notify(xwm,
				(xcb_property_notify_event_t *)event);
			break;
		case XCB_CLIENT_MESSAGE:
			xwm_handle_client_message(xwm, (xcb_client_message_event_t *)event);
			break;
		case XCB_FOCUS_IN:
			xwm_handle_focus_in(xwm, (xcb_focus_in_event_t *)event);
			break;
		case 0:
			xwm_handle_xcb_error(xwm, (xcb_value_error_t *)event);
			break;
		default:
			xwm_handle_unhandled_event(xwm, event);
			break;
		}
		free(event);
	}

	return count;
}

static int x11_event_handler(int fd, uint32_t mask, void *data) {
	struct wyo_xwm *xwm = data;

	if ((mask & WL_EVENT_HANGUP) || (mask & WL_EVENT_ERROR)) {
		xwm_destroy(xwm);
		return 0;
	}

	int count = 0;
	if (mask & WL_EVENT_READABLE) {
		count = read_x11_events(xwm);
		if (count) {
			xwm_schedule_flush(xwm);
		}
	}

	if (mask & WL_EVENT_WRITABLE) {
		// xcb_flush() always blocks until it's written all pending requests,
		// but it's the only thing we have
		xcb_flush(xwm->xcb_conn);
		wl_event_source_fd_update(xwm->event_source, WL_EVENT_READABLE);
	}

	return count;
}

static void handle_compositor_new_surface(struct wl_listener *listener,
		void *data) {
	struct wyo_xwm *xwm =
		wl_container_of(listener, xwm, compositor_new_surface);
	struct wyo_surface *surface = data;

	struct wl_client *client = wl_resource_get_client(surface->resource);
	if (client != xwm->xwayland->server->client) {
		return;
	}

	fprintf(stderr, "New xwayland surface: %p", surface);

	uint32_t surface_id = wl_resource_get_id(surface->resource);
	struct wyo_xwayland_surface *xsurface;
	wl_list_for_each(xsurface, &xwm->unpaired_surfaces, unpaired_link) {
		if (xsurface->surface_id == surface_id) {
			xwayland_surface_associate(xwm, xsurface, surface);
			xwm_schedule_flush(xwm);
			return;
		}
	}
}

static void handle_compositor_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_xwm *xwm =
		wl_container_of(listener, xwm, compositor_destroy);
	wl_list_remove(&xwm->compositor_new_surface.link);
	wl_list_remove(&xwm->compositor_destroy.link);
	wl_list_init(&xwm->compositor_new_surface.link);
	wl_list_init(&xwm->compositor_destroy.link);
}

static void handle_shell_v1_new_surface(struct wl_listener *listener,
		void *data) {
	struct wyo_xwm *xwm = wl_container_of(listener, xwm, shell_v1_new_surface);
	struct wyo_xwayland_surface_v1 *shell_surface = data;

	struct wyo_xwayland_surface *xsurface;
	wl_list_for_each(xsurface, &xwm->unpaired_surfaces, unpaired_link) {
		if (xsurface->serial == shell_surface->serial) {
			xwayland_surface_associate(xwm, xsurface, shell_surface->surface);
			return;
		}
	}
}

static void handle_shell_v1_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_xwm *xwm =
		wl_container_of(listener, xwm, shell_v1_destroy);
	wl_list_remove(&xwm->shell_v1_new_surface.link);
	wl_list_remove(&xwm->shell_v1_destroy.link);
	wl_list_init(&xwm->shell_v1_new_surface.link);
	wl_list_init(&xwm->shell_v1_destroy.link);
}

void wyo_xwayland_surface_activate(struct wyo_xwayland_surface *xsurface,
		bool activated) {
	struct wyo_xwayland_surface *focused = xsurface->xwm->focus_surface;
	if (activated) {
		xwm_surface_activate(xsurface->xwm, xsurface);
	} else if (focused == xsurface) {
		xwm_surface_activate(xsurface->xwm, NULL);
	}
}

void wyo_xwayland_surface_configure(struct wyo_xwayland_surface *xsurface,
		int16_t x, int16_t y, uint16_t width, uint16_t height) {
	int old_w = xsurface->width;
	int old_h = xsurface->height;

	xsurface->x = x;
	xsurface->y = y;
	xsurface->width = width;
	xsurface->height = height;

	struct wyo_xwm *xwm = xsurface->xwm;
	uint32_t mask = XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
		XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT |
		XCB_CONFIG_WINDOW_BORDER_WIDTH;
	uint32_t values[] = {x, y, width, height, 0};
	xcb_configure_window(xwm->xcb_conn, xsurface->window_id, mask, values);

	// If the window size did not change, then we cannot rely on
	// the X server to generate a ConfigureNotify event. Instead,
	// we are supposed to send a synthetic event. See ICCCM part
	// 4.1.5. But we ignore override-redirect windows as ICCCM does
	// not apply to them.
	if (width == old_w && height == old_h && !xsurface->override_redirect) {
		xcb_configure_notify_event_t configure_notify = {
			.response_type = XCB_CONFIGURE_NOTIFY,
			.event = xsurface->window_id,
			.window = xsurface->window_id,
			.x = x,
			.y = y,
			.width = width,
			.height = height,
		};

		xwm_send_event_with_size(xwm->xcb_conn, 0, xsurface->window_id,
			XCB_EVENT_MASK_STRUCTURE_NOTIFY,
			&configure_notify,
			sizeof(configure_notify));
	}

	xwm_schedule_flush(xwm);
}

void wyo_xwayland_surface_close(struct wyo_xwayland_surface *xsurface) {
	struct wyo_xwm *xwm = xsurface->xwm;

	bool supports_delete = false;
	for (size_t i = 0; i < xsurface->protocols_len; i++) {
		if (xsurface->protocols[i] == xwm->atoms[WM_DELETE_WINDOW]) {
			supports_delete = true;
			break;
		}
	}

	if (supports_delete) {
		xcb_client_message_data_t message_data = {0};
		message_data.data32[0] = xwm->atoms[WM_DELETE_WINDOW];
		message_data.data32[1] = XCB_CURRENT_TIME;
		xwm_send_wm_message(xsurface, &message_data, XCB_EVENT_MASK_NO_EVENT);
	} else {
		xcb_kill_client(xwm->xcb_conn, xsurface->window_id);
		xwm_schedule_flush(xwm);
	}
}

void xwm_destroy(struct wyo_xwm *xwm) {
	if (!xwm) {
		return;
	}

	xwm_selection_finish(&xwm->clipboard_selection);
	xwm_selection_finish(&xwm->primary_selection);
	xwm_selection_finish(&xwm->dnd_selection);

	xwm_seat_unlink_drag_handlers(xwm);

	if (xwm->seat) {
		if (xwm->seat->selection_source &&
				data_source_is_xwayland((struct wyo_data_source *)xwm->seat->selection_source)) {
			wyo_seat_set_selection((struct wyo_seat *)xwm->seat, NULL,
				wl_display_next_serial(xwm->xwayland->wl_display));
		}

		if (xwm->seat->primary_selection_source &&
				primary_selection_source_is_xwayland(
					(struct wyo_primary_selection_source *)xwm->seat->primary_selection_source)) {
			wyo_seat_set_primary_selection((struct wyo_seat *)xwm->seat, NULL,
				wl_display_next_serial(xwm->xwayland->wl_display));
		}

		wyo_xwayland_set_seat(xwm->xwayland, NULL);
	}

	if (xwm->cursor) {
		xcb_free_cursor(xwm->xcb_conn, xwm->cursor);
	}
	if (xwm->colormap) {
		xcb_free_colormap(xwm->xcb_conn, xwm->colormap);
	}
	if (xwm->no_focus_window) {
		xcb_destroy_window(xwm->xcb_conn, xwm->no_focus_window);
	}
	if (xwm->window) {
		xcb_destroy_window(xwm->xcb_conn, xwm->window);
	}
	if (xwm->event_source) {
		wl_event_source_remove(xwm->event_source);
	}
#if HAVE_XCB_ERRORS
	if (xwm->errors_context) {
		xcb_errors_context_free(xwm->errors_context);
	}
#endif
	struct wyo_xwayland_surface *xsurface, *tmp;
	wl_list_for_each_safe(xsurface, tmp, &xwm->surfaces, link) {
		xwayland_surface_destroy(xsurface);
	}
	wl_list_for_each_safe(xsurface, tmp, &xwm->unpaired_surfaces, unpaired_link) {
		xwayland_surface_destroy(xsurface);
	}
	wl_list_remove(&xwm->compositor_new_surface.link);
	wl_list_remove(&xwm->compositor_destroy.link);
	wl_list_remove(&xwm->shell_v1_new_surface.link);
	wl_list_remove(&xwm->shell_v1_destroy.link);
	xcb_disconnect(xwm->xcb_conn);

	struct pending_startup_id *pending, *next;
	wl_list_for_each_safe(pending, next, &xwm->pending_startup_ids, link) {
		pending_startup_id_destroy(pending);
	}

	xwm->xwayland->xwm = NULL;
	free(xwm);
}

static void xwm_get_resources(struct wyo_xwm *xwm) {
	xcb_prefetch_extension_data(xwm->xcb_conn, &xcb_xfixes_id);
	xcb_prefetch_extension_data(xwm->xcb_conn, &xcb_composite_id);
	xcb_prefetch_extension_data(xwm->xcb_conn, &xcb_res_id);

	size_t i;
	xcb_intern_atom_cookie_t cookies[ATOM_LAST];

	for (i = 0; i < ATOM_LAST; i++) {
		cookies[i] =
			xcb_intern_atom(xwm->xcb_conn, 0, strlen(atom_map[i]), atom_map[i]);
	}
	for (i = 0; i < ATOM_LAST; i++) {
		xcb_generic_error_t *error;
		xcb_intern_atom_reply_t *reply =
			xcb_intern_atom_reply(xwm->xcb_conn, cookies[i], &error);
		if (reply && !error) {
			xwm->atoms[i] = reply->atom;
		}
		free(reply);

		if (error) {
			fprintf(stderr, "could not resolve atom %s, x11 error code %d",
				atom_map[i], error->error_code);
			free(error);
			return;
		}
	}

	xwm->xfixes = xcb_get_extension_data(xwm->xcb_conn, &xcb_xfixes_id);

	if (!xwm->xfixes || !xwm->xfixes->present) {
		fprintf(stderr, "xfixes not available");
	}

	xcb_xfixes_query_version_cookie_t xfixes_cookie;
	xcb_xfixes_query_version_reply_t *xfixes_reply;
	xfixes_cookie =
		xcb_xfixes_query_version(xwm->xcb_conn, XCB_XFIXES_MAJOR_VERSION,
			XCB_XFIXES_MINOR_VERSION);
	xfixes_reply =
		xcb_xfixes_query_version_reply(xwm->xcb_conn, xfixes_cookie, NULL);

	fprintf(stderr, "xfixes version: %" PRIu32 ".%" PRIu32,
		xfixes_reply->major_version, xfixes_reply->minor_version);
	xwm->xfixes_major_version = xfixes_reply->major_version;

	free(xfixes_reply);

	const xcb_query_extension_reply_t *xres =
		xcb_get_extension_data(xwm->xcb_conn, &xcb_res_id);
	if (!xres || !xres->present) {
		return;
	}

	xcb_res_query_version_cookie_t xres_cookie =
		xcb_res_query_version(xwm->xcb_conn, XCB_RES_MAJOR_VERSION,
			XCB_RES_MINOR_VERSION);
	xcb_res_query_version_reply_t *xres_reply =
		xcb_res_query_version_reply(xwm->xcb_conn, xres_cookie, NULL);
	if (xres_reply == NULL) {
		return;
	}

	fprintf(stderr, "xres version: %" PRIu32 ".%" PRIu32,
		xres_reply->server_major, xres_reply->server_minor);
	if (xres_reply->server_major > 1 ||
			(xres_reply->server_major == 1 && xres_reply->server_minor >= 2)) {
		xwm->xres = xres;
	}
	free(xres_reply);
}

static void xwm_create_wm_window(struct wyo_xwm *xwm) {
	static const char name[] = "wlroots wm";

	xwm->window = xcb_generate_id(xwm->xcb_conn);

	xcb_create_window(xwm->xcb_conn,
		XCB_COPY_FROM_PARENT,
		xwm->window,
		xwm->screen->root,
		0, 0,
		10, 10,
		0,
		XCB_WINDOW_CLASS_INPUT_OUTPUT,
		xwm->screen->root_visual,
		0, NULL);

	xcb_change_property(xwm->xcb_conn,
		XCB_PROP_MODE_REPLACE,
		xwm->window,
		xwm->atoms[NET_WM_NAME],
		xwm->atoms[UTF8_STRING],
		8, // format
		strlen(name), name);

	xcb_change_property(xwm->xcb_conn,
		XCB_PROP_MODE_REPLACE,
		xwm->screen->root,
		xwm->atoms[NET_SUPPORTING_WM_CHECK],
		XCB_ATOM_WINDOW,
		32, // format
		1, &xwm->window);

	xcb_change_property(xwm->xcb_conn,
		XCB_PROP_MODE_REPLACE,
		xwm->window,
		xwm->atoms[NET_SUPPORTING_WM_CHECK],
		XCB_ATOM_WINDOW,
		32, // format
		1, &xwm->window);

	xcb_set_selection_owner(xwm->xcb_conn,
		xwm->window,
		xwm->atoms[WM_S0],
		XCB_CURRENT_TIME);

	xcb_set_selection_owner(xwm->xcb_conn,
		xwm->window,
		xwm->atoms[NET_WM_CM_S0],
		XCB_CURRENT_TIME);
}

static void xwm_create_no_focus_window(struct wyo_xwm *xwm) {
	xwm->no_focus_window = xcb_generate_id(xwm->xcb_conn);

	uint32_t values[2] = {
		1,
		XCB_EVENT_MASK_KEY_PRESS |
			XCB_EVENT_MASK_KEY_RELEASE |
			XCB_EVENT_MASK_FOCUS_CHANGE
	};
	xcb_create_window(xwm->xcb_conn,
		XCB_COPY_FROM_PARENT,
		xwm->no_focus_window,
		xwm->screen->root,
		-100, -100,
		1, 1,
		0,
		XCB_WINDOW_CLASS_COPY_FROM_PARENT,
		XCB_COPY_FROM_PARENT,
		XCB_CW_OVERRIDE_REDIRECT |
			XCB_CW_EVENT_MASK,
		values);

	xcb_map_window(xwm->xcb_conn, xwm->no_focus_window);
}

// TODO use me to support 32 bit color somehow
static void xwm_get_visual_and_colormap(struct wyo_xwm *xwm) {
	xcb_depth_iterator_t d_iter;
	xcb_visualtype_iterator_t vt_iter;
	xcb_visualtype_t *visualtype;

	d_iter = xcb_screen_allowed_depths_iterator(xwm->screen);
	visualtype = NULL;
	while (d_iter.rem > 0) {
		if (d_iter.data->depth == 32) {
			vt_iter = xcb_depth_visuals_iterator(d_iter.data);
			visualtype = vt_iter.data;
			break;
		}

		xcb_depth_next(&d_iter);
	}

	if (visualtype == NULL) {
		fprintf(stderr, "No 32 bit visualtype\n");
		return;
	}

	xwm->visual_id = visualtype->visual_id;
	xwm->colormap = xcb_generate_id(xwm->xcb_conn);
	xcb_create_colormap(xwm->xcb_conn,
		XCB_COLORMAP_ALLOC_NONE,
		xwm->colormap,
		xwm->screen->root,
		xwm->visual_id);
}

static void xwm_get_render_format(struct wyo_xwm *xwm) {
	xcb_render_query_pict_formats_cookie_t cookie =
		xcb_render_query_pict_formats(xwm->xcb_conn);
	xcb_render_query_pict_formats_reply_t *reply =
		xcb_render_query_pict_formats_reply(xwm->xcb_conn, cookie, NULL);
	if (!reply) {
		fprintf(stderr, "Did not get any reply from xcb_render_query_pict_formats");
		return;
	}
	xcb_render_pictforminfo_iterator_t iter =
		xcb_render_query_pict_formats_formats_iterator(reply);
	xcb_render_pictforminfo_t *format = NULL;
	while (iter.rem > 0) {
		if (iter.data->depth == 32) {
			format = iter.data;
			break;
		}

		xcb_render_pictforminfo_next(&iter);
	}

	if (format == NULL) {
		fprintf(stderr, "No 32 bit render format");
		free(reply);
		return;
	}

	xwm->render_format_id = format->id;
	free(reply);
}

void xwm_set_cursor(struct wyo_xwm *xwm, struct wlr_buffer *buffer,
		int32_t hotspot_x, int32_t hotspot_y) {
	if (!xwm->render_format_id) {
		fprintf(stderr, "Cannot set xwm cursor: no render format available");
		return;
	}
	if (xwm->cursor) {
		xcb_free_cursor(xwm->xcb_conn, xwm->cursor);
	}

	void *pixels = NULL;
	uint32_t format = DRM_FORMAT_INVALID;
	size_t stride = 0;
	if (!wyo_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ,
			&pixels, &format, &stride)) {
		return;
	}

	if (format != DRM_FORMAT_ARGB8888) {
		wyo_buffer_end_data_ptr_access(buffer);
		fprintf(stderr, "Only ARGB8888 is supported for Xwayland cursors");
		return;
	}
	int depth = 32;

	xcb_pixmap_t pix = xcb_generate_id(xwm->xcb_conn);
	xcb_create_pixmap(xwm->xcb_conn, depth, pix, xwm->screen->root, buffer->width,
		buffer->height);

	xcb_render_picture_t pic = xcb_generate_id(xwm->xcb_conn);
	xcb_render_create_picture(xwm->xcb_conn, pic, pix, xwm->render_format_id,
		0, 0);

	xcb_gcontext_t gc = xcb_generate_id(xwm->xcb_conn);
	xcb_create_gc(xwm->xcb_conn, gc, pix, 0, NULL);

	xcb_put_image(xwm->xcb_conn, XCB_IMAGE_FORMAT_Z_PIXMAP, pix, gc,
		buffer->width, buffer->height, 0, 0, 0, depth, stride * buffer->height,
		pixels);
	xcb_free_gc(xwm->xcb_conn, gc);

	wyo_buffer_end_data_ptr_access(buffer);

	xwm->cursor = xcb_generate_id(xwm->xcb_conn);
	xcb_render_create_cursor(xwm->xcb_conn, xwm->cursor, pic, hotspot_x,
		hotspot_y);
	xcb_free_pixmap(xwm->xcb_conn, pix);
	xcb_render_free_picture(xwm->xcb_conn, pic);

	uint32_t values[] = {xwm->cursor};
	xcb_change_window_attributes(xwm->xcb_conn, xwm->screen->root,
		XCB_CW_CURSOR, values);
	xwm_schedule_flush(xwm);
}

struct wyo_xwm *xwm_create(struct wyo_xwayland *xwayland, int wm_fd) {
	struct wyo_xwm *xwm = calloc(1, sizeof(*xwm));
	if (xwm == NULL) {
		close(wm_fd);
		return NULL;
	}

	xwm->xwayland = xwayland;
	wl_list_init(&xwm->surfaces);
	wl_list_init(&xwm->surfaces_in_stack_order);
	wl_list_init(&xwm->unpaired_surfaces);
	wl_list_init(&xwm->pending_startup_ids);
	wl_list_init(&xwm->seat_drag_source_destroy.link);
	wl_list_init(&xwm->drag_focus_destroy.link);
	wl_list_init(&xwm->drop_focus_destroy.link);

	xwm->ping_timeout = 10000;

	// xcb_connect_to_fd takes ownership of the FD regardless of success/failure
	xwm->xcb_conn = xcb_connect_to_fd(wm_fd, NULL);

	int rc = xcb_connection_has_error(xwm->xcb_conn);
	if (rc) {
		fprintf(stderr, "xcb connect failed: %d", rc);
		xcb_disconnect(xwm->xcb_conn);
		free(xwm);
		return NULL;
	}

#if HAVE_XCB_ERRORS
	if (xcb_errors_context_new(xwm->xcb_conn, &xwm->errors_context)) {
		fprintf(stderr, "Could not allocate error context");
		xwm_destroy(xwm);
		return NULL;
	}
#endif

	xcb_screen_iterator_t screen_iterator =
		xcb_setup_roots_iterator(xcb_get_setup(xwm->xcb_conn));
	xwm->screen = screen_iterator.data;

	struct wl_event_loop *event_loop =
		wl_display_get_event_loop(xwayland->wl_display);
	xwm->event_source = wl_event_loop_add_fd(event_loop, wm_fd,
		WL_EVENT_READABLE, x11_event_handler, xwm);
	wl_event_source_check(xwm->event_source);

	xwm_get_resources(xwm);
	xwm_get_visual_and_colormap(xwm);
	xwm_get_render_format(xwm);

	uint32_t values[] = {
		XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY |
			XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT |
			XCB_EVENT_MASK_PROPERTY_CHANGE,
	};
	xcb_change_window_attributes(xwm->xcb_conn,
		xwm->screen->root,
		XCB_CW_EVENT_MASK,
		values);

	xcb_composite_redirect_subwindows(xwm->xcb_conn,
		xwm->screen->root,
		XCB_COMPOSITE_REDIRECT_MANUAL);

	xcb_atom_t supported[] = {
		xwm->atoms[NET_WM_STATE],
		xwm->atoms[NET_ACTIVE_WINDOW],
		xwm->atoms[NET_CLOSE_WINDOW],
		xwm->atoms[NET_WM_MOVERESIZE],
		xwm->atoms[NET_WM_STATE_FOCUSED],
		xwm->atoms[NET_WM_STATE_MODAL],
		xwm->atoms[NET_WM_STATE_FULLSCREEN],
		xwm->atoms[NET_WM_STATE_MAXIMIZED_VERT],
		xwm->atoms[NET_WM_STATE_MAXIMIZED_HORZ],
		xwm->atoms[NET_WM_STATE_HIDDEN],
		xwm->atoms[NET_WM_STATE_STICKY],
		xwm->atoms[NET_WM_STATE_SHADED],
		xwm->atoms[NET_WM_STATE_SKIP_TASKBAR],
		xwm->atoms[NET_WM_STATE_SKIP_PAGER],
		xwm->atoms[NET_WM_STATE_ABOVE],
		xwm->atoms[NET_WM_STATE_BELOW],
		xwm->atoms[NET_WM_STATE_DEMANDS_ATTENTION],
		xwm->atoms[NET_CLIENT_LIST],
		xwm->atoms[NET_CLIENT_LIST_STACKING],
	};
	xcb_change_property(xwm->xcb_conn,
		XCB_PROP_MODE_REPLACE,
		xwm->screen->root,
		xwm->atoms[NET_SUPPORTED],
		XCB_ATOM_ATOM,
		32,
		sizeof(supported)/sizeof(*supported),
		supported);

	if (xwm->xwayland->server->options.terminate_delay > 0 &&
			xwm->xfixes_major_version >= 6) {
		xcb_xfixes_set_client_disconnect_mode(xwm->xcb_conn,
			XCB_XFIXES_CLIENT_DISCONNECT_FLAGS_TERMINATE);
	}

	xcb_flush(xwm->xcb_conn);

	xwm_set_net_active_window(xwm, XCB_WINDOW_NONE);

	xwm_selection_init(&xwm->clipboard_selection, xwm, xwm->atoms[CLIPBOARD]);
	xwm_selection_init(&xwm->primary_selection, xwm, xwm->atoms[PRIMARY]);
	xwm_selection_init(&xwm->dnd_selection, xwm, xwm->atoms[DND_SELECTION]);

	xwm->compositor_new_surface.notify = handle_compositor_new_surface;
	wl_signal_add(&xwayland->compositor->events.new_surface,
		&xwm->compositor_new_surface);
	xwm->compositor_destroy.notify = handle_compositor_destroy;
	wl_signal_add(&xwayland->compositor->events.destroy,
		&xwm->compositor_destroy);

	xwm->shell_v1_new_surface.notify = handle_shell_v1_new_surface;
	wl_signal_add(&xwayland->shell_v1->events.new_surface,
		&xwm->shell_v1_new_surface);
	xwm->shell_v1_destroy.notify = handle_shell_v1_destroy;
	wl_signal_add(&xwayland->shell_v1->events.destroy,
		&xwm->shell_v1_destroy);

	xwm_create_wm_window(xwm);
	xwm_create_no_focus_window(xwm);

	xcb_flush(xwm->xcb_conn);

	return xwm;
}

void wyo_xwayland_surface_set_withdrawn(struct wyo_xwayland_surface *surface,
		bool withdrawn) {
	surface->withdrawn = withdrawn;
	xsurface_set_wm_state(surface);
	xsurface_set_net_wm_state(surface);
	xwm_schedule_flush(surface->xwm);
}

void wyo_xwayland_surface_set_minimized(struct wyo_xwayland_surface *surface,
		bool minimized) {
	surface->minimized = minimized;
	xsurface_set_wm_state(surface);
	xsurface_set_net_wm_state(surface);
	xwm_schedule_flush(surface->xwm);
}

void wyo_xwayland_surface_set_maximized(struct wyo_xwayland_surface *surface,
		bool maximized_horz, bool maximized_vert) {
	surface->maximized_horz = maximized_horz;
	surface->maximized_vert = maximized_vert;
	xsurface_set_net_wm_state(surface);
	xwm_schedule_flush(surface->xwm);
}

void wyo_xwayland_surface_set_fullscreen(struct wyo_xwayland_surface *surface,
		bool fullscreen) {
	surface->fullscreen = fullscreen;
	xsurface_set_net_wm_state(surface);
	xwm_schedule_flush(surface->xwm);
}

void wyo_xwayland_surface_set_sticky(struct wyo_xwayland_surface *surface, bool sticky) {
	surface->sticky = sticky;
	xsurface_set_net_wm_state(surface);
	xwm_schedule_flush(surface->xwm);
}

void wyo_xwayland_surface_set_shaded(struct wyo_xwayland_surface *surface, bool shaded) {
	surface->shaded = shaded;
	xsurface_set_net_wm_state(surface);
	xwm_schedule_flush(surface->xwm);
}

void wyo_xwayland_surface_set_skip_taskbar(struct wyo_xwayland_surface *surface,
		bool skip_taskbar) {
	surface->skip_taskbar = skip_taskbar;
	xsurface_set_net_wm_state(surface);
	xwm_schedule_flush(surface->xwm);
}

void wyo_xwayland_surface_set_skip_pager(struct wyo_xwayland_surface *surface,
		bool skip_pager) {
	surface->skip_pager = skip_pager;
	xsurface_set_net_wm_state(surface);
	xwm_schedule_flush(surface->xwm);
}

void wyo_xwayland_surface_set_above(struct wyo_xwayland_surface *surface, bool above) {
	surface->above = above;
	xsurface_set_net_wm_state(surface);
	xwm_schedule_flush(surface->xwm);
}

void wyo_xwayland_surface_set_below(struct wyo_xwayland_surface *surface, bool below) {
	surface->below = below;
	xsurface_set_net_wm_state(surface);
	xwm_schedule_flush(surface->xwm);
}

void wyo_xwayland_surface_set_demands_attention(struct wyo_xwayland_surface *surface,
		bool demands_attention) {
	surface->demands_attention = demands_attention;
	xsurface_set_net_wm_state(surface);
	xwm_schedule_flush(surface->xwm);
}

bool xwm_atoms_contains(struct wyo_xwm *xwm, xcb_atom_t *atoms,
		size_t num_atoms, enum atom_name needle) {
	xcb_atom_t atom = xwm->atoms[needle];

	for (size_t i = 0; i < num_atoms; ++i) {
		if (atom == atoms[i]) {
			return true;
		}
	}

	return false;
}

void wyo_xwayland_surface_ping(struct wyo_xwayland_surface *surface) {
	xcb_client_message_data_t data = { 0 };
	data.data32[0] = surface->xwm->atoms[NET_WM_PING];
	data.data32[1] = XCB_CURRENT_TIME;
	data.data32[2] = surface->window_id;

	xwm_send_wm_message(surface, &data, XCB_EVENT_MASK_NO_EVENT);

	wl_event_source_timer_update(surface->ping_timer,
		surface->xwm->ping_timeout);
	surface->pinging = true;
}

bool wyo_xwayland_surface_has_window_type(
		const struct wyo_xwayland_surface *xsurface,
		enum wyo_xwayland_net_wm_window_type window_type) {
	static const enum atom_name atom_names[] = {
		[WYO_XWAYLAND_NET_WM_WINDOW_TYPE_DESKTOP]       = NET_WM_WINDOW_TYPE_DESKTOP,
		[WYO_XWAYLAND_NET_WM_WINDOW_TYPE_DOCK]          = NET_WM_WINDOW_TYPE_DOCK,
		[WYO_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLBAR]       = NET_WM_WINDOW_TYPE_TOOLBAR,
		[WYO_XWAYLAND_NET_WM_WINDOW_TYPE_MENU]          = NET_WM_WINDOW_TYPE_MENU,
		[WYO_XWAYLAND_NET_WM_WINDOW_TYPE_UTILITY]       = NET_WM_WINDOW_TYPE_UTILITY,
		[WYO_XWAYLAND_NET_WM_WINDOW_TYPE_SPLASH]        = NET_WM_WINDOW_TYPE_SPLASH,
		[WYO_XWAYLAND_NET_WM_WINDOW_TYPE_DIALOG]        = NET_WM_WINDOW_TYPE_DIALOG,
		[WYO_XWAYLAND_NET_WM_WINDOW_TYPE_DROPDOWN_MENU] = NET_WM_WINDOW_TYPE_DROPDOWN_MENU,
		[WYO_XWAYLAND_NET_WM_WINDOW_TYPE_POPUP_MENU]    = NET_WM_WINDOW_TYPE_POPUP_MENU,
		[WYO_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLTIP]       = NET_WM_WINDOW_TYPE_TOOLTIP,
		[WYO_XWAYLAND_NET_WM_WINDOW_TYPE_NOTIFICATION]  = NET_WM_WINDOW_TYPE_NOTIFICATION,
		[WYO_XWAYLAND_NET_WM_WINDOW_TYPE_COMBO]         = NET_WM_WINDOW_TYPE_COMBO,
		[WYO_XWAYLAND_NET_WM_WINDOW_TYPE_DND]           = NET_WM_WINDOW_TYPE_DND,
		[WYO_XWAYLAND_NET_WM_WINDOW_TYPE_NORMAL]        = NET_WM_WINDOW_TYPE_NORMAL,
	};

	if (window_type >= 0 && window_type < sizeof(atom_names) / sizeof(atom_names[0])) {
		return xwm_atoms_contains(xsurface->xwm, xsurface->window_type,
			xsurface->window_type_len, atom_names[window_type]);
	}

	return false;
}

bool wyo_xwayland_surface_override_redirect_wants_focus(
		const struct wyo_xwayland_surface *xsurface) {
	static const enum atom_name needles[] = {
		NET_WM_WINDOW_TYPE_COMBO,
		NET_WM_WINDOW_TYPE_DND,
		NET_WM_WINDOW_TYPE_DROPDOWN_MENU,
		NET_WM_WINDOW_TYPE_MENU,
		NET_WM_WINDOW_TYPE_NOTIFICATION,
		NET_WM_WINDOW_TYPE_POPUP_MENU,
		NET_WM_WINDOW_TYPE_SPLASH,
		NET_WM_WINDOW_TYPE_DESKTOP,
		NET_WM_WINDOW_TYPE_TOOLTIP,
		NET_WM_WINDOW_TYPE_UTILITY,
	};

	for (size_t i = 0; i < sizeof(needles) / sizeof(needles[0]); ++i) {
		if (xwm_atoms_contains(xsurface->xwm, xsurface->window_type,
				xsurface->window_type_len, needles[i])) {
			return false;
		}
	}

	return true;
}

enum wyo_xwayland_icccm_input_model wyo_xwayland_surface_icccm_input_model(
		const struct wyo_xwayland_surface *xsurface) {
	bool take_focus = xwm_atoms_contains(xsurface->xwm,
		xsurface->protocols, xsurface->protocols_len,
		WM_TAKE_FOCUS);

	if (!xsurface->hints || xsurface->hints->input) {
		if (take_focus) {
			return WYO_ICCCM_INPUT_MODEL_LOCAL;
		}
		return WYO_ICCCM_INPUT_MODEL_PASSIVE;
	} else {
		if (take_focus) {
			return WYO_ICCCM_INPUT_MODEL_GLOBAL;
		}
	}
	return WYO_ICCCM_INPUT_MODEL_NONE;
}

void wyo_xwayland_set_workareas(struct wyo_xwayland *wyo_xwayland,
		const struct wlr_box *workareas, size_t num_workareas) {
	uint32_t *data = malloc(4 * sizeof(uint32_t) * num_workareas);
	if (!data) {
		return;
	}

	for (size_t i = 0; i < num_workareas; i++) {
		data[4 * i] = workareas[i].x;
		data[4 * i + 1] = workareas[i].y;
		data[4 * i + 2] = workareas[i].width;
		data[4 * i + 3] = workareas[i].height;
	}

	struct wyo_xwm *xwm = wyo_xwayland->xwm;
	xcb_change_property(xwm->xcb_conn, XCB_PROP_MODE_REPLACE,
			xwm->screen->root, xwm->atoms[NET_WORKAREA],
			XCB_ATOM_CARDINAL, 32, 4 * num_workareas, data);
	free(data);
}

xcb_connection_t *wyo_xwayland_get_xwm_connection(
	struct wyo_xwayland *wyo_xwayland) {
	return wyo_xwayland->xwm ? wyo_xwayland->xwm->xcb_conn : NULL;
}

void xwm_schedule_flush(struct wyo_xwm *xwm) {
	struct pollfd pollfd = {
		.fd = xcb_get_file_descriptor(xwm->xcb_conn),
		.events = POLLOUT,
	};
	if (poll(&pollfd, 1, 0) < 0) {
		fprintf(stderr, "poll() failed");
		return;
	}

	// If we can write immediately, do so
	if (pollfd.revents & POLLOUT) {
		xcb_flush(xwm->xcb_conn);
		return;
	}

	wl_event_source_fd_update(xwm->event_source, WL_EVENT_READABLE | WL_EVENT_WRITABLE);
}

void xwm_selection_transfer_remove_event_source(
		struct wyo_xwm_selection_transfer *transfer) {
	if (transfer->event_source != NULL) {
		wl_event_source_remove(transfer->event_source);
		transfer->event_source = NULL;
	}
}

void xwm_selection_transfer_close_wl_client_fd(
		struct wyo_xwm_selection_transfer *transfer) {
	if (transfer->wl_client_fd >= 0) {
		close(transfer->wl_client_fd);
		transfer->wl_client_fd = -1;
	}
}

void xwm_selection_transfer_destroy_property_reply(
		struct wyo_xwm_selection_transfer *transfer) {
	free(transfer->property_reply);
	transfer->property_reply = NULL;
}

void xwm_selection_transfer_init(struct wyo_xwm_selection_transfer *transfer,
		struct wyo_xwm_selection *selection) {
	*transfer = (struct wyo_xwm_selection_transfer){
		.selection = selection,
		.wl_client_fd = -1,
	};
}

void xwm_selection_transfer_destroy(
		struct wyo_xwm_selection_transfer *transfer) {
	if (!transfer) {
		return;
	}

	xwm_selection_transfer_destroy_property_reply(transfer);
	xwm_selection_transfer_remove_event_source(transfer);
	xwm_selection_transfer_close_wl_client_fd(transfer);

	if (transfer->incoming_window) {
		struct wyo_xwm *xwm = transfer->selection->xwm;
		xcb_destroy_window(xwm->xcb_conn, transfer->incoming_window);
		xwm_schedule_flush(xwm);
	}

	wl_list_remove(&transfer->link);
	free(transfer);
}

xcb_atom_t xwm_mime_type_to_atom(struct wyo_xwm *xwm, char *mime_type) {
	if (strcmp(mime_type, "text/plain;charset=utf-8") == 0) {
		return xwm->atoms[UTF8_STRING];
	} else if (strcmp(mime_type, "text/plain") == 0) {
		return xwm->atoms[TEXT];
	}

	xcb_intern_atom_cookie_t cookie =
		xcb_intern_atom(xwm->xcb_conn, 0, strlen(mime_type), mime_type);
	xcb_intern_atom_reply_t *reply =
		xcb_intern_atom_reply(xwm->xcb_conn, cookie, NULL);
	if (reply == NULL) {
		return XCB_ATOM_NONE;
	}
	xcb_atom_t atom = reply->atom;
	free(reply);
	return atom;
}

char *xwm_mime_type_from_atom(struct wyo_xwm *xwm, xcb_atom_t atom) {
	if (atom == xwm->atoms[UTF8_STRING]) {
		return strdup("text/plain;charset=utf-8");
	} else if (atom == xwm->atoms[TEXT]) {
		return strdup("text/plain");
	} else {
		return xwm_get_atom_name(xwm, atom);
	}
}

struct wyo_xwm_selection *xwm_get_selection(struct wyo_xwm *xwm,
		xcb_atom_t selection_atom) {
	if (selection_atom == xwm->atoms[CLIPBOARD]) {
		return &xwm->clipboard_selection;
	} else if (selection_atom == xwm->atoms[PRIMARY]) {
		return &xwm->primary_selection;
	} else if (selection_atom == xwm->atoms[DND_SELECTION]) {
		return &xwm->dnd_selection;
	} else {
		return NULL;
	}
}

static int xwm_handle_selection_property_notify(struct wyo_xwm *xwm,
		xcb_property_notify_event_t *event) {
	struct wyo_xwm_selection *selections[] = {
		&xwm->clipboard_selection,
		&xwm->primary_selection,
		&xwm->dnd_selection,
	};

	for (size_t i = 0; i < sizeof(selections)/sizeof(selections[0]); ++i) {
		struct wyo_xwm_selection *selection = selections[i];

		if (event->state == XCB_PROPERTY_NEW_VALUE &&
				event->atom == xwm->atoms[WL_SELECTION]) {
			struct wyo_xwm_selection_transfer *transfer =
				xwm_selection_find_incoming_transfer_by_window(selection,
						event->window);
			if (transfer) {
				if (transfer->incr) {
					xwm_get_incr_chunk(transfer);
				}

				return 1;
			}
		}

		struct wyo_xwm_selection_transfer *outgoing;
		wl_list_for_each(outgoing, &selection->outgoing, link) {
			if (event->window == outgoing->request.requestor) {
				if (event->state == XCB_PROPERTY_DELETE &&
						event->atom == outgoing->request.property &&
						outgoing->incr) {
					xwm_send_incr_chunk(outgoing);
				}
				return 1;
			}
		}
	}

	return 0;
}

int xwm_handle_selection_event(struct wyo_xwm *xwm,
		xcb_generic_event_t *event) {
	if (xwm->seat == NULL) {
		fprintf(stderr, "not handling selection events: "
			"no seat assigned to xwayland");
		return 0;
	}

	switch (event->response_type & XCB_EVENT_RESPONSE_TYPE_MASK) {
	case XCB_SELECTION_NOTIFY:
		xwm_handle_selection_notify(xwm, (xcb_selection_notify_event_t *)event);
		return 1;
	case XCB_PROPERTY_NOTIFY:
		return xwm_handle_selection_property_notify(xwm,
			(xcb_property_notify_event_t *)event);
	case XCB_SELECTION_REQUEST:
		xwm_handle_selection_request(xwm,
			(xcb_selection_request_event_t *)event);
		return 1;
	}

	switch (event->response_type - xwm->xfixes->first_event) {
	case XCB_XFIXES_SELECTION_NOTIFY:
		// an X11 window has copied something to the clipboard
		return xwm_handle_xfixes_selection_notify(xwm,
			(xcb_xfixes_selection_notify_event_t *)event);
	}

	return 0;
}

void xwm_selection_init(struct wyo_xwm_selection *selection,
		struct wyo_xwm *xwm, xcb_atom_t atom) {
	*selection = (struct wyo_xwm_selection){
		.xwm = xwm,
		.atom = atom,
		.window = xcb_generate_id(xwm->xcb_conn),
	};
	wl_list_init(&selection->incoming);
	wl_list_init(&selection->outgoing);

	if (atom == xwm->atoms[DND_SELECTION]) {
		xcb_create_window(
			xwm->xcb_conn,
			XCB_COPY_FROM_PARENT,
			selection->window,
			xwm->screen->root,
			0, 0,
			8192, 8192,
			0,
			XCB_WINDOW_CLASS_INPUT_ONLY,
			xwm->screen->root_visual,
			XCB_CW_EVENT_MASK,
			(uint32_t[]){
				XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE
			}
		);

		xcb_change_property(
			xwm->xcb_conn,
			XCB_PROP_MODE_REPLACE,
			selection->window,
			xwm->atoms[DND_AWARE],
			XCB_ATOM_ATOM,
			32, // format
			1,
			&(uint32_t){XDND_VERSION}
		);
	} else {
		xcb_create_window(
			xwm->xcb_conn,
			XCB_COPY_FROM_PARENT,
			selection->window,
			xwm->screen->root,
			0, 0,
			10, 10,
			0,
			XCB_WINDOW_CLASS_INPUT_OUTPUT,
			xwm->screen->root_visual,
			XCB_CW_EVENT_MASK,
			(uint32_t[]){
				XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE
			}
		);

		if (atom == xwm->atoms[CLIPBOARD]) {
			xcb_set_selection_owner(xwm->xcb_conn, selection->window,
				xwm->atoms[CLIPBOARD_MANAGER], XCB_TIME_CURRENT_TIME);
		} else {
			assert(atom == xwm->atoms[PRIMARY]);
		}
	}

	uint32_t mask =
		XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER |
		XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY |
		XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE;
	xcb_xfixes_select_selection_input(xwm->xcb_conn, selection->window,
		selection->atom, mask);
}

void xwm_selection_finish(struct wyo_xwm_selection *selection) {
	if (!selection) {
		return;
	}

	struct wyo_xwm_selection_transfer *outgoing, *tmp;
	wl_list_for_each_safe(outgoing, tmp, &selection->outgoing, link) {
		fprintf(stderr, "destroyed pending transfer %p", outgoing);
		xwm_selection_transfer_destroy_outgoing(outgoing);
	}

	struct wyo_xwm_selection_transfer *incoming;
	wl_list_for_each_safe(incoming, tmp, &selection->incoming, link) {
		xwm_selection_transfer_destroy(incoming);
	}

	xcb_destroy_window(selection->xwm->xcb_conn, selection->window);
}

static void xwm_selection_set_owner(struct wyo_xwm_selection *selection,
		bool set) {
	if (set) {
		xcb_set_selection_owner(selection->xwm->xcb_conn,
			selection->window,
			selection->atom,
			XCB_TIME_CURRENT_TIME);
		xwm_schedule_flush(selection->xwm);
	} else {
		if (selection->owner == selection->window) {
			xcb_set_selection_owner(selection->xwm->xcb_conn,
				XCB_WINDOW_NONE,
				selection->atom,
				selection->timestamp);
			xwm_schedule_flush(selection->xwm);
		}
	}
}

static void handle_seat_set_selection(struct wl_listener *listener,
		void *data) {
	struct wlr_seat *seat = data;
	struct wyo_xwm *xwm =
		wl_container_of(listener, xwm, seat_set_selection);
	struct wyo_data_source *source = (struct wyo_data_source *)seat->selection_source;

	if (source != NULL && data_source_is_xwayland((struct wyo_data_source *)source)) {
		return;
	}

	xwm_selection_set_owner(&xwm->clipboard_selection, source != NULL);
}

static void handle_seat_set_primary_selection(struct wl_listener *listener,
		void *data) {
	struct wlr_seat *seat = data;
	struct wyo_xwm *xwm =
		wl_container_of(listener, xwm, seat_set_primary_selection);
	struct wyo_primary_selection_source *source =
		(struct wyo_primary_selection_source *)seat->primary_selection_source;

	if (source != NULL && primary_selection_source_is_xwayland((struct wyo_primary_selection_source *)source)) {
		return;
	}

	xwm_selection_set_owner(&xwm->primary_selection, source != NULL);
}

static void seat_handle_start_drag(struct wl_listener *listener, void *data) {
	struct wyo_xwm *xwm = wl_container_of(listener, xwm, seat_start_drag);
	struct wyo_drag *drag = data;

	xwm_selection_set_owner(&xwm->dnd_selection, drag != NULL);
	xwm_seat_handle_start_drag(xwm, drag);
}

void xwm_set_seat(struct wyo_xwm *xwm, struct wlr_seat *seat) {
	if (xwm->seat != NULL) {
		wl_list_remove(&xwm->seat_set_selection.link);
		wl_list_remove(&xwm->seat_set_primary_selection.link);
		wl_list_remove(&xwm->seat_start_drag.link);
		xwm->seat = NULL;
	}

	if (seat == NULL) {
		return;
	}

	xwm->seat = seat;

	wl_signal_add(&seat->events.set_selection, &xwm->seat_set_selection);
	xwm->seat_set_selection.notify = handle_seat_set_selection;
	wl_signal_add(&seat->events.set_primary_selection,
		&xwm->seat_set_primary_selection);
	xwm->seat_set_primary_selection.notify = handle_seat_set_primary_selection;
	wl_signal_add(&seat->events.start_drag, &xwm->seat_start_drag);
	xwm->seat_start_drag.notify = seat_handle_start_drag;

	handle_seat_set_selection(&xwm->seat_set_selection, seat);
	handle_seat_set_primary_selection(&xwm->seat_set_primary_selection, seat);
}

static struct wyo_xwm_selection_transfer *
xwm_selection_transfer_create_incoming(struct wyo_xwm_selection *selection) {
	struct wyo_xwm_selection_transfer *transfer = calloc(1, sizeof(*transfer));
	if (!transfer) {
		return NULL;
	}

	xwm_selection_transfer_init(transfer, selection);

	wl_list_insert(&selection->incoming, &transfer->link);

	struct wyo_xwm *xwm = selection->xwm;
	transfer->incoming_window = xcb_generate_id(xwm->xcb_conn);
	xcb_create_window(
		xwm->xcb_conn,
		XCB_COPY_FROM_PARENT,
		transfer->incoming_window,
		xwm->screen->root,
		0, 0,
		10, 10,
		0,
		XCB_WINDOW_CLASS_INPUT_OUTPUT,
		xwm->screen->root_visual,
		XCB_CW_EVENT_MASK, (uint32_t[]){
			XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE
		}
	);
	xwm_schedule_flush(xwm);

	return transfer;
}

struct wyo_xwm_selection_transfer *
xwm_selection_find_incoming_transfer_by_window(
		struct wyo_xwm_selection *selection, xcb_window_t window) {
	struct wyo_xwm_selection_transfer *transfer;
	wl_list_for_each(transfer, &selection->incoming, link) {
		if (transfer->incoming_window == window) {
			return transfer;
		}
	}

	return NULL;
}

static bool xwm_selection_transfer_get_incoming_selection_property(
		struct wyo_xwm_selection_transfer *transfer, bool delete) {
	struct wyo_xwm *xwm = transfer->selection->xwm;

	xcb_get_property_cookie_t cookie = xcb_get_property(
		xwm->xcb_conn,
		delete,
		transfer->incoming_window,
		xwm->atoms[WL_SELECTION],
		XCB_GET_PROPERTY_TYPE_ANY,
		0, // offset
		0x1fffffff // length
	);

	transfer->property_start = 0;
	transfer->property_reply =
		xcb_get_property_reply(xwm->xcb_conn, cookie, NULL);

	if (!transfer->property_reply) {
		fprintf(stderr, "cannot get selection property");
		return false;
	}

	return true;
}

static void xwm_notify_ready_for_next_incr_chunk(
		struct wyo_xwm_selection_transfer *transfer) {
	struct wyo_xwm *xwm = transfer->selection->xwm;
	assert(transfer->incr);

	fprintf(stderr, "deleting property");
	xcb_delete_property(xwm->xcb_conn, transfer->incoming_window,
		xwm->atoms[WL_SELECTION]);
	xwm_schedule_flush(xwm);

	xwm_selection_transfer_remove_event_source(transfer);
	xwm_selection_transfer_destroy_property_reply(transfer);
}

/**
 * Write the X11 selection to a Wayland client. Returns a nonzero value if the
 * Wayland client might become writeable again in the future.
 */
static int write_selection_property_to_wl_client(int fd, uint32_t mask,
		void *data) {
	struct wyo_xwm_selection_transfer *transfer = data;

	const char *property = xcb_get_property_value(transfer->property_reply);
	int remainder = xcb_get_property_value_length(transfer->property_reply) -
		transfer->property_start;

	ssize_t len = write(fd, property + transfer->property_start, remainder);
	if (len == -1) {
		fprintf(stderr, "write error to target fd %d", fd);
		xwm_selection_transfer_destroy(transfer);
		return 0;
	}

	fprintf(stderr,
		"wrote %zd (total %zd, remaining %d) of %d bytes to fd %d",
		len, transfer->property_start + len, remainder,
		xcb_get_property_value_length(transfer->property_reply), fd);

	if (len < remainder) {
		transfer->property_start += len;
		return 1;
	} else if (transfer->incr) {
		xwm_notify_ready_for_next_incr_chunk(transfer);
	} else {
		fprintf(stderr, "transfer complete");
		xwm_selection_transfer_destroy(transfer);
	}

	return 0;
}

static void xwm_write_selection_property_to_wl_client(
		struct wyo_xwm_selection_transfer *transfer) {
	if (transfer->incr && transfer->wl_client_fd < 0) {
		// Wayland client closed its pipe prematurely before the X11 client finished
		// its incremental transfer. Continue draining the X11 client.
		xwm_notify_ready_for_next_incr_chunk(transfer);
		return;
	}

	bool wl_client_finished_consuming = !write_selection_property_to_wl_client(
			transfer->wl_client_fd, WL_EVENT_WRITABLE, transfer);
	if (!wl_client_finished_consuming) {
		// Wrote out part of the property to the Wayland client, but the client was
		// unable to accept all of it. Schedule an event to asynchronously complete
		// the transfer.
		struct wl_event_loop *loop =
			wl_display_get_event_loop(transfer->selection->xwm->xwayland->wl_display);
		transfer->event_source = wl_event_loop_add_fd(loop,
			transfer->wl_client_fd, WL_EVENT_WRITABLE,
			write_selection_property_to_wl_client, transfer);
	}
}

void xwm_get_incr_chunk(struct wyo_xwm_selection_transfer *transfer) {
	fprintf(stderr, "xwm_get_incr_chunk");

	if (transfer->property_reply) {
		fprintf(stderr, "X11 client offered a new property before we deleted");
		return;
	}

	if (!xwm_selection_transfer_get_incoming_selection_property(transfer, false)) {
		return;
	}

	if (xcb_get_property_value_length(transfer->property_reply) > 0) {
		xwm_write_selection_property_to_wl_client(transfer);
	} else {
		fprintf(stderr, "incremental transfer complete");
		xwm_selection_transfer_destroy(transfer);
	}
}

static void xwm_selection_transfer_get_data(
		struct wyo_xwm_selection_transfer *transfer) {
	struct wyo_xwm *xwm = transfer->selection->xwm;

	if (!xwm_selection_transfer_get_incoming_selection_property(transfer, true)) {
		return;
	}

	if (transfer->property_reply->type == xwm->atoms[INCR]) {
		transfer->incr = true;
		xwm_selection_transfer_destroy_property_reply(transfer);
	} else {
		// Reply's ownership is transferred to wm, which is responsible for freeing
		// it.
		xwm_write_selection_property_to_wl_client(transfer);
	}
}

static void source_send(struct wyo_xwm_selection *selection,
		struct wl_array *mime_types, struct wl_array *mime_types_atoms,
		const char *requested_mime_type, int fd) {
	struct wyo_xwm *xwm = selection->xwm;

	xcb_atom_t *atoms = mime_types_atoms->data;
	bool found = false;
	xcb_atom_t mime_type_atom;
	char **mime_type_ptr;
	size_t i = 0;
	wl_array_for_each(mime_type_ptr, mime_types) {
		char *mime_type = *mime_type_ptr;
		if (strcmp(mime_type, requested_mime_type) == 0) {
			found = true;
			mime_type_atom = atoms[i];
			break;
		}
		++i;
	}
	if (!found) {
		fprintf(stderr, "Cannot send X11 selection to Wayland: "
			"unsupported MIME type");
		close(fd);
		return;
	}

	struct wyo_xwm_selection_transfer *transfer =
		xwm_selection_transfer_create_incoming(selection);
	if (!transfer) {
		fprintf(stderr, "Cannot create transfer");
		close(fd);
		return;
	}

	xcb_convert_selection(xwm->xcb_conn,
		transfer->incoming_window,
		selection->atom,
		mime_type_atom,
		xwm->atoms[WL_SELECTION],
		XCB_TIME_CURRENT_TIME);

	xwm_schedule_flush(xwm);

	fcntl(fd, F_SETFL, O_WRONLY | O_NONBLOCK);
	transfer->wl_client_fd = fd;
}

struct x11_data_source {
	struct wyo_data_source base;
	struct wyo_xwm_selection *selection;
	struct wl_array mime_types_atoms;
};

static const struct wyo_data_source_impl data_source_impl;

bool data_source_is_xwayland(
		struct wyo_data_source *wlr_source) {
	return wlr_source->impl == &data_source_impl;
}

static struct x11_data_source *data_source_from_wyo_data_source(
		struct wyo_data_source *wlr_source) {
	assert(data_source_is_xwayland(wlr_source));
	struct x11_data_source *source = wl_container_of(wlr_source, source, base);
	return source;
}

static void data_source_send(struct wyo_data_source *wlr_source,
		const char *mime_type, int32_t fd) {
	struct x11_data_source *source =
		data_source_from_wyo_data_source(wlr_source);
	struct wyo_xwm_selection *selection = source->selection;

	source_send(selection, &wlr_source->mime_types, &source->mime_types_atoms,
		mime_type, fd);
}

static void data_source_destroy(struct wyo_data_source *wlr_source) {
	struct x11_data_source *source =
		data_source_from_wyo_data_source(wlr_source);
	wl_array_release(&source->mime_types_atoms);
	free(source);
}

static const struct wyo_data_source_impl data_source_impl = {
	.send = data_source_send,
	.destroy = data_source_destroy,
};

struct x11_primary_selection_source {
	struct wyo_primary_selection_source base;
	struct wyo_xwm_selection *selection;
	struct wl_array mime_types_atoms;
};

static const struct wyo_primary_selection_source_impl
	primary_selection_source_impl;

bool primary_selection_source_is_xwayland(
		struct wyo_primary_selection_source *wlr_source) {
	return wlr_source->impl == &primary_selection_source_impl;
}

static void primary_selection_source_send(
		struct wyo_primary_selection_source *wlr_source,
		const char *mime_type, int fd) {
	struct x11_primary_selection_source *source = wl_container_of(wlr_source, source, base);
	struct wyo_xwm_selection *selection = source->selection;

	source_send(selection, &wlr_source->mime_types, &source->mime_types_atoms,
		mime_type, fd);
}

static void primary_selection_source_destroy(
		struct wyo_primary_selection_source *wlr_source) {
	struct x11_primary_selection_source *source = wl_container_of(wlr_source, source, base);
	wl_array_release(&source->mime_types_atoms);
	free(source);
}

static const struct wyo_primary_selection_source_impl
		primary_selection_source_impl = {
	.send = primary_selection_source_send,
	.destroy = primary_selection_source_destroy,
};

static bool source_get_targets(struct wyo_xwm_selection *selection,
		struct wl_array *mime_types, struct wl_array *mime_types_atoms) {
	struct wyo_xwm *xwm = selection->xwm;

	xcb_get_property_cookie_t cookie = xcb_get_property(xwm->xcb_conn,
		1, // delete
		selection->window,
		xwm->atoms[WL_SELECTION],
		XCB_GET_PROPERTY_TYPE_ANY,
		0, // offset
		4096 // length
	);

	xcb_get_property_reply_t *reply =
		xcb_get_property_reply(xwm->xcb_conn, cookie, NULL);
	if (reply == NULL) {
		return false;
	}

	if (reply->type != XCB_ATOM_ATOM) {
		free(reply);
		return false;
	}

	const xcb_atom_t *value = xcb_get_property_value(reply);
	uint32_t value_len = xcb_get_property_value_length(reply) / sizeof(value[0]);
	for (uint32_t i = 0; i < value_len; i++) {
		char *mime_type = NULL;

		if (value[i] == xwm->atoms[UTF8_STRING]) {
			mime_type = strdup("text/plain;charset=utf-8");
		} else if (value[i] == xwm->atoms[TEXT]) {
			mime_type = strdup("text/plain");
		} else if (value[i] != xwm->atoms[TARGETS] &&
				value[i] != xwm->atoms[TIMESTAMP]) {
			xcb_get_atom_name_cookie_t name_cookie =
				xcb_get_atom_name(xwm->xcb_conn, value[i]);
			xcb_get_atom_name_reply_t *name_reply =
				xcb_get_atom_name_reply(xwm->xcb_conn, name_cookie, NULL);
			if (name_reply == NULL) {
				continue;
			}
			size_t len = xcb_get_atom_name_name_length(name_reply);
			char *name = xcb_get_atom_name_name(name_reply); // not a C string
			if (memchr(name, '/', len) != NULL) {
				mime_type = malloc((len + 1) * sizeof(char));
				if (mime_type == NULL) {
					free(name_reply);
					continue;
				}
				memcpy(mime_type, name, len);
				mime_type[len] = '\0';
			}
			free(name_reply);
		}

		if (mime_type != NULL) {
			char **mime_type_ptr =
				wl_array_add(mime_types, sizeof(*mime_type_ptr));
			if (mime_type_ptr == NULL) {
				free(mime_type);
				break;
			}

			xcb_atom_t *atom_ptr =
				wl_array_add(mime_types_atoms, sizeof(*atom_ptr));
			if (atom_ptr == NULL) {
				mime_types->size -= sizeof(*mime_type_ptr);
				free(mime_type);
				break;
			}
			*mime_type_ptr = mime_type;
			*atom_ptr = value[i];
		}
	}

	free(reply);
	return true;
}

static void xwm_selection_get_targets(struct wyo_xwm_selection *selection) {
	// set the wayland selection to the X11 selection
	struct wyo_xwm *xwm = selection->xwm;

	if (selection == &xwm->clipboard_selection) {
		struct x11_data_source *source = calloc(1, sizeof(*source));
		if (source == NULL) {
			return;
		}
		wyo_data_source_init(&source->base, &data_source_impl);

		source->selection = selection;
		wl_array_init(&source->mime_types_atoms);

		bool ok = source_get_targets(selection, &source->base.mime_types,
			&source->mime_types_atoms);
		if (ok) {
			wyo_seat_request_set_selection((struct wyo_seat *)xwm->seat, NULL, &source->base,
				wl_display_next_serial(xwm->xwayland->wl_display));
		} else {
			wyo_data_source_destroy(&source->base);
		}
	} else if (selection == &xwm->primary_selection) {
		struct x11_primary_selection_source *source = calloc(1, sizeof(*source));
		if (source == NULL) {
			return;
		}
		wyo_primary_selection_source_init(&source->base,
			&primary_selection_source_impl);

		source->selection = selection;
		wl_array_init(&source->mime_types_atoms);

		bool ok = source_get_targets(selection, &source->base.mime_types,
			&source->mime_types_atoms);
		if (ok) {
			wyo_seat_set_primary_selection((struct wyo_seat *)xwm->seat, &source->base,
				wl_display_next_serial(xwm->xwayland->wl_display));
		} else {
			wyo_primary_selection_source_destroy(&source->base);
		}
	} else if (selection == &xwm->dnd_selection) {
		// TODO
	}
}

void xwm_handle_selection_notify(struct wyo_xwm *xwm,
		xcb_selection_notify_event_t *event) {
	fprintf(stderr, "XCB_SELECTION_NOTIFY (selection=%u, property=%u, target=%u)",
		event->selection, event->property,
		event->target);

	struct wyo_xwm_selection *selection =
		xwm_get_selection(xwm, event->selection);
	if (selection == NULL) {
		return;
	}

	struct wyo_xwm_selection_transfer *transfer =
		xwm_selection_find_incoming_transfer_by_window(selection, event->requestor);

	if (event->property == XCB_ATOM_NONE) {
		if (transfer) {
			fprintf(stderr, "convert selection failed");
			xwm_selection_transfer_destroy(transfer);
		}
	} else if (event->target == xwm->atoms[TARGETS]) {
		// No xwayland surface focused, deny access to clipboard
		if (xwm->focus_surface == NULL) {
			fprintf(stderr, "denying write access to clipboard: "
				"no xwayland surface focused");
			return;
		}

		// This sets the Wayland clipboard (by calling wyo_seat_set_selection)
		xwm_selection_get_targets(selection);
	} else if (transfer) {
		xwm_selection_transfer_get_data(transfer);
	}
}

int xwm_handle_xfixes_selection_notify(struct wyo_xwm *xwm,
		xcb_xfixes_selection_notify_event_t *event) {
	fprintf(stderr, "XCB_XFIXES_SELECTION_NOTIFY (selection=%u, owner=%u)",
		event->selection, event->owner);

	struct wyo_xwm_selection *selection =
		xwm_get_selection(xwm, event->selection);
	if (selection == NULL) {
		return 0;
	}

	if (event->owner == XCB_WINDOW_NONE) {
		if (selection->owner != selection->window) {
			// A real X client selection went away, not our proxy selection
			if (selection == &xwm->clipboard_selection) {
				wyo_seat_request_set_selection((struct wyo_seat *)xwm->seat, NULL, NULL,
					wl_display_next_serial(xwm->xwayland->wl_display));
			} else if (selection == &xwm->primary_selection) {
				wyo_seat_request_set_primary_selection((struct wyo_seat *)xwm->seat, NULL, NULL,
					wl_display_next_serial(xwm->xwayland->wl_display));
			} else if (selection == &xwm->dnd_selection) {
				// TODO: DND
			} else {
				fprintf(stderr, "X11 selection has been cleared, but cannot "
					"clear Wayland selection");
			}
		}

		selection->owner = XCB_WINDOW_NONE;
		return 1;
	}

	if (selection->owner == selection->window &&
			event->owner != selection->owner) {
		fprintf(stderr, "proxy window lost selection ownership");
	}

	selection->owner = event->owner;

	if (selection->owner == selection->window) {
		// We have to use XCB_TIME_CURRENT_TIME when we claim the selection, so
		// grab the actual timestamp here so we can answer TIMESTAMP conversion
		// requests correctly.
		selection->timestamp = event->timestamp;
		return 1;
	}

	// doing this will give a selection notify where we actually handle the sync
	xcb_convert_selection(
		xwm->xcb_conn,
		selection->window,
		selection->atom,
		xwm->atoms[TARGETS],
		xwm->atoms[WL_SELECTION],
		event->timestamp
	);
	xwm_schedule_flush(xwm);

	return 1;
}

static void xwm_selection_send_notify(struct wyo_xwm *xwm,
		xcb_selection_request_event_t *req, bool success) {
	xcb_selection_notify_event_t selection_notify = {
		.response_type = XCB_SELECTION_NOTIFY,
		.sequence = 0,
		.time = req->time,
		.requestor = req->requestor,
		.selection = req->selection,
		.target = req->target,
		.property = success ? req->property : XCB_ATOM_NONE,
	};

	fprintf(stderr, "SendEvent destination=%" PRIu32 " SelectionNotify(31) time=%" PRIu32
		" requestor=%" PRIu32 " selection=%" PRIu32 " target=%" PRIu32 " property=%" PRIu32,
		req->requestor, req->time, req->requestor, req->selection, req->target,
		selection_notify.property);
	xwm_send_event_with_size(xwm->xcb_conn,
		0, // propagate
		req->requestor,
		XCB_EVENT_MASK_NO_EVENT,
		&selection_notify,
		sizeof(selection_notify));
	xwm_schedule_flush(xwm);
}

static int xwm_selection_flush_source_data(
		struct wyo_xwm_selection_transfer *transfer) {
	xcb_change_property(transfer->selection->xwm->xcb_conn,
		XCB_PROP_MODE_REPLACE,
		transfer->request.requestor,
		transfer->request.property,
		transfer->request.target,
		8, // format
		transfer->source_data.size,
		transfer->source_data.data);
	xwm_schedule_flush(transfer->selection->xwm);
	transfer->property_set = true;
	size_t length = transfer->source_data.size;
	transfer->source_data.size = 0;
	return length;
}

static void xwm_selection_transfer_start_outgoing(
		struct wyo_xwm_selection_transfer *transfer);

void xwm_selection_transfer_destroy_outgoing(
		struct wyo_xwm_selection_transfer *transfer) {
	wl_list_remove(&transfer->link);
	fprintf(stderr, "Destroying transfer %p", transfer);

	xwm_selection_transfer_remove_event_source(transfer);
	xwm_selection_transfer_close_wl_client_fd(transfer);
	wl_array_release(&transfer->source_data);
	free(transfer);
}

static int xwm_data_source_read(int fd, uint32_t mask, void *data) {
	struct wyo_xwm_selection_transfer *transfer = data;
	struct wyo_xwm *xwm = transfer->selection->xwm;

	void *p;
	size_t current = transfer->source_data.size;
	if (transfer->source_data.size < INCR_CHUNK_SIZE) {
		p = wl_array_add(&transfer->source_data, INCR_CHUNK_SIZE);
		if (p == NULL) {
			fprintf(stderr, "Could not allocate selection source_data");
			goto error_out;
		}
	} else {
		p = (char *)transfer->source_data.data + transfer->source_data.size;
	}

	size_t available = transfer->source_data.alloc - current;
	ssize_t len = read(fd, p, available);
	if (len == -1) {
		fprintf(stderr, "read error from data source");
		goto error_out;
	}

	fprintf(stderr, "read %zd bytes (available %zu, mask 0x%x)", len,
		available, mask);

	transfer->source_data.size = current + len;
	if (transfer->source_data.size >= INCR_CHUNK_SIZE) {
		if (!transfer->incr) {
			fprintf(stderr, "got %zu bytes, starting incr",
				transfer->source_data.size);

			size_t incr_chunk_size = INCR_CHUNK_SIZE;
			xcb_change_property(xwm->xcb_conn,
				XCB_PROP_MODE_REPLACE,
				transfer->request.requestor,
				transfer->request.property,
				xwm->atoms[INCR],
				32, /* format */
				1, &incr_chunk_size);
			transfer->incr = true;
			transfer->property_set = true;
			transfer->flush_property_on_delete = true;
			xwm_selection_transfer_remove_event_source(transfer);
			xwm_selection_send_notify(xwm, &transfer->request, true);
		} else if (transfer->property_set) {
			fprintf(stderr, "got %zu bytes, waiting for property delete",
				transfer->source_data.size);

			transfer->flush_property_on_delete = true;
			xwm_selection_transfer_remove_event_source(transfer);
		} else {
			fprintf(stderr, "got %zu bytes, property deleted, setting new "
				"property", transfer->source_data.size);
			xwm_selection_flush_source_data(transfer);
		}
	} else if (len == 0 && !transfer->incr) {
		fprintf(stderr, "non-incr transfer complete");
		xwm_selection_flush_source_data(transfer);
		xwm_selection_send_notify(xwm, &transfer->request, true);
		xwm_selection_transfer_destroy_outgoing(transfer);
	} else if (len == 0 && transfer->incr) {
		fprintf(stderr, "incr transfer complete");

		transfer->flush_property_on_delete = true;
		if (transfer->property_set) {
			fprintf(stderr, "got %zu bytes, waiting for property delete",
				transfer->source_data.size);
		} else {
			fprintf(stderr, "got %zu bytes, property deleted, setting new "
				"property", transfer->source_data.size);
			xwm_selection_flush_source_data(transfer);
		}
		xwm_selection_transfer_remove_event_source(transfer);
		xwm_selection_transfer_close_wl_client_fd(transfer);
	} else {
		fprintf(stderr, "nothing happened, buffered the bytes");
	}

	return 1;

error_out:
	xwm_selection_send_notify(xwm, &transfer->request, false);
	xwm_selection_transfer_destroy_outgoing(transfer);
	return 0;
}

void xwm_send_incr_chunk(struct wyo_xwm_selection_transfer *transfer) {
	fprintf(stderr, "property deleted");

	transfer->property_set = false;
	if (transfer->flush_property_on_delete) {
		fprintf(stderr, "setting new property, %zu bytes",
			transfer->source_data.size);
		transfer->flush_property_on_delete = false;
		int length = xwm_selection_flush_source_data(transfer);

		if (transfer->wl_client_fd >= 0) {
			xwm_selection_transfer_start_outgoing(transfer);
		} else if (length > 0) {
			/* Transfer is all done, but queue a flush for
			 * the delete of the last chunk so we can set
			 * the 0 sized property to signal the end of
			 * the transfer. */
			transfer->flush_property_on_delete = true;
			wl_array_release(&transfer->source_data);
			wl_array_init(&transfer->source_data);
		} else {
			xwm_selection_transfer_destroy_outgoing(transfer);
		}
	}
}

static void xwm_selection_source_send(struct wyo_xwm_selection *selection,
		const char *mime_type, int32_t fd) {
	if (selection == &selection->xwm->clipboard_selection) {
		struct wyo_data_source *source =
			(struct wyo_data_source *)selection->xwm->seat->selection_source;
		if (source != NULL) {
			wyo_data_source_send(source, mime_type, fd);
			return;
		}
	} else if (selection == &selection->xwm->primary_selection) {
		struct wyo_primary_selection_source *source =
			(struct wyo_primary_selection_source *)selection->xwm->seat->primary_selection_source;
		if (source != NULL) {
			wyo_primary_selection_source_send(source, mime_type, fd);
			return;
		}
	} else if (selection == &selection->xwm->dnd_selection) {
		struct wyo_data_source *source =
			(struct wyo_data_source *)selection->xwm->seat->drag_source;
		if (source != NULL) {
			wyo_data_source_send(source, mime_type, fd);
			return;
		}
	}

	fprintf(stderr, "not sending selection: no selection source available");
}

static void xwm_selection_transfer_start_outgoing(
		struct wyo_xwm_selection_transfer *transfer) {
	struct wyo_xwm *xwm = transfer->selection->xwm;
	struct wl_event_loop *loop =
		wl_display_get_event_loop(xwm->xwayland->wl_display);
	fprintf(stderr, "Starting transfer %p", transfer);
	transfer->event_source = wl_event_loop_add_fd(loop, transfer->wl_client_fd,
		WL_EVENT_READABLE, xwm_data_source_read, transfer);
}

static struct wl_array *xwm_selection_source_get_mime_types(
		struct wyo_xwm_selection *selection) {
	if (selection == &selection->xwm->clipboard_selection) {
		struct wyo_data_source *source =
			(struct wyo_data_source *)selection->xwm->seat->selection_source;
		if (source != NULL) {
			return &source->mime_types;
		}
	} else if (selection == &selection->xwm->primary_selection) {
		struct wyo_primary_selection_source *source =
			(struct wyo_primary_selection_source *)selection->xwm->seat->primary_selection_source;
		if (source != NULL) {
			return &source->mime_types;
		}
	} else if (selection == &selection->xwm->dnd_selection) {
		struct wyo_data_source *source =
			(struct wyo_data_source *)selection->xwm->seat->drag_source;
		if (source != NULL) {
			return &source->mime_types;
		}
	}
	return NULL;
}

/**
 * Read the Wayland selection and send it to an Xwayland client.
 */
static bool xwm_selection_send_data(struct wyo_xwm_selection *selection,
		xcb_selection_request_event_t *req, const char *mime_type) {
	// Check MIME type
	struct wl_array *mime_types =
		xwm_selection_source_get_mime_types(selection);
	if (mime_types == NULL) {
		fprintf(stderr, "not sending selection: no MIME type list available");
		return false;
	}

	bool found = false;
	char **mime_type_ptr;
	wl_array_for_each(mime_type_ptr, mime_types) {
		char *t = *mime_type_ptr;
		if (strcmp(t, mime_type) == 0) {
			found = true;
			break;
		}
	}
	if (!found) {
		fprintf(stderr, "not sending selection: "
			"requested an unsupported MIME type %s", mime_type);
		return false;
	}

	struct wyo_xwm_selection_transfer *transfer = calloc(1, sizeof(*transfer));
	if (transfer == NULL) {
		fprintf(stderr, "Allocation failed");
		return false;
	}

	xwm_selection_transfer_init(transfer, selection);
	transfer->request = *req;
	wl_array_init(&transfer->source_data);

	int p[2];
	if (pipe(p) == -1) {
		fprintf(stderr, "pipe() failed");
		wl_array_release(&transfer->source_data);
		free(transfer);
		return false;
	}

	fcntl(p[0], F_SETFD, FD_CLOEXEC);
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	fcntl(p[1], F_SETFD, FD_CLOEXEC);
	fcntl(p[1], F_SETFL, O_NONBLOCK);

	transfer->wl_client_fd = p[0];

	fprintf(stderr, "Sending Wayland selection %u to Xwayland window with "
		"MIME type %s, target %u, transfer %p", req->target, mime_type,
		req->target, transfer);
	xwm_selection_source_send(selection, mime_type, p[1]);

	// It seems that if we ever try to reply to a selection request after
	// another has been sent by the same requestor, the requestor never reads
	// from it. It appears to only ever read from the latest, so purge stale
	// transfers to prevent clipboard hangs.
	struct wyo_xwm_selection_transfer *outgoing, *tmp;
	wl_list_for_each_safe(outgoing, tmp, &selection->outgoing, link) {
		if (transfer->request.requestor == outgoing->request.requestor) {
			fprintf(stderr, "Destroying stale transfer %p", outgoing);
			xwm_selection_send_notify(selection->xwm, &outgoing->request, false);
			xwm_selection_transfer_destroy_outgoing(outgoing);
		} else {
			fprintf(stderr, "Transfer %p still running", outgoing);
		}
	}

	wl_list_insert(&selection->outgoing, &transfer->link);

	xwm_selection_transfer_start_outgoing(transfer);

	return true;
}

static void xwm_selection_send_targets(struct wyo_xwm_selection *selection,
		xcb_selection_request_event_t *req) {
	struct wyo_xwm *xwm = selection->xwm;

	struct wl_array *mime_types =
		xwm_selection_source_get_mime_types(selection);
	if (mime_types == NULL) {
		fprintf(stderr, "not sending selection targets: "
			"no selection source available");
		xwm_selection_send_notify(selection->xwm, req, false);
		return;
	}

	size_t n = 2 + mime_types->size / sizeof(char *);
	xcb_atom_t *targets = malloc(n * sizeof(targets[0]));
	if (targets == NULL) {
		fprintf(stderr, "Allocation failure");
		return;
	}
	targets[0] = xwm->atoms[TIMESTAMP];
	targets[1] = xwm->atoms[TARGETS];

	size_t i = 0;
	char **mime_type_ptr;
	wl_array_for_each(mime_type_ptr, mime_types) {
		char *mime_type = *mime_type_ptr;
		targets[2+i] = xwm_mime_type_to_atom(xwm, mime_type);
		++i;
	}

	xcb_change_property(xwm->xcb_conn,
		XCB_PROP_MODE_REPLACE,
		req->requestor,
		req->property,
		XCB_ATOM_ATOM,
		32, // format
		n, targets);

	free(targets);

	xwm_selection_send_notify(selection->xwm, req, true);
}

static void xwm_selection_send_timestamp(struct wyo_xwm_selection *selection,
		xcb_selection_request_event_t *req) {
	xcb_change_property(selection->xwm->xcb_conn,
		XCB_PROP_MODE_REPLACE,
		req->requestor,
		req->property,
		XCB_ATOM_INTEGER,
		32, // format
		1, &selection->timestamp);

	xwm_selection_send_notify(selection->xwm, req, true);
}

void xwm_handle_selection_request(struct wyo_xwm *xwm,
		xcb_selection_request_event_t *req) {
	fprintf(stderr, "XCB_SELECTION_REQUEST (time=%u owner=%u, requestor=%u "
		"selection=%u, target=%u, property=%u)",
		req->time, req->owner, req->requestor, req->selection, req->target,
		req->property);

	if (req->selection == xwm->atoms[CLIPBOARD_MANAGER]) {
		// The wlroots clipboard should already have grabbed the first target,
		// so just send selection notify now. This isn't synchronized with the
		// clipboard finishing getting the data, so there's a race here.
		xwm_selection_send_notify(xwm, req, true);
		return;
	}

	struct wyo_xwm_selection *selection =
		xwm_get_selection(xwm, req->selection);
	if (selection == NULL) {
		fprintf(stderr, "received selection request for unknown selection");
		goto fail_notify_requestor;
	}

	if (req->requestor == selection->window) {
		fprintf(stderr, "selection request should have been caught before");
		goto fail_notify_requestor;
	}

	if (selection->window != req->owner) {
		if (req->time != XCB_CURRENT_TIME && req->time < selection->timestamp) {
			fprintf(stderr, "ignored old request from timestamp %d; expected > %d",
					req->time, selection->timestamp);
			goto fail_notify_requestor;
		}

		fprintf(stderr, "received selection request with invalid owner");
		// Don't fail (`goto fail_notify_requestor`) the selection request if we're
		// no longer the selection owner.
		return;
	}

	bool dnd_allowed = selection == &xwm->dnd_selection
		&& (xwm->drag_focus != NULL || xwm->drop_focus != NULL);

	// No xwayland surface focused, deny access to clipboard
	if (xwm->focus_surface == NULL && !dnd_allowed) {
		if (wyo_log_get_verbosity() >= WLR_DEBUG) {
			char *selection_name = xwm_get_atom_name(xwm, selection->atom);
			fprintf(stderr, "denying read access to selection %u (%s): "
				"no xwayland surface focused", selection->atom, selection_name);
			free(selection_name);
		}
		goto fail_notify_requestor;
	}

	if (req->target == xwm->atoms[TARGETS]) {
		xwm_selection_send_targets(selection, req);
	} else if (req->target == xwm->atoms[TIMESTAMP]) {
		xwm_selection_send_timestamp(selection, req);
	} else if (req->target == xwm->atoms[DELETE]) {
		xwm_selection_send_notify(selection->xwm, req, true);
	} else {
		// Send data
		char *mime_type = xwm_mime_type_from_atom(xwm, req->target);
		if (mime_type == NULL) {
			fprintf(stderr, "ignoring selection request: unknown atom %u",
				req->target);
			goto fail_notify_requestor;
		}

		bool send_success = xwm_selection_send_data(selection, req, mime_type);
		free(mime_type);
		if (!send_success) {
			goto fail_notify_requestor;
		}
	}

	return;

fail_notify_requestor:
	// Something went wrong, and there won't be any data being sent to the
	// requestor, so let them know.
	xwm_selection_send_notify(xwm, req, false);
}

void xwm_handle_selection_destroy_notify(struct wyo_xwm *xwm,
		xcb_destroy_notify_event_t *event) {
	struct wyo_xwm_selection *selections[] = {
		&xwm->clipboard_selection,
		&xwm->primary_selection,
		&xwm->dnd_selection,
	};

	for (size_t i = 0; i < sizeof(selections)/sizeof(selections[0]); ++i) {
		struct wyo_xwm_selection *selection = selections[i];

		struct wyo_xwm_selection_transfer *outgoing, *tmp;
		wl_list_for_each_safe(outgoing, tmp, &selection->outgoing, link) {
			if (event->window == outgoing->request.requestor) {
				xwm_selection_transfer_destroy_outgoing(outgoing);
			}
		}
	}
}

static xcb_atom_t data_device_manager_dnd_action_to_atom(
		struct wyo_xwm *xwm, enum wl_data_device_manager_dnd_action action) {
	if (action & WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY) {
		return xwm->atoms[DND_ACTION_COPY];
	} else if (action & WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE) {
		return xwm->atoms[DND_ACTION_MOVE];
	} else if (action & WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK) {
		return xwm->atoms[DND_ACTION_ASK];
	}
	return XCB_ATOM_NONE;
}

static enum wl_data_device_manager_dnd_action
		data_device_manager_dnd_action_from_atom(struct wyo_xwm *xwm,
		xcb_atom_t atom) {
	if (atom == xwm->atoms[DND_ACTION_COPY] ||
			atom == xwm->atoms[DND_ACTION_PRIVATE]) {
		return WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
	} else if (atom == xwm->atoms[DND_ACTION_MOVE]) {
		return WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE;
	} else if (atom == xwm->atoms[DND_ACTION_ASK]) {
		return WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK;
	}
	return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
}

static void xwm_dnd_send_event(struct wyo_xwm *xwm, xcb_atom_t type,
		xcb_client_message_data_t *data) {
	struct wyo_xwayland_surface *dest = xwm->drag_focus;
	assert(dest != NULL);

	xcb_client_message_event_t event = {
		.response_type = XCB_CLIENT_MESSAGE,
		.format = 32,
		.sequence = 0,
		.window = dest->window_id,
		.type = type,
		.data = *data,
	};

	xwm_send_event_with_size(xwm->xcb_conn,
		0, // propagate
		dest->window_id,
		XCB_EVENT_MASK_NO_EVENT,
		&event,
		sizeof(event));
	xwm_schedule_flush(xwm);
}

static void xwm_dnd_send_enter(struct wyo_xwm *xwm) {
	struct wyo_drag *drag = xwm->drag;
	assert(drag != NULL);
	struct wl_array *mime_types = &drag->source->mime_types;

	xcb_client_message_data_t data = { 0 };
	data.data32[0] = xwm->dnd_selection.window;
	data.data32[1] = XDND_VERSION << 24;

	// If we have 3 MIME types or less, we can send them directly in the
	// DND_ENTER message
	size_t n = mime_types->size / sizeof(char *);
	if (n <= 3) {
		size_t i = 0;
		char **mime_type_ptr;
		wl_array_for_each(mime_type_ptr, mime_types) {
			char *mime_type = *mime_type_ptr;
			data.data32[2+i] = xwm_mime_type_to_atom(xwm, mime_type);
			++i;
		}
	} else {
		// Let the client know that targets are not contained in the message
		// data and must be retrieved with the DND_TYPE_LIST property
		data.data32[1] |= 1;

		xcb_atom_t *targets = malloc(n * sizeof(targets[0]));
		if (targets == NULL) {
			fprintf(stderr, "Allocation failed");
			return;
		}

		size_t i = 0;
		char **mime_type_ptr;
		wl_array_for_each(mime_type_ptr, mime_types) {
			char *mime_type = *mime_type_ptr;
			targets[i] = xwm_mime_type_to_atom(xwm, mime_type);
			++i;
		}

		xcb_change_property(xwm->xcb_conn,
			XCB_PROP_MODE_REPLACE,
			xwm->dnd_selection.window,
			xwm->atoms[DND_TYPE_LIST],
			XCB_ATOM_ATOM,
			32, // format
			n, targets);

		free(targets);
	}

	xwm_dnd_send_event(xwm, xwm->atoms[DND_ENTER], &data);
}

static void xwm_dnd_send_position(struct wyo_xwm *xwm, uint32_t time, int16_t x,
		int16_t y) {
	struct wyo_drag *drag = xwm->drag;
	assert(drag != NULL);

	xcb_client_message_data_t data = { 0 };
	data.data32[0] = xwm->dnd_selection.window;
	data.data32[2] = (x << 16) | y;
	data.data32[3] = time;
	data.data32[4] =
		data_device_manager_dnd_action_to_atom(xwm, drag->source->actions);

	xwm_dnd_send_event(xwm, xwm->atoms[DND_POSITION], &data);
}

static void xwm_dnd_send_drop(struct wyo_xwm *xwm, uint32_t time) {
	struct wyo_drag *drag = xwm->drag;
	assert(drag != NULL);
	struct wyo_xwayland_surface *dest = xwm->drag_focus;
	assert(dest != NULL);

	xcb_client_message_data_t data = { 0 };
	data.data32[0] = xwm->dnd_selection.window;
	data.data32[2] = time;

	xwm_dnd_send_event(xwm, xwm->atoms[DND_DROP], &data);
}

static void xwm_dnd_send_leave(struct wyo_xwm *xwm) {
	struct wyo_drag *drag = xwm->drag;
	assert(drag != NULL);
	struct wyo_xwayland_surface *dest = xwm->drag_focus;
	assert(dest != NULL);

	xcb_client_message_data_t data = { 0 };
	data.data32[0] = xwm->dnd_selection.window;

	xwm_dnd_send_event(xwm, xwm->atoms[DND_LEAVE], &data);
}

/*static void xwm_dnd_send_finished(struct wyo_xwm *xwm) {
	struct wyo_drag *drag = xwm->drag;
	assert(drag != NULL);
	struct wyo_xwayland_surface *dest = xwm->drag_focus;
	assert(dest != NULL);

	xcb_client_message_data_t data = { 0 };
	data.data32[0] = xwm->dnd_selection.window;
	data.data32[1] = drag->source->accepted;

	if (drag->source->accepted) {
		data.data32[2] = data_device_manager_dnd_action_to_atom(xwm,
			drag->source->current_dnd_action);
	}

	xwm_dnd_send_event(xwm, xwm->atoms[DND_FINISHED], &data);
}*/

int xwm_handle_selection_client_message(struct wyo_xwm *xwm,
		xcb_client_message_event_t *ev) {
	if (ev->type == xwm->atoms[DND_STATUS]) {
		if (xwm->drag == NULL) {
			fprintf(stderr, "ignoring XdndStatus client message because "
				"there's no drag");
			return 1;
		}

		xcb_client_message_data_t *data = &ev->data;
		xcb_window_t target_window = data->data32[0];
		bool accepted = data->data32[1] & 1;
		xcb_atom_t action_atom = data->data32[4];

		if (xwm->drag_focus == NULL ||
				target_window != xwm->drag_focus->window_id) {
			fprintf(stderr, "ignoring XdndStatus client message because "
				"it doesn't match the current drag focus window ID");
			return 1;
		}

		enum wl_data_device_manager_dnd_action action =
			data_device_manager_dnd_action_from_atom(xwm, action_atom);

		struct wyo_drag *drag = xwm->drag;
		assert(drag != NULL);

		drag->source->accepted = accepted;
		wyo_data_source_dnd_action(drag->source, action);

		fprintf(stderr, "DND_STATUS window=%" PRIu32 " accepted=%d action=%d",
			target_window, accepted, action);
		return 1;
	} else if (ev->type == xwm->atoms[DND_FINISHED]) {
		// This should only happen after the drag has ended, but before the drag
		// source is destroyed
		if (xwm->seat == NULL || xwm->seat->drag_source == NULL ||
				xwm->drag != NULL) {
			fprintf(stderr, "ignoring XdndFinished client message because "
				"there's no finished drag");
			return 1;
		}

		struct wyo_data_source *source = (struct wyo_data_source *)xwm->seat->drag_source;

		xcb_client_message_data_t *data = &ev->data;
		xcb_window_t target_window = data->data32[0];
		bool performed = data->data32[1] & 1;
		xcb_atom_t action_atom = data->data32[2];

		if (xwm->drop_focus == NULL ||
				target_window != xwm->drop_focus->window_id) {
			fprintf(stderr, "ignoring XdndFinished client message because "
				"it doesn't match the finished drop focus window ID");
			return 1;
		}

		enum wl_data_device_manager_dnd_action action =
			data_device_manager_dnd_action_from_atom(xwm, action_atom);

		wyo_data_source_dnd_finish(source);
		fprintf(stderr, "DND_FINISH window=%" PRIu32 " performed=%d action=%d",
			target_window, performed, action);
		return 1;
	} else {
		return 0;
	}
}

static void xwm_set_drag_focus(struct wyo_xwm *xwm, struct wyo_xwayland_surface *focus);

static void drag_focus_handle_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xwm *xwm = wl_container_of(listener, xwm, drag_focus_destroy);
	xwm_set_drag_focus(xwm, NULL);
}

static void drop_focus_handle_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xwm *xwm = wl_container_of(listener, xwm, drop_focus_destroy);
	wl_list_remove(&xwm->drop_focus_destroy.link);
	wl_list_init(&xwm->drop_focus_destroy.link);
	xwm->drop_focus = NULL;
}

static void xwm_set_drag_focus(struct wyo_xwm *xwm, struct wyo_xwayland_surface *focus) {
	if (focus == xwm->drag_focus) {
		return;
	}

	if (xwm->drag_focus != NULL) {
		wyo_data_source_dnd_action(xwm->drag->source,
			WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
		xwm_dnd_send_leave(xwm);
	}

	wl_list_remove(&xwm->drag_focus_destroy.link);
	wl_list_init(&xwm->drag_focus_destroy.link);

	xwm->drag_focus = focus;

	if (xwm->drag_focus != NULL) {
		xwm->drag_focus_destroy.notify = drag_focus_handle_destroy;
		wl_signal_add(&xwm->drag_focus->events.destroy, &xwm->drag_focus_destroy);

		xwm_dnd_send_enter(xwm);
	}
}

static void seat_handle_drag_focus(struct wl_listener *listener, void *data) {
	struct wyo_drag *drag = data;
	struct wyo_xwm *xwm = wl_container_of(listener, xwm, seat_drag_focus);

	struct wyo_xwayland_surface *focus = NULL;
	if (drag->focus != NULL) {
		focus = wyo_xwayland_surface_try_from_surface(drag->focus);
	}

	xwm_set_drag_focus(xwm, focus);
}

static void seat_handle_drag_motion(struct wl_listener *listener, void *data) {
	struct wyo_xwm *xwm = wl_container_of(listener, xwm, seat_drag_motion);
	struct wyo_drag_motion_event *event = data;
	struct wyo_xwayland_surface *surface = xwm->drag_focus;

	if (surface == NULL) {
		return; // No xwayland surface focused
	}

	xwm_dnd_send_position(xwm, event->time, surface->x + (int16_t)event->sx,
		surface->y + (int16_t)event->sy);
}

static void seat_handle_drag_drop(struct wl_listener *listener, void *data) {
	struct wyo_xwm *xwm = wl_container_of(listener, xwm, seat_drag_drop);
	struct wyo_drag_drop_event *event = data;

	if (xwm->drag_focus == NULL) {
		return; // No xwayland surface focused
	}

	fprintf(stderr, "Wayland drag dropped over an Xwayland window");

	xwm->drop_focus = xwm->drag_focus;
	xwm->drop_focus_destroy.notify = drop_focus_handle_destroy;
	wl_list_remove(&xwm->drop_focus_destroy.link);
	wl_signal_add(&xwm->drop_focus->events.destroy, &xwm->drop_focus_destroy);

	xwm_dnd_send_drop(xwm, event->time);
}

static void seat_handle_drag_destroy(struct wl_listener *listener, void *data) {
	struct wyo_xwm *xwm = wl_container_of(listener, xwm, seat_drag_destroy);

	// Don't reset drag focus yet because the target will read the drag source
	// right after
	if (xwm->drag_focus != NULL && !xwm->drag->source->accepted) {
		fprintf(stderr, "Wayland drag cancelled over an Xwayland window");
		xwm_dnd_send_leave(xwm);
	}

	wl_list_remove(&xwm->seat_drag_focus.link);
	wl_list_remove(&xwm->seat_drag_motion.link);
	wl_list_remove(&xwm->seat_drag_drop.link);
	wl_list_remove(&xwm->seat_drag_destroy.link);
	xwm->drag = NULL;
}

static void seat_handle_drag_source_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_xwm *xwm =
		wl_container_of(listener, xwm, seat_drag_source_destroy);

	wl_list_remove(&xwm->seat_drag_source_destroy.link);
	wl_list_init(&xwm->seat_drag_source_destroy.link);
	wl_list_remove(&xwm->drag_focus_destroy.link);
	wl_list_init(&xwm->drag_focus_destroy.link);
	xwm->drag_focus = NULL;

	wl_list_remove(&xwm->drop_focus_destroy.link);
	wl_list_init(&xwm->drop_focus_destroy.link);
	xwm->drop_focus = NULL;
}

void xwm_seat_handle_start_drag(struct wyo_xwm *xwm, struct wyo_drag *drag) {
	wl_list_remove(&xwm->drag_focus_destroy.link);
	wl_list_init(&xwm->drag_focus_destroy.link);
	wl_list_remove(&xwm->drop_focus_destroy.link);
	wl_list_init(&xwm->drop_focus_destroy.link);

	xwm->drag = drag;
	xwm->drag_focus = NULL;
	xwm->drop_focus = NULL;

	if (drag != NULL) {
		wl_signal_add(&drag->events.focus, &xwm->seat_drag_focus);
		xwm->seat_drag_focus.notify = seat_handle_drag_focus;
		wl_signal_add(&drag->events.motion, &xwm->seat_drag_motion);
		xwm->seat_drag_motion.notify = seat_handle_drag_motion;
		wl_signal_add(&drag->events.drop, &xwm->seat_drag_drop);
		xwm->seat_drag_drop.notify = seat_handle_drag_drop;
		wl_signal_add(&drag->events.destroy, &xwm->seat_drag_destroy);
		xwm->seat_drag_destroy.notify = seat_handle_drag_destroy;

		wl_signal_add(&drag->source->events.destroy,
			&xwm->seat_drag_source_destroy);
		xwm->seat_drag_source_destroy.notify = seat_handle_drag_source_destroy;
	}
}

void xwm_seat_unlink_drag_handlers(struct wyo_xwm *xwm) {
	wl_list_remove(&xwm->seat_drag_source_destroy.link);
	wl_list_remove(&xwm->drag_focus_destroy.link);
	wl_list_remove(&xwm->drop_focus_destroy.link);

	if (!xwm->drag) {
		return;
	}
	wl_list_remove(&xwm->seat_drag_focus.link);
	wl_list_remove(&xwm->seat_drag_motion.link);
	wl_list_remove(&xwm->seat_drag_drop.link);
	wl_list_remove(&xwm->seat_drag_destroy.link);
}

#pragma GCC diagnostic pop

/* Linux dmabuf, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define RANDNAME_PATTERN "/wlroots-XXXXXX"

static void randname(char *buf) {
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	long r = ts.tv_nsec;
	for (int i = 0; i < 6; ++i) {
		buf[i] = 'A'+(r&15)+(r&16)*2;
		r >>= 5;
	}
}

static int excl_shm_open(char *name) {
	int retries = 100;
	do {
		randname(name + strlen(RANDNAME_PATTERN) - 6);

		--retries;
		// CLOEXEC is guaranteed to be set by shm_open
		int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
		if (fd >= 0) {
			return fd;
		}
	} while (retries > 0 && errno == EEXIST);

	return -1;
}

int allocate_shm_file(size_t size) {
	char name[] = RANDNAME_PATTERN;
	int fd = excl_shm_open(name);
	if (fd < 0) {
		return -1;
	}
	shm_unlink(name);

	int ret;
	do {
		ret = ftruncate(fd, size);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0) {
		close(fd);
		return -1;
	}

	return fd;
}

bool allocate_shm_file_pair(size_t size, int *rw_fd_ptr, int *ro_fd_ptr) {
	char name[] = RANDNAME_PATTERN;
	int rw_fd = excl_shm_open(name);
	if (rw_fd < 0) {
		return false;
	}

	// CLOEXEC is guaranteed to be set by shm_open
	int ro_fd = shm_open(name, O_RDONLY, 0);
	if (ro_fd < 0) {
		shm_unlink(name);
		close(rw_fd);
		return false;
	}

	shm_unlink(name);

	// Make sure the file cannot be re-opened in read-write mode (e.g. via
	// "/proc/self/fd/" on Linux)
	if (fchmod(rw_fd, 0) != 0) {
		close(rw_fd);
		close(ro_fd);
		return false;
	}

	int ret;
	do {
		ret = ftruncate(rw_fd, size);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0) {
		close(rw_fd);
		close(ro_fd);
		return false;
	}

	*rw_fd_ptr = rw_fd;
	*ro_fd_ptr = ro_fd;
	return true;
}

#if WLR_HAS_DRM_BACKEND
#include <wlr/backend/drm.h>
#endif

#define LINUX_DMABUF_VERSION 5

struct wlr_linux_buffer_params_v1 {
	struct wl_resource *resource;
	struct wyo_linux_dmabuf_v1 *linux_dmabuf;
	struct wlr_dmabuf_attributes attributes;
	bool has_modifier;
};

struct wyo_linux_dmabuf_feedback_v1_compiled_tranche {
	dev_t target_device;
	uint32_t flags; // bitfield of enum zwp_linux_dmabuf_feedback_v1_tranche_flags
	struct wl_array indices; // uint16_t
};

struct wyo_linux_dmabuf_feedback_v1_compiled {
	dev_t main_device;
	int table_fd;
	size_t table_size;

	size_t tranches_len;
	struct wyo_linux_dmabuf_feedback_v1_compiled_tranche tranches[];
};

struct wyo_linux_dmabuf_feedback_v1_table_entry {
	uint32_t format;
	uint32_t pad; // unused
	uint64_t modifier;
};

static_assert(sizeof(struct wyo_linux_dmabuf_feedback_v1_table_entry) == 16,
	"Expected wyo_linux_dmabuf_feedback_v1_table_entry to be tightly packed");

struct wyo_linux_dmabuf_v1_surface {
	struct wyo_surface *surface;
	struct wyo_linux_dmabuf_v1 *linux_dmabuf;
	struct wl_list link; // wyo_linux_dmabuf_v1.surfaces

	struct wlr_addon addon;
	struct wyo_linux_dmabuf_feedback_v1_compiled *feedback;

	struct wl_list feedback_resources; // wl_resource_get_link
};

static void buffer_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wl_buffer_interface wl_buffer_impl = {
	.destroy = buffer_handle_destroy,
};

static bool buffer_resource_is_instance(struct wl_resource *resource) {
	return wl_resource_instance_of(resource, &wl_buffer_interface,
		&wl_buffer_impl);
}

struct wlr_dmabuf_v1_buffer *wlr_dmabuf_v1_buffer_try_from_buffer_resource(
		struct wl_resource *resource) {
	if (!buffer_resource_is_instance(resource) ||
				wl_resource_get_user_data(resource) == NULL) {
		return NULL;
	}
	return wl_resource_get_user_data(resource);
}

static const struct wlr_buffer_impl buffer_impl;

static struct wlr_dmabuf_v1_buffer *dmabuf_v1_buffer_from_buffer(
		struct wlr_buffer *wlr_buffer) {
	assert(wlr_buffer->impl == &buffer_impl);
	struct wlr_dmabuf_v1_buffer *buffer = wl_container_of(wlr_buffer, buffer, base);
	return buffer;
}

static void buffer_destroy(struct wlr_buffer *wlr_buffer) {
	struct wlr_dmabuf_v1_buffer *buffer =
		dmabuf_v1_buffer_from_buffer(wlr_buffer);
	wl_list_remove(&buffer->release.link);

	wyo_buffer_finish(wlr_buffer);

	if (buffer->resource != NULL) {
		wl_resource_set_user_data(buffer->resource, NULL);
	}
	wyo_dmabuf_attributes_finish(&buffer->attributes);
	free(buffer);
}

static bool buffer_get_dmabuf(struct wlr_buffer *wlr_buffer,
		struct wlr_dmabuf_attributes *attribs) {
	struct wlr_dmabuf_v1_buffer *buffer =
		dmabuf_v1_buffer_from_buffer(wlr_buffer);
	*attribs = buffer->attributes;
	return true;
}

static const struct wlr_buffer_impl buffer_impl = {
	.destroy = buffer_destroy,
	.get_dmabuf = buffer_get_dmabuf,
};

static void buffer_handle_release(struct wl_listener *listener, void *data) {
	struct wlr_dmabuf_v1_buffer *buffer =
		wl_container_of(listener, buffer, release);
	if (buffer->resource != NULL) {
		wl_buffer_send_release(buffer->resource);
	}
}

static const struct zwp_linux_buffer_params_v1_interface buffer_params_impl;

static struct wlr_linux_buffer_params_v1 *params_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwp_linux_buffer_params_v1_interface, &buffer_params_impl));
	return wl_resource_get_user_data(resource);
}

static void params_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void params_add(struct wl_client *client,
		struct wl_resource *params_resource, int32_t fd,
		uint32_t plane_idx, uint32_t offset, uint32_t stride,
		uint32_t modifier_hi, uint32_t modifier_lo) {
	struct wlr_linux_buffer_params_v1 *params =
		params_from_resource(params_resource);
	if (!params) {
		wl_resource_post_error(params_resource,
			ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
			"params was already used to create a wl_buffer");
		close(fd);
		return;
	}

	if (plane_idx >= WLR_DMABUF_MAX_PLANES) {
		wl_resource_post_error(params_resource,
			ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX,
			"plane index %u > %u", plane_idx, WLR_DMABUF_MAX_PLANES);
		close(fd);
		return;
	}

	if (params->attributes.fd[plane_idx] != -1) {
		wl_resource_post_error(params_resource,
			ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET,
			"a dmabuf with FD %d has already been added for plane %u",
			params->attributes.fd[plane_idx], plane_idx);
		close(fd);
		return;
	}

	uint64_t modifier = ((uint64_t)modifier_hi << 32) | modifier_lo;
	if (params->has_modifier && modifier != params->attributes.modifier) {
		wl_resource_post_error(params_resource,
			ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
			"sent modifier %" PRIu64 " for plane %u, expected"
			" modifier %" PRIu64 " like other planes",
			modifier, plane_idx, params->attributes.modifier);
		close(fd);
		return;
	}

	params->attributes.modifier = modifier;
	params->has_modifier = true;

	params->attributes.fd[plane_idx] = fd;
	params->attributes.offset[plane_idx] = offset;
	params->attributes.stride[plane_idx] = stride;
	params->attributes.n_planes++;
}

static void buffer_handle_resource_destroy(struct wl_resource *buffer_resource) {
	struct wlr_dmabuf_v1_buffer *buffer =
		wlr_dmabuf_v1_buffer_try_from_buffer_resource(buffer_resource);
	assert(buffer != NULL);
	buffer->resource = NULL;
	wyo_buffer_drop(&buffer->base);
}

static bool check_import_dmabuf(struct wlr_dmabuf_attributes *attribs, void *data) {
	struct wyo_linux_dmabuf_v1 *linux_dmabuf = data;

	if (linux_dmabuf->main_device_fd < 0) {
		return true;
	}

	// TODO: check number of planes
	for (int i = 0; i < attribs->n_planes; i++) {
		uint32_t handle = 0;
		if (drmPrimeFDToHandle(linux_dmabuf->main_device_fd, attribs->fd[i], &handle) != 0) {
			fprintf(stderr, "Failed to import DMA-BUF FD for plane %d", i);
			return false;
		}
		if (drmCloseBufferHandle(linux_dmabuf->main_device_fd, handle) != 0) {
			fprintf(stderr, "Failed to close buffer handle for plane %d", i);
			return false;
		}
	}
	return true;
}

static void params_create_common(struct wl_resource *params_resource,
		uint32_t buffer_id, int32_t width, int32_t height, uint32_t format,
		uint32_t flags) {
	struct wlr_linux_buffer_params_v1 *params =
		params_from_resource(params_resource);
	if (!params) {
		wl_resource_post_error(params_resource,
			ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
			"params was already used to create a wl_buffer");
		return;
	}

	struct wlr_dmabuf_attributes attribs = params->attributes;
	struct wyo_linux_dmabuf_v1 *linux_dmabuf = params->linux_dmabuf;

	// Make the params resource inert
	wl_resource_set_user_data(params_resource, NULL);
	free(params);

	if (!attribs.n_planes) {
		wl_resource_post_error(params_resource,
			ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
			"no dmabuf has been added to the params");
		goto err_out;
	}

	if (attribs.fd[0] == -1) {
		wl_resource_post_error(params_resource,
			ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
			"no dmabuf has been added for plane 0");
		goto err_out;
	}

	if ((attribs.fd[3] >= 0 || attribs.fd[2] >= 0) &&
			(attribs.fd[2] == -1 || attribs.fd[1] == -1)) {
		wl_resource_post_error(params_resource,
			ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
			"gap in dmabuf planes");
		goto err_out;
	}

	/* reject unknown flags */
	uint32_t version = wl_resource_get_version(params_resource);
	if (!zwp_linux_buffer_params_v1_flags_is_valid(flags, version)) {
		wl_resource_post_error(params_resource,
			ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
			"Unknown dmabuf flags %"PRIu32, flags);
		goto err_out;
	}

	if (flags != 0) {
		fprintf(stderr, "dmabuf flags aren't supported");
		goto err_failed;
	}

	attribs.width = width;
	attribs.height = height;
	attribs.format = format;

	if (width < 1 || height < 1) {
		wl_resource_post_error(params_resource,
			ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS,
			"invalid width %d or height %d", width, height);
		goto err_out;
	}

	for (int i = 0; i < attribs.n_planes; i++) {
		if ((uint64_t)attribs.offset[i]
				+ attribs.stride[i] > UINT32_MAX) {
			wl_resource_post_error(params_resource,
				ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS,
				"size overflow for plane %d", i);
			goto err_out;
		}

		if ((uint64_t)attribs.offset[i]
				+ (uint64_t)attribs.stride[i] * height > UINT32_MAX) {
			wl_resource_post_error(params_resource,
				ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS,
				"size overflow for plane %d", i);
			goto err_out;
		}

		off_t size = lseek(attribs.fd[i], 0, SEEK_END);
		if (size == -1) {
			// Skip checks if kernel does no support seek on buffer
			continue;
		}
		if (attribs.offset[i] > size) {
			wl_resource_post_error(params_resource,
				ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS,
				"invalid offset %" PRIu32 " for plane %d",
				attribs.offset[i], i);
			goto err_out;
		}

		if (attribs.offset[i] + attribs.stride[i] > size ||
				attribs.stride[i] == 0) {
			wl_resource_post_error(params_resource,
				ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS,
				"invalid stride %" PRIu32 " for plane %d",
				attribs.stride[i], i);
			goto err_out;
		}

		// planes > 0 might be subsampled according to fourcc format
		if (i == 0 && attribs.offset[i] +
				attribs.stride[i] * height > size) {
			wl_resource_post_error(params_resource,
				ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS,
				"invalid buffer stride or height for plane %d", i);
			goto err_out;
		}
	}

	/* Check if dmabuf is usable */
	if (!linux_dmabuf->check_dmabuf_callback(&attribs,
				linux_dmabuf->check_dmabuf_callback_data)) {
		goto err_failed;
	}

	struct wlr_dmabuf_v1_buffer *buffer = calloc(1, sizeof(*buffer));
	if (!buffer) {
		wl_resource_post_no_memory(params_resource);
		goto err_failed;
	}
	wyo_buffer_init(&buffer->base, &buffer_impl, attribs.width, attribs.height);

	struct wl_client *client = wl_resource_get_client(params_resource);
	buffer->resource = wl_resource_create(client, &wl_buffer_interface,
		1, buffer_id);
	if (!buffer->resource) {
		wl_resource_post_no_memory(params_resource);
		free(buffer);
		goto err_failed;
	}
	wl_resource_set_implementation(buffer->resource,
		&wl_buffer_impl, buffer, buffer_handle_resource_destroy);

	buffer->attributes = attribs;

	buffer->release.notify = buffer_handle_release;
	wl_signal_add(&buffer->base.events.release, &buffer->release);

	/* send 'created' event when the request is not for an immediate
	 * import, that is buffer_id is zero */
	if (buffer_id == 0) {
		zwp_linux_buffer_params_v1_send_created(params_resource,
			buffer->resource);
	}

	return;

err_failed:
	if (buffer_id == 0) {
		zwp_linux_buffer_params_v1_send_failed(params_resource);
	} else {
		/* since the behavior is left implementation defined by the
		 * protocol in case of create_immed failure due to an unknown cause,
		 * we choose to treat it as a fatal error and immediately kill the
		 * client instead of creating an invalid handle and waiting for it
		 * to be used.
		 */
		wl_resource_post_error(params_resource,
			ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
			"importing the supplied dmabufs failed");
	}
err_out:
	wyo_dmabuf_attributes_finish(&attribs);
}

static void params_create(struct wl_client *client,
		struct wl_resource *params_resource,
		int32_t width, int32_t height, uint32_t format, uint32_t flags) {
	params_create_common(params_resource, 0, width, height, format,
		flags);
}

static void params_create_immed(struct wl_client *client,
		struct wl_resource *params_resource, uint32_t buffer_id,
		int32_t width, int32_t height, uint32_t format, uint32_t flags) {
	params_create_common(params_resource, buffer_id, width, height,
		format, flags);
}

static const struct zwp_linux_buffer_params_v1_interface buffer_params_impl = {
	.destroy = params_destroy,
	.add = params_add,
	.create = params_create,
	.create_immed = params_create_immed,
};

static void params_handle_resource_destroy(struct wl_resource *resource) {
	struct wlr_linux_buffer_params_v1 *params = params_from_resource(resource);
	if (!params) {
		return;
	}
	wyo_dmabuf_attributes_finish(&params->attributes);
	free(params);
}

static const struct zwp_linux_dmabuf_v1_interface linux_dmabuf_impl;

static struct wyo_linux_dmabuf_v1 *linux_dmabuf_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &zwp_linux_dmabuf_v1_interface,
			&linux_dmabuf_impl));

	struct wyo_linux_dmabuf_v1 *dmabuf = wl_resource_get_user_data(resource);
	assert(dmabuf);
	return dmabuf;
}

static void linux_dmabuf_create_params(struct wl_client *client,
		struct wl_resource *linux_dmabuf_resource,
		uint32_t params_id) {
	struct wyo_linux_dmabuf_v1 *linux_dmabuf =
		linux_dmabuf_from_resource(linux_dmabuf_resource);

	struct wlr_linux_buffer_params_v1 *params = calloc(1, sizeof(*params));
	if (!params) {
		wl_resource_post_no_memory(linux_dmabuf_resource);
		return;
	}

	for (int i = 0; i < WLR_DMABUF_MAX_PLANES; i++) {
		params->attributes.fd[i] = -1;
	}

	params->linux_dmabuf = linux_dmabuf;

	uint32_t version = wl_resource_get_version(linux_dmabuf_resource);
	params->resource = wl_resource_create(client,
		&zwp_linux_buffer_params_v1_interface, version, params_id);
	if (!params->resource) {
		free(params);
		wl_resource_post_no_memory(linux_dmabuf_resource);
		return;
	}
	wl_resource_set_implementation(params->resource,
		&buffer_params_impl, params, params_handle_resource_destroy);
}

static void linux_dmabuf_feedback_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zwp_linux_dmabuf_feedback_v1_interface
		linux_dmabuf_feedback_impl = {
	.destroy = linux_dmabuf_feedback_destroy,
};

static ssize_t get_drm_format_set_index(const struct wlr_drm_format_set *set,
		uint32_t format, uint64_t modifier) {
	bool format_found = false;
	const struct wlr_drm_format *fmt;
	size_t idx = 0;
	for (size_t i = 0; i < set->len; i++) {
		fmt = &set->formats[i];
		if (fmt->format == format) {
			format_found = true;
			break;
		}
		idx += fmt->len;
	}
	if (!format_found) {
		return -1;
	}

	for (size_t i = 0; i < fmt->len; i++) {
		if (fmt->modifiers[i] == modifier) {
			return idx;
		}
		idx++;
	}
	return -1;
}

static struct wyo_linux_dmabuf_feedback_v1_compiled *feedback_compile(
		const struct wyo_linux_dmabuf_feedback_v1 *feedback) {
	const struct wyo_linux_dmabuf_feedback_v1_tranche *tranches = feedback->tranches.data;
	size_t tranches_len = feedback->tranches.size / sizeof(struct wyo_linux_dmabuf_feedback_v1_tranche);
	assert(tranches_len > 0);

	// Make one big format set that contains all formats across all tranches so that we
	// can build an index
	struct wlr_drm_format_set all_formats = {0};
	for (size_t i = 0; i < tranches_len; i++) {
		const struct wyo_linux_dmabuf_feedback_v1_tranche *tranche = &tranches[i];
		if (!wyo_drm_format_set_union(&all_formats, &all_formats, &tranche->formats)) {
			fprintf(stderr, "Failed to union scanout formats into one tranche");
			goto err_all_formats;
		}
	}

	size_t table_len = 0;
	for (size_t i = 0; i < all_formats.len; i++) {
		const struct wlr_drm_format *fmt = &all_formats.formats[i];
		table_len += fmt->len;
	}
	assert(table_len > 0);

	size_t table_size =
		table_len * sizeof(struct wyo_linux_dmabuf_feedback_v1_table_entry);
	int rw_fd, ro_fd;
	if (!allocate_shm_file_pair(table_size, &rw_fd, &ro_fd)) {
		fprintf(stderr, "Failed to allocate shm file for format table");
		return NULL;
	}

	struct wyo_linux_dmabuf_feedback_v1_table_entry *table =
		mmap(NULL, table_size, PROT_READ | PROT_WRITE, MAP_SHARED, rw_fd, 0);
	if (table == MAP_FAILED) {
		fprintf(stderr, "mmap failed");
		close(rw_fd);
		close(ro_fd);
		goto err_all_formats;
	}

	close(rw_fd);

	size_t n = 0;
	for (size_t i = 0; i < all_formats.len; i++) {
		const struct wlr_drm_format *fmt = &all_formats.formats[i];

		for (size_t k = 0; k < fmt->len; k++) {
			table[n] = (struct wyo_linux_dmabuf_feedback_v1_table_entry){
				.format = fmt->format,
				.modifier = fmt->modifiers[k],
			};
			n++;
		}
	}
	assert(n == table_len);

	munmap(table, table_size);

	struct wyo_linux_dmabuf_feedback_v1_compiled *compiled = calloc(1, sizeof(*compiled) +
		tranches_len * sizeof(struct wyo_linux_dmabuf_feedback_v1_compiled_tranche));
	if (compiled == NULL) {
		close(ro_fd);
		goto err_all_formats;
	}

	compiled->main_device = feedback->main_device;
	compiled->tranches_len = tranches_len;
	compiled->table_fd = ro_fd;
	compiled->table_size = table_size;

	// Build the indices lists for all tranches
	for (size_t i = 0; i < tranches_len; i++) {
		const struct wyo_linux_dmabuf_feedback_v1_tranche *tranche = &tranches[i];
		struct wyo_linux_dmabuf_feedback_v1_compiled_tranche *compiled_tranche =
			&compiled->tranches[i];

		compiled_tranche->target_device = tranche->target_device;
		compiled_tranche->flags = tranche->flags;

		wl_array_init(&compiled_tranche->indices);
		if (!wl_array_add(&compiled_tranche->indices, table_len * sizeof(uint16_t))) {
			fprintf(stderr, "Failed to allocate tranche indices array");
			goto error_compiled;
		}

		n = 0;
		uint16_t *indices = compiled_tranche->indices.data;
		for (size_t j = 0; j < tranche->formats.len; j++) {
			const struct wlr_drm_format *fmt = &tranche->formats.formats[j];
			for (size_t k = 0; k < fmt->len; k++) {
				ssize_t index = get_drm_format_set_index(
					&all_formats, fmt->format, fmt->modifiers[k]);
				if (index < 0) {
					fprintf(stderr, "Format 0x%" PRIX32 " and modifier "
						"0x%" PRIX64 " are in tranche #%zu but are missing "
						"from the fallback tranche",
						fmt->format, fmt->modifiers[k], i);
					goto error_compiled;
				}
				indices[n] = index;
				n++;
			}
		}
		compiled_tranche->indices.size = n * sizeof(uint16_t);
	}

	wyo_drm_format_set_finish(&all_formats);

	return compiled;

error_compiled:
	close(compiled->table_fd);
	free(compiled);
err_all_formats:
	wyo_drm_format_set_finish(&all_formats);
	return NULL;
}

static void compiled_feedback_destroy(
		struct wyo_linux_dmabuf_feedback_v1_compiled *feedback) {
	if (feedback == NULL) {
		return;
	}
	for (size_t i = 0; i < feedback->tranches_len; i++) {
		wl_array_release(&feedback->tranches[i].indices);
	}
	close(feedback->table_fd);
	free(feedback);
}

static void feedback_tranche_send(
		const struct wyo_linux_dmabuf_feedback_v1_compiled_tranche *tranche,
		struct wl_resource *resource) {
	struct wl_array dev_array = {
		.size = sizeof(tranche->target_device),
		.data = (void *)&tranche->target_device,
	};
	zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(resource, &dev_array);
	zwp_linux_dmabuf_feedback_v1_send_tranche_flags(resource, tranche->flags);
	zwp_linux_dmabuf_feedback_v1_send_tranche_formats(resource,
		(struct wl_array *)&tranche->indices);
	zwp_linux_dmabuf_feedback_v1_send_tranche_done(resource);
}

static void feedback_send(const struct wyo_linux_dmabuf_feedback_v1_compiled *feedback,
		struct wl_resource *resource) {
	struct wl_array dev_array = {
		.size = sizeof(feedback->main_device),
		.data = (void *)&feedback->main_device,
	};
	zwp_linux_dmabuf_feedback_v1_send_main_device(resource, &dev_array);

	zwp_linux_dmabuf_feedback_v1_send_format_table(resource,
		feedback->table_fd, feedback->table_size);

	for (size_t i = 0; i < feedback->tranches_len; i++) {
		feedback_tranche_send(&feedback->tranches[i], resource);
	}

	zwp_linux_dmabuf_feedback_v1_send_done(resource);
}

static void linux_dmabuf_get_default_feedback(struct wl_client *client,
		struct wl_resource *resource, uint32_t id) {
	struct wyo_linux_dmabuf_v1 *linux_dmabuf =
		linux_dmabuf_from_resource(resource);

	uint32_t version = wl_resource_get_version(resource);
	struct wl_resource *feedback_resource = wl_resource_create(client,
		&zwp_linux_dmabuf_feedback_v1_interface, version, id);
	if (feedback_resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(feedback_resource, &linux_dmabuf_feedback_impl,
		NULL, NULL);

	feedback_send(linux_dmabuf->default_feedback, feedback_resource);
}

static void surface_destroy(struct wyo_linux_dmabuf_v1_surface *surface) {
	struct wl_resource *resource, *resource_tmp;
	wl_resource_for_each_safe(resource, resource_tmp, &surface->feedback_resources) {
		struct wl_list *link = wl_resource_get_link(resource);
		wl_list_remove(link);
		wl_list_init(link);
	}

	compiled_feedback_destroy(surface->feedback);

	wyo_addon_finish(&surface->addon);
	wl_list_remove(&surface->link);
	free(surface);
}

static void surface_addon_destroy(struct wlr_addon *addon) {
	struct wyo_linux_dmabuf_v1_surface *surface =
		wl_container_of(addon, surface, addon);
	surface_destroy(surface);
}

static const struct wlr_addon_interface ldm_addon_impl = {
	.name = "wyo_linux_dmabuf_v1_surface",
	.destroy = surface_addon_destroy,
};

static struct wyo_linux_dmabuf_v1_surface *surface_get_or_create(
		struct wyo_linux_dmabuf_v1 *linux_dmabuf,
		struct wyo_surface *wyo_surface) {
	struct wlr_addon *addon =
		wyo_addon_find(&wyo_surface->addons, linux_dmabuf, &ldm_addon_impl);
	if (addon != NULL) {
		struct wyo_linux_dmabuf_v1_surface *surface =
			wl_container_of(addon, surface, addon);
		return surface;
	}

	struct wyo_linux_dmabuf_v1_surface *surface = calloc(1, sizeof(*surface));
	if (surface == NULL) {
		return NULL;
	}

	surface->surface = wyo_surface;
	surface->linux_dmabuf = linux_dmabuf;
	wl_list_init(&surface->feedback_resources);
	wyo_addon_init(&surface->addon, &wyo_surface->addons, linux_dmabuf,
		&ldm_addon_impl);
	wl_list_insert(&linux_dmabuf->surfaces, &surface->link);

	return surface;
}

static const struct wyo_linux_dmabuf_feedback_v1_compiled *surface_get_feedback(
		struct wyo_linux_dmabuf_v1_surface *surface) {
	if (surface->feedback != NULL) {
		return surface->feedback;
	}
	return surface->linux_dmabuf->default_feedback;
}

static void surface_feedback_handle_resource_destroy(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
}

static void linux_dmabuf_get_surface_feedback(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *surface_resource) {
	struct wyo_linux_dmabuf_v1 *linux_dmabuf =
		linux_dmabuf_from_resource(resource);
	struct wyo_surface *wyo_surface = wyo_surface_from_resource(surface_resource);

	struct wyo_linux_dmabuf_v1_surface *surface =
		surface_get_or_create(linux_dmabuf, wyo_surface);
	if (surface == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	uint32_t version = wl_resource_get_version(resource);
	struct wl_resource *feedback_resource = wl_resource_create(client,
		&zwp_linux_dmabuf_feedback_v1_interface, version, id);
	if (feedback_resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(feedback_resource, &linux_dmabuf_feedback_impl,
		NULL, surface_feedback_handle_resource_destroy);
	wl_list_insert(&surface->feedback_resources, wl_resource_get_link(feedback_resource));

	feedback_send(surface_get_feedback(surface), feedback_resource);
}

static void linux_dmabuf_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zwp_linux_dmabuf_v1_interface linux_dmabuf_impl = {
	.destroy = linux_dmabuf_destroy,
	.create_params = linux_dmabuf_create_params,
	.get_default_feedback = linux_dmabuf_get_default_feedback,
	.get_surface_feedback = linux_dmabuf_get_surface_feedback,
};

static void linux_dmabuf_send_modifiers(struct wl_resource *resource,
		const struct wlr_drm_format *fmt) {
	if (wl_resource_get_version(resource) < ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION) {
		if (wyo_drm_format_has(fmt, DRM_FORMAT_MOD_INVALID)) {
			zwp_linux_dmabuf_v1_send_format(resource, fmt->format);
		}
		return;
	}

	// In case only INVALID and LINEAR are advertised, send INVALID only due to XWayland:
	// https://gitlab.freedesktop.org/xorg/xserver/-/issues/1166
	if (fmt->len == 2 && wyo_drm_format_has(fmt, DRM_FORMAT_MOD_INVALID)
			&& wyo_drm_format_has(fmt, DRM_FORMAT_MOD_LINEAR)) {
		uint64_t mod = DRM_FORMAT_MOD_INVALID;
		zwp_linux_dmabuf_v1_send_modifier(resource, fmt->format,
			mod >> 32, mod & 0xFFFFFFFF);
		return;
	}

	for (size_t i = 0; i < fmt->len; i++) {
		uint64_t mod = fmt->modifiers[i];
		zwp_linux_dmabuf_v1_send_modifier(resource, fmt->format,
			mod >> 32, mod & 0xFFFFFFFF);
	}
}

static void linux_dmabuf_send_formats(struct wyo_linux_dmabuf_v1 *linux_dmabuf,
		struct wl_resource *resource) {
	for (size_t i = 0; i < linux_dmabuf->default_formats.len; i++) {
		const struct wlr_drm_format *fmt = &linux_dmabuf->default_formats.formats[i];
		linux_dmabuf_send_modifiers(resource, fmt);
	}
}

static void linux_dmabuf_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wyo_linux_dmabuf_v1 *linux_dmabuf = data;

	struct wl_resource *resource = wl_resource_create(client,
		&zwp_linux_dmabuf_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &linux_dmabuf_impl,
		linux_dmabuf, NULL);

	if (version < ZWP_LINUX_DMABUF_V1_GET_DEFAULT_FEEDBACK_SINCE_VERSION) {
		linux_dmabuf_send_formats(linux_dmabuf, resource);
	}
}

static struct wlr_buffer *buffer_from_resource(struct wl_resource *resource) {
	struct wlr_dmabuf_v1_buffer *buffer =
		wlr_dmabuf_v1_buffer_try_from_buffer_resource(resource);
	assert(buffer != NULL);
	return &buffer->base;
}

static const struct wlr_buffer_resource_interface buffer_resource_interface = {
	.name = "wlr_dmabuf_v1_buffer",
	.is_instance = buffer_resource_is_instance,
	.from_resource = buffer_from_resource,
};

static void linux_dmabuf_v1_destroy(struct wyo_linux_dmabuf_v1 *linux_dmabuf) {
	wl_signal_emit_mutable(&linux_dmabuf->events.destroy, linux_dmabuf);

	assert(wl_list_empty(&linux_dmabuf->events.destroy.listener_list));

	struct wyo_linux_dmabuf_v1_surface *surface, *surface_tmp;
	wl_list_for_each_safe(surface, surface_tmp, &linux_dmabuf->surfaces, link) {
		surface_destroy(surface);
	}

	compiled_feedback_destroy(linux_dmabuf->default_feedback);
	wyo_drm_format_set_finish(&linux_dmabuf->default_formats);
	if (linux_dmabuf->main_device_fd >= 0) {
		close(linux_dmabuf->main_device_fd);
	}

	wl_list_remove(&linux_dmabuf->display_destroy.link);

	wl_global_destroy(linux_dmabuf->global);
	free(linux_dmabuf);
}

static void handle_display_destroy(struct wl_listener *listener, void *data) {
	struct wyo_linux_dmabuf_v1 *linux_dmabuf =
		wl_container_of(listener, linux_dmabuf, display_destroy);
	linux_dmabuf_v1_destroy(linux_dmabuf);
}

static bool set_default_feedback(struct wyo_linux_dmabuf_v1 *linux_dmabuf,
		const struct wyo_linux_dmabuf_feedback_v1 *feedback) {
	struct wyo_linux_dmabuf_feedback_v1_compiled *compiled = feedback_compile(feedback);
	if (compiled == NULL) {
		return false;
	}

	drmDevice *device = NULL;
	if (drmGetDeviceFromDevId(feedback->main_device, 0, &device) != 0) {
		fprintf(stderr, "drmGetDeviceFromDevId failed");
		goto error_compiled;
	}

	int main_device_fd = -1;
	if (device->available_nodes & (1 << DRM_NODE_RENDER)) {
		const char *name = device->nodes[DRM_NODE_RENDER];
		main_device_fd = open(name, O_RDWR | O_CLOEXEC);
		drmFreeDevice(&device);
		if (main_device_fd < 0) {
			fprintf(stderr, "Failed to open DRM device %s", name);
			goto error_compiled;
		}
	} else {
		// Likely a split display/render setup. Unfortunately we have no way to
		// get back the proper render node used by the renderer under-the-hood.
		// TODO: drop once mesa!24825 is widespread
		assert(device->available_nodes & (1 << DRM_NODE_PRIMARY));
		fprintf(stderr, "DRM device %s has no render node, "
			"skipping DMA-BUF import checks", device->nodes[DRM_NODE_PRIMARY]);
		drmFreeDevice(&device);
	}

	size_t tranches_len =
		feedback->tranches.size / sizeof(struct wyo_linux_dmabuf_feedback_v1_tranche);
	const struct wyo_linux_dmabuf_feedback_v1_tranche *tranches = feedback->tranches.data;
	struct wlr_drm_format_set formats = {0};
	for (size_t i = 0; i < tranches_len; i++) {
		const struct wyo_linux_dmabuf_feedback_v1_tranche *tranche = &tranches[i];

		if (!wyo_drm_format_set_union(&formats, &formats, &tranche->formats)) {
			goto error_formats;
		}
	}

	compiled_feedback_destroy(linux_dmabuf->default_feedback);
	linux_dmabuf->default_feedback = compiled;

	if (linux_dmabuf->main_device_fd >= 0) {
		close(linux_dmabuf->main_device_fd);
	}
	linux_dmabuf->main_device_fd = main_device_fd;

	wyo_drm_format_set_finish(&linux_dmabuf->default_formats);
	linux_dmabuf->default_formats = formats;

	return true;

error_formats:
	wyo_drm_format_set_finish(&formats);
error_compiled:
	compiled_feedback_destroy(compiled);
	return false;
}

struct wyo_linux_dmabuf_v1 *wyo_linux_dmabuf_v1_create(struct wl_display *display,
		uint32_t version, const struct wyo_linux_dmabuf_feedback_v1 *default_feedback) {
	assert(version <= LINUX_DMABUF_VERSION);

	struct wyo_linux_dmabuf_v1 *linux_dmabuf = calloc(1, sizeof(*linux_dmabuf));
	if (linux_dmabuf == NULL) {
		fprintf(stderr, "could not create simple dmabuf manager");
		return NULL;
	}
	linux_dmabuf->main_device_fd = -1;

	wl_list_init(&linux_dmabuf->surfaces);

	wl_signal_init(&linux_dmabuf->events.destroy);

	linux_dmabuf->global = wl_global_create(display, &zwp_linux_dmabuf_v1_interface,
		version, linux_dmabuf, linux_dmabuf_bind);
	if (!linux_dmabuf->global) {
		fprintf(stderr, "could not create linux dmabuf v1 wl global");
		goto error_linux_dmabuf;
	}

	if (!set_default_feedback(linux_dmabuf, default_feedback)) {
		goto error_global;
	}

	linux_dmabuf->display_destroy.notify = handle_display_destroy;
	wl_display_add_destroy_listener(display, &linux_dmabuf->display_destroy);

	wyo_linux_dmabuf_v1_set_check_dmabuf_callback(linux_dmabuf,
		check_import_dmabuf, linux_dmabuf);

	wyo_buffer_register_resource_interface(&buffer_resource_interface);

	return linux_dmabuf;

error_global:
	wl_global_destroy(linux_dmabuf->global);
error_linux_dmabuf:
	free(linux_dmabuf);
	return NULL;
}

struct wyo_linux_dmabuf_v1 *wyo_linux_dmabuf_v1_create_with_renderer(struct wl_display *display,
		uint32_t version, struct wlr_renderer *renderer) {
	const struct wyo_linux_dmabuf_feedback_v1_init_options options = {
		.main_renderer = renderer,
	};
	struct wyo_linux_dmabuf_feedback_v1 feedback = {0};
	if (!wyo_linux_dmabuf_feedback_v1_init_with_options(&feedback, &options)) {
		return NULL;
	}
	struct wyo_linux_dmabuf_v1 *linux_dmabuf =
		wyo_linux_dmabuf_v1_create(display, version, &feedback);
	wyo_linux_dmabuf_feedback_v1_finish(&feedback);
	return linux_dmabuf;
}

void wyo_linux_dmabuf_v1_set_check_dmabuf_callback(struct wyo_linux_dmabuf_v1 *linux_dmabuf,
		bool (*callback)(struct wlr_dmabuf_attributes *attribs, void *data), void *data) {
	assert(callback);
	linux_dmabuf->check_dmabuf_callback = callback;
	linux_dmabuf->check_dmabuf_callback_data = data;
}

bool wyo_linux_dmabuf_v1_set_surface_feedback(
		struct wyo_linux_dmabuf_v1 *linux_dmabuf,
		struct wyo_surface *wyo_surface,
		const struct wyo_linux_dmabuf_feedback_v1 *feedback) {
	struct wyo_linux_dmabuf_v1_surface *surface =
		surface_get_or_create(linux_dmabuf, wyo_surface);
	if (surface == NULL) {
		return false;
	}

	struct wyo_linux_dmabuf_feedback_v1_compiled *compiled = NULL;
	if (feedback != NULL) {
		compiled = feedback_compile(feedback);
		if (compiled == NULL) {
			return false;
		}
	}

	compiled_feedback_destroy(surface->feedback);
	surface->feedback = compiled;

	struct wl_resource *resource;
	wl_resource_for_each(resource, &surface->feedback_resources) {
		feedback_send(surface_get_feedback(surface), resource);
	}

	return true;
}

struct wyo_linux_dmabuf_feedback_v1_tranche *wyo_linux_dmabuf_feedback_add_tranche(
		struct wyo_linux_dmabuf_feedback_v1 *feedback) {
	struct wyo_linux_dmabuf_feedback_v1_tranche *tranche =
		wl_array_add(&feedback->tranches, sizeof(*tranche));
	if (tranche == NULL) {
		fprintf(stderr, "Allocation failed");
		return NULL;
	}
	*tranche = (struct wyo_linux_dmabuf_feedback_v1_tranche){0};
	return tranche;
}

void wyo_linux_dmabuf_feedback_v1_finish(struct wyo_linux_dmabuf_feedback_v1 *feedback) {
	struct wyo_linux_dmabuf_feedback_v1_tranche *tranche;
	wl_array_for_each(tranche, &feedback->tranches) {
		wyo_drm_format_set_finish(&tranche->formats);
	}
	wl_array_release(&feedback->tranches);
}

static bool devid_from_fd(int fd, dev_t *devid) {
	struct stat stat;
	if (fstat(fd, &stat) != 0) {
		fprintf(stderr, "fstat failed");
		return false;
	}
	*devid = stat.st_rdev;
	return true;
}

static bool is_secondary_drm_backend(struct wlr_backend *backend) {
#if WLR_HAS_DRM_BACKEND
	return wyo_backend_is_drm(backend) &&
		wyo_drm_backend_get_parent(backend) != NULL;
#else
	return false;
#endif
}

bool wyo_linux_dmabuf_feedback_v1_init_with_options(struct wyo_linux_dmabuf_feedback_v1 *feedback,
		const struct wyo_linux_dmabuf_feedback_v1_init_options *options) {
	assert(options->main_renderer != NULL);
	assert(options->scanout_primary_output == NULL ||
		options->output_layer_feedback_event == NULL);

	*feedback = (struct wyo_linux_dmabuf_feedback_v1){0};

	int renderer_drm_fd = wyo_renderer_get_drm_fd(options->main_renderer);
	if (renderer_drm_fd < 0) {
		fprintf(stderr, "Failed to get renderer DRM FD");
		goto error;
	}
	dev_t renderer_dev;
	if (!devid_from_fd(renderer_drm_fd, &renderer_dev)) {
		goto error;
	}

	feedback->main_device = renderer_dev;

	const struct wlr_drm_format_set *renderer_formats =
		wyo_renderer_get_texture_formats(options->main_renderer, WLR_BUFFER_CAP_DMABUF);
	if (renderer_formats == NULL) {
		fprintf(stderr, "Failed to get renderer DMA-BUF texture formats");
		goto error;
	}

	if (options->output_layer_feedback_event != NULL) {
		const struct wyo_output_layer_feedback_event *event = options->output_layer_feedback_event;

		struct wyo_linux_dmabuf_feedback_v1_tranche *tranche =
			wyo_linux_dmabuf_feedback_add_tranche(feedback);
		if (tranche == NULL) {
			goto error;
		}

		tranche->target_device = event->target_device;
		tranche->flags = ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT;
		if (!wyo_drm_format_set_intersect(&tranche->formats, event->formats, renderer_formats)) {
			fprintf(stderr, "Failed to intersect renderer and scanout formats");
			goto error;
		}
	} else if (options->scanout_primary_output != NULL &&
			!is_secondary_drm_backend(options->scanout_primary_output->backend)) {
		int backend_drm_fd = wyo_backend_get_drm_fd(options->scanout_primary_output->backend);
		if (backend_drm_fd < 0) {
			fprintf(stderr, "Failed to get backend DRM FD");
			goto error;
		}
		dev_t backend_dev;
		if (!devid_from_fd(backend_drm_fd, &backend_dev)) {
			goto error;
		}

		const struct wlr_drm_format_set *scanout_formats =
			wyo_output_get_primary_formats(options->scanout_primary_output, WLR_BUFFER_CAP_DMABUF);
		if (scanout_formats == NULL) {
			fprintf(stderr, "Failed to get output primary DMA-BUF formats");
			goto error;
		}

		struct wyo_linux_dmabuf_feedback_v1_tranche *tranche =
			wyo_linux_dmabuf_feedback_add_tranche(feedback);
		if (tranche == NULL) {
			goto error;
		}

		tranche->target_device = backend_dev;
		tranche->flags = ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT;
		if (!wyo_drm_format_set_intersect(&tranche->formats, scanout_formats, renderer_formats)) {
			fprintf(stderr, "Failed to intersect renderer and scanout formats");
			goto error;
		}
	}

	struct wyo_linux_dmabuf_feedback_v1_tranche *tranche =
		wyo_linux_dmabuf_feedback_add_tranche(feedback);
	if (tranche == NULL) {
		goto error;
	}

	tranche->target_device = renderer_dev;
	if (!wyo_drm_format_set_copy(&tranche->formats, renderer_formats)) {
		goto error;
	}

	return true;

error:
	wyo_linux_dmabuf_feedback_v1_finish(feedback);
	return false;
}

#pragma GCC diagnostic pop
#pragma GCC diagnostic pop

/* Backend core and headless backend, ported in-tree from wlroots 0.20.2 (MIT). */
/* Bridges/helpers for the backend port (removed as backends are ported). */
static int64_t get_current_time_msec(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
/* DRM backend monitor creation is provided by the DRM backend port below. */

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#if WLR_HAS_SESSION
#endif

#if WLR_HAS_DRM_BACKEND
#endif

#if WLR_HAS_LIBINPUT_BACKEND
#endif

#if WLR_HAS_X11_BACKEND
#endif

#define WAIT_SESSION_TIMEOUT 10000 // ms

void wyo_backend_init(struct wlr_backend *backend,
		const struct wlr_backend_impl *impl) {
	*backend = (struct wlr_backend){
		.impl = impl,
	};
	wl_signal_init(&backend->events.destroy);
	wl_signal_init(&backend->events.new_input);
	wl_signal_init(&backend->events.new_output);
}

void wyo_backend_finish(struct wlr_backend *backend) {
	wl_signal_emit_mutable(&backend->events.destroy, backend);

	assert(wl_list_empty(&backend->events.destroy.listener_list));
	assert(wl_list_empty(&backend->events.new_input.listener_list));
	assert(wl_list_empty(&backend->events.new_output.listener_list));
}

bool wyo_backend_start(struct wlr_backend *backend) {
	if (backend->impl->start) {
		return backend->impl->start(backend);
	}
	return true;
}

void wlr_backend_destroy(struct wlr_backend *backend) {
	if (!backend) {
		return;
	}

	if (backend->impl && backend->impl->destroy) {
		backend->impl->destroy(backend);
	} else {
		free(backend);
	}
}

static struct wlr_session *session_create_and_wait(struct wl_event_loop *loop) {
#if WLR_HAS_SESSION
	struct wlr_session *session = wyo_session_create(loop);

	if (!session) {
		fprintf(stderr, "Failed to start a session");
		return NULL;
	}

	if (!session->active) {
		fprintf(stderr, "Waiting for a session to become active");

		int64_t started_at = get_current_time_msec();
		int64_t timeout = WAIT_SESSION_TIMEOUT;

		while (!session->active) {
			int ret = wl_event_loop_dispatch(loop, (int)timeout);
			if (ret < 0) {
				fprintf(stderr, "Failed to wait for session active: "
					"wl_event_loop_dispatch failed");
				return NULL;
			}

			int64_t now = get_current_time_msec();
			if (now >= started_at + WAIT_SESSION_TIMEOUT) {
				break;
			}
			timeout = started_at + WAIT_SESSION_TIMEOUT - now;
		}

		if (!session->active) {
			fprintf(stderr, "Timeout waiting session to become active");
			return NULL;
		}
	}

	return session;
#else
	fprintf(stderr, "Cannot create session: disabled at compile-time");
	return NULL;
#endif
}

int wyo_backend_get_drm_fd(struct wlr_backend *backend) {
	if (!backend->impl->get_drm_fd) {
		return -1;
	}
	return backend->impl->get_drm_fd(backend);
}

static size_t parse_outputs_env(const char *name) {
	const char *outputs_str = getenv(name);
	if (outputs_str == NULL) {
		return 1;
	}

	char *end;
	int outputs = (int)strtol(outputs_str, &end, 10);
	if (*end || outputs < 0) {
		fprintf(stderr, "%s specified with invalid integer, ignoring", name);
		return 1;
	}

	return outputs;
}

/**
 * Helper to destroy the multi backend when one of its nested backends is
 * destroyed.
 */
struct wlr_auto_backend_monitor {
	struct wlr_backend *multi;
	struct wlr_backend *primary;

	struct wl_listener multi_destroy;
	struct wl_listener primary_destroy;
};

static void auto_backend_monitor_destroy(struct wlr_auto_backend_monitor *monitor) {
	wl_list_remove(&monitor->multi_destroy.link);
	wl_list_remove(&monitor->primary_destroy.link);
	free(monitor);
}

static void monitor_handle_multi_destroy(struct wl_listener *listener, void *data) {
	struct wlr_auto_backend_monitor *monitor = wl_container_of(listener, monitor, multi_destroy);
	auto_backend_monitor_destroy(monitor);
}

static void monitor_handle_primary_destroy(struct wl_listener *listener, void *data) {
	struct wlr_auto_backend_monitor *monitor = wl_container_of(listener, monitor, primary_destroy);
	wlr_backend_destroy(monitor->multi);
}

static struct wlr_auto_backend_monitor *auto_backend_monitor_create(
		struct wlr_backend *multi, struct wlr_backend *primary) {
	struct wlr_auto_backend_monitor *monitor = calloc(1, sizeof(*monitor));
	if (monitor == NULL) {
		return NULL;
	}

	monitor->multi = multi;
	monitor->primary = primary;

	monitor->multi_destroy.notify = monitor_handle_multi_destroy;
	wl_signal_add(&multi->events.destroy, &monitor->multi_destroy);

	monitor->primary_destroy.notify = monitor_handle_primary_destroy;
	wl_signal_add(&primary->events.destroy, &monitor->primary_destroy);

	return monitor;
}

static struct wlr_backend *attempt_wl_backend(struct wl_event_loop *loop) {
	struct wlr_backend *backend = wyo_wl_backend_create(loop, NULL);
	if (backend == NULL) {
		return NULL;
	}

	size_t outputs = parse_outputs_env("WLR_WL_OUTPUTS");
	for (size_t i = 0; i < outputs; ++i) {
		wyo_wl_output_create(backend);
	}

	return backend;
}

static struct wlr_backend *attempt_x11_backend(struct wl_event_loop *loop,
		const char *x11_display) {
#if WLR_HAS_X11_BACKEND
	struct wlr_backend *backend = wlr_x11_backend_create(loop, x11_display);
	if (backend == NULL) {
		return NULL;
	}

	size_t outputs = parse_outputs_env("WLR_X11_OUTPUTS");
	for (size_t i = 0; i < outputs; ++i) {
		wlr_x11_output_create(backend);
	}

	return backend;
#else
	fprintf(stderr, "Cannot create X11 backend: disabled at compile-time");
	return NULL;
#endif
}

static struct wlr_backend *attempt_headless_backend(struct wl_event_loop *loop) {
	struct wlr_backend *backend = wyo_headless_backend_create(loop);
	if (backend == NULL) {
		return NULL;
	}

	size_t outputs = parse_outputs_env("WLR_HEADLESS_OUTPUTS");
	for (size_t i = 0; i < outputs; ++i) {
		wyo_headless_add_output(backend, 1280, 720);
	}

	return backend;
}

static struct wlr_backend *attempt_drm_backend(struct wlr_backend *backend, struct wlr_session *session) {
#if WLR_HAS_DRM_BACKEND
	struct wlr_device *gpus[8];
	ssize_t num_gpus = wyo_session_find_gpus(session, 8, gpus);
	if (num_gpus < 0) {
		fprintf(stderr, "Failed to find GPUs");
		return NULL;
	}

	if (num_gpus == 0) {
		fprintf(stderr, "Found 0 GPUs, cannot create backend");
		return NULL;
	} else {
		fprintf(stderr, "Found %zu GPUs", num_gpus);
	}

	struct wlr_backend *primary_drm = NULL;
	for (size_t i = 0; i < (size_t)num_gpus; ++i) {
		struct wlr_backend *drm = wyo_drm_backend_create(session, gpus[i], primary_drm);
		if (!drm) {
			fprintf(stderr, "Failed to create DRM backend");
			continue;
		}

		if (!primary_drm) {
			primary_drm = drm;
		}

		wyo_multi_backend_add(backend, drm);
	}
	if (!primary_drm) {
		fprintf(stderr, "Could not successfully create backend on any GPU");
		return NULL;
	}

	if (getenv("WLR_DRM_DEVICES") == NULL) {
		drm_backend_monitor_create(backend, primary_drm, session);
	}

	return primary_drm;
#else
	fprintf(stderr, "Cannot create DRM backend: disabled at compile-time");
	return NULL;
#endif
}

static struct wlr_backend *attempt_libinput_backend(struct wlr_session *session) {
#if WLR_HAS_LIBINPUT_BACKEND
	return wyo_libinput_backend_create(session);
#else
	fprintf(stderr, "Cannot create libinput backend: disabled at compile-time");
	return NULL;
#endif
}

static bool attempt_backend_by_name(struct wl_event_loop *loop,
		struct wlr_backend *multi, char *name,
		struct wlr_session **session_ptr) {
	struct wlr_backend *backend = NULL;
	if (strcmp(name, "wayland") == 0) {
		backend = attempt_wl_backend(loop);
	} else if (strcmp(name, "x11") == 0) {
		backend = attempt_x11_backend(loop, NULL);
	} else if (strcmp(name, "headless") == 0) {
		backend = attempt_headless_backend(loop);
	} else if (strcmp(name, "drm") == 0 || strcmp(name, "libinput") == 0) {
		// DRM and libinput need a session
		if (*session_ptr == NULL) {
			*session_ptr = session_create_and_wait(loop);
			if (*session_ptr == NULL) {
				fprintf(stderr, "failed to start a session");
				return false;
			}
		}

		if (strcmp(name, "libinput") == 0) {
			backend = attempt_libinput_backend(*session_ptr);
		} else {
			// attempt_drm_backend() adds the multi drm backends itself
			return attempt_drm_backend(multi, *session_ptr) != NULL;
		}
	} else {
		fprintf(stderr, "unrecognized backend '%s'", name);
		return false;
	}
	if (backend == NULL) {
		return false;
	}

	return wyo_multi_backend_add(multi, backend);
}

struct wlr_backend *wyo_backend_autocreate(struct wl_event_loop *loop,
		struct wlr_session **session_ptr) {
	if (session_ptr != NULL) {
		*session_ptr = NULL;
	}

	struct wlr_session *session = NULL;
	struct wlr_backend *multi = wyo_multi_backend_create(loop);
	if (!multi) {
		fprintf(stderr, "could not allocate multibackend");
		return NULL;
	}

	char *names = getenv("WLR_BACKENDS");
	if (names) {
		fprintf(stderr, "Loading user-specified backends due to WLR_BACKENDS: %s",
			names);

		names = strdup(names);
		if (names == NULL) {
			fprintf(stderr, "allocation failed");
			goto error;
		}

		char *saveptr;
		char *name = strtok_r(names, ",", &saveptr);
		while (name != NULL) {
			if (!attempt_backend_by_name(loop, multi, name, &session)) {
				fprintf(stderr, "failed to add backend '%s'", name);
				free(names);
				goto error;
			}

			name = strtok_r(NULL, ",", &saveptr);
		}

		free(names);
		goto success;
	}

	if (getenv("WAYLAND_DISPLAY") || getenv("WAYLAND_SOCKET")) {
		struct wlr_backend *wl_backend = attempt_wl_backend(loop);
		if (!wl_backend) {
			goto error;
		}
		wyo_multi_backend_add(multi, wl_backend);

		if (!auto_backend_monitor_create(multi, wl_backend)) {
			goto error;
		}

		goto success;
	}

	const char *x11_display = getenv("DISPLAY");
	if (x11_display) {
		struct wlr_backend *x11_backend = attempt_x11_backend(loop, x11_display);
		if (!x11_backend) {
			goto error;
		}
		wyo_multi_backend_add(multi, x11_backend);

		if (!auto_backend_monitor_create(multi, x11_backend)) {
			goto error;
		}

		goto success;
	}

	// Attempt DRM+libinput
	session = session_create_and_wait(loop);
	if (!session) {
		fprintf(stderr, "Failed to start a DRM session");
		goto error;
	}

	struct wlr_backend *libinput = attempt_libinput_backend(session);
	if (libinput) {
		wyo_multi_backend_add(multi, libinput);
		if (!auto_backend_monitor_create(multi, libinput)) {
			goto error;
		}
	} else if (wyo_env_parse_bool_common("WLR_LIBINPUT_NO_DEVICES")) {
		fprintf(stderr, "WLR_LIBINPUT_NO_DEVICES is set, "
			"starting without libinput backend");
	} else {
		fprintf(stderr, "Failed to start libinput backend");
		fprintf(stderr, "Set WLR_LIBINPUT_NO_DEVICES=1 to skip libinput");
		goto error;
	}

	struct wlr_backend *primary_drm = attempt_drm_backend(multi, session);
	if (primary_drm == NULL) {
		fprintf(stderr, "Failed to open any DRM device");
		goto error;
	}

	if (!auto_backend_monitor_create(multi, primary_drm)) {
		goto error;
	}

success:
	if (session_ptr != NULL) {
		*session_ptr = session;
	}
	return multi;

error:
	wlr_backend_destroy(multi);
#if WLR_HAS_SESSION
	wyo_session_destroy(session);
#endif
	return NULL;
}

bool wyo_backend_test(struct wlr_backend *backend,
		const struct wlr_backend_output_state *states, size_t states_len) {
	if (backend->impl->test) {
		return backend->impl->test(backend, states, states_len);
	}

	for (size_t i = 0; i < states_len; i++) {
		const struct wlr_backend_output_state *state = &states[i];
		assert(state->output->backend == backend);
		if (!wyo_output_test_state((struct wyo_output *)states[i].output, (struct wyo_output_state *)&state->base)) {
			return false;
		}
	}

	return true;
}

bool wyo_backend_commit(struct wlr_backend *backend,
		const struct wlr_backend_output_state *states, size_t states_len) {
	if (!backend->impl->commit) {
		for (size_t i = 0; i < states_len; i++) {
			const struct wlr_backend_output_state *state = &states[i];
			if (!wyo_output_commit_state((struct wyo_output *)state->output, (struct wyo_output_state *)&state->base)) {
				return false;
			}
		}

		return true;
	}

	for (size_t i = 0; i < states_len; i++) {
		const struct wlr_backend_output_state *state = &states[i];
		if (!output_prepare_commit((struct wyo_output *)state->output, (struct wyo_output_state *)&state->base)) {
			return false;
		}
	}

	if (!backend->impl->commit(backend, states, states_len)) {
		return false;
	}

	for (size_t i = 0; i < states_len; i++) {
		const struct wlr_backend_output_state *state = &states[i];
		output_apply_commit((struct wyo_output *)state->output, (struct wyo_output_state *)&state->base);
	}

	for (size_t i = 0; i < states_len; i++) {
		const struct wlr_backend_output_state *state = &states[i];
		output_send_commit_event((struct wyo_output *)state->output, (struct wyo_output_state *)&state->base);
	}

	return true;
}

struct wyo_headless_backend *headless_backend_from_backend(
		struct wlr_backend *wlr_backend) {
	assert(wlr_backend_is_headless(wlr_backend));
	struct wyo_headless_backend *backend = wl_container_of(wlr_backend, backend, backend);
	return backend;
}

static bool backend_start(struct wlr_backend *wlr_backend) {
	struct wyo_headless_backend *backend =
		headless_backend_from_backend(wlr_backend);
	fprintf(stderr, "Starting headless backend");

	struct wyo_headless_output *output;
	wl_list_for_each(output, &backend->outputs, link) {
		wl_signal_emit_mutable(&backend->backend.events.new_output,
			&output->wlr_output);
	}

	backend->started = true;
	return true;
}

static void backend_destroy(struct wlr_backend *wlr_backend) {
	struct wyo_headless_backend *backend =
		headless_backend_from_backend(wlr_backend);
	if (!wlr_backend) {
		return;
	}

	wyo_backend_finish(wlr_backend);

	struct wyo_headless_output *output, *output_tmp;
	wl_list_for_each_safe(output, output_tmp, &backend->outputs, link) {
		wyo_output_destroy(&output->wlr_output);
	}

	wl_list_remove(&backend->event_loop_destroy.link);

	free(backend);
}

static const struct wlr_backend_impl backend_impl = {
	.start = backend_start,
	.destroy = backend_destroy,
};

static void handle_event_loop_destroy(struct wl_listener *listener, void *data) {
	struct wyo_headless_backend *backend =
		wl_container_of(listener, backend, event_loop_destroy);
	backend_destroy(&backend->backend);
}

struct wlr_backend *wyo_headless_backend_create(struct wl_event_loop *loop) {
	fprintf(stderr, "Creating headless backend");

	struct wyo_headless_backend *backend = calloc(1, sizeof(*backend));
	if (!backend) {
		fprintf(stderr, "Failed to allocate wyo_headless_backend");
		return NULL;
	}

	wyo_backend_init(&backend->backend, &backend_impl);

	backend->backend.buffer_caps =
		WLR_BUFFER_CAP_DATA_PTR | WLR_BUFFER_CAP_DMABUF | WLR_BUFFER_CAP_SHM;

	backend->event_loop = loop;
	wl_list_init(&backend->outputs);

	backend->event_loop_destroy.notify = handle_event_loop_destroy;
	wl_event_loop_add_destroy_listener(loop, &backend->event_loop_destroy);

	backend->backend.features.timeline = true;

	return &backend->backend;
}

bool wlr_backend_is_headless(struct wlr_backend *backend) {
	return backend->impl == &backend_impl;
}

static const uint32_t SUPPORTED_OUTPUT_STATE =
	WYO_OUTPUT_STATE_BACKEND_OPTIONAL |
	WYO_OUTPUT_STATE_BUFFER |
	WYO_OUTPUT_STATE_ENABLED |
	WYO_OUTPUT_STATE_MODE;

static size_t last_output_num = 0;

static struct wyo_headless_output *headless_output_from_output(
		struct wyo_output *wlr_output) {
	assert(wyo_output_is_headless(wlr_output));
	struct wyo_headless_output *output = wl_container_of(wlr_output, output, wlr_output);
	return output;
}

static void output_update_refresh(struct wyo_headless_output *output,
		int32_t refresh) {
	if (refresh <= 0) {
		refresh = HEADLESS_DEFAULT_REFRESH;
	}

	output->frame_delay = 1000000 / refresh;
}

static bool headless_output_test(struct wyo_output *wlr_output,
		const struct wyo_output_state *state) {
	uint32_t unsupported = state->committed & ~SUPPORTED_OUTPUT_STATE;
	if (unsupported != 0) {
		fprintf(stderr, "Unsupported output state fields: 0x%"PRIx32,
			unsupported);
		return false;
	}

	if (state->committed & WYO_OUTPUT_STATE_MODE) {
		assert(state->mode_type == WYO_OUTPUT_STATE_MODE_CUSTOM);
	}

	if (state->committed & WYO_OUTPUT_STATE_LAYERS) {
		for (size_t i = 0; i < state->layers_len; i++) {
			state->layers[i].accepted = true;
		}
	}

	return true;
}

static bool headless_output_commit(struct wyo_output *wlr_output,
		const struct wyo_output_state *state) {
	struct wyo_headless_output *output =
		headless_output_from_output(wlr_output);

	if (!headless_output_test(wlr_output, state)) {
		return false;
	}

	if (state->committed & WYO_OUTPUT_STATE_MODE) {
		output_update_refresh(output, state->custom_mode.refresh);
	}

	if (output_pending_enabled(wlr_output, state)) {
		struct wyo_output_event_present present_event = {
			.commit_seq = wlr_output->commit_seq + 1,
			.presented = true,
		};
		output_defer_present(wlr_output, present_event);

		wl_event_source_timer_update(output->frame_timer, output->frame_delay);
	}

	return true;
}

static bool headless_output_set_cursor(struct wyo_output *wlr_output,
		struct wlr_buffer *buffer, int hotspot_x, int hotspot_y) {
	return true;
}

static bool headless_output_move_cursor(struct wyo_output *wlr_output, int x, int y) {
	return true;
}

static void headless_output_destroy(struct wyo_output *wlr_output) {
	struct wyo_headless_output *output = headless_output_from_output(wlr_output);

	wyo_output_finish(wlr_output);

	wl_list_remove(&output->link);
	wl_event_source_remove(output->frame_timer);
	free(output);
}

static const struct wyo_output_impl output_impl = {
	.destroy = headless_output_destroy,
	.test = headless_output_test,
	.commit = headless_output_commit,
	.set_cursor = headless_output_set_cursor,
	.move_cursor = headless_output_move_cursor,
};

bool wyo_output_is_headless(struct wyo_output *wlr_output) {
	return wlr_output->impl == &output_impl;
}

static int signal_frame(void *data) {
	struct wyo_headless_output *output = data;
	wyo_output_send_frame(&output->wlr_output);
	return 0;
}

struct wyo_output *wyo_headless_add_output(struct wlr_backend *wlr_backend,
		unsigned int width, unsigned int height) {
	struct wyo_headless_backend *backend =
		headless_backend_from_backend(wlr_backend);

	struct wyo_headless_output *output = calloc(1, sizeof(*output));
	if (output == NULL) {
		fprintf(stderr, "Failed to allocate wyo_headless_output");
		return NULL;
	}
	output->backend = backend;
	struct wyo_output *wlr_output = &output->wlr_output;

	struct wyo_output_state state;
	wyo_output_state_init(&state);
	wyo_output_state_set_custom_mode(&state, width, height, 0);

	wyo_output_init(wlr_output, &backend->backend, &output_impl, backend->event_loop, &state);
	wyo_output_state_finish(&state);

	output_update_refresh(output, 0);

	size_t output_num = ++last_output_num;

	char name[64];
	snprintf(name, sizeof(name), "HEADLESS-%zu", output_num);
	wyo_output_set_name(wlr_output, name);

	char description[128];
	snprintf(description, sizeof(description), "Headless output %zu", output_num);
	wyo_output_set_description(wlr_output, description);

	output->frame_timer = wl_event_loop_add_timer(backend->event_loop, signal_frame, output);

	wl_list_insert(&backend->outputs, &output->link);

	if (backend->started) {
		wl_signal_emit_mutable(&backend->backend.events.new_output, wlr_output);
	}

	return wlr_output;
}

#pragma GCC diagnostic pop

/* Session (libseat), libinput and multi backends, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define WAIT_GPU_TIMEOUT 10000 // ms

static void handle_enable_seat_sess(struct libseat *seat, void *data) {
	struct wlr_session *session = data;
	session->active = true;
	wl_signal_emit_mutable(&session->events.active, NULL);
}

static void handle_disable_seat_sess(struct libseat *seat, void *data) {
	struct wlr_session *session = data;
	session->active = false;
	wl_signal_emit_mutable(&session->events.active, NULL);
	libseat_disable_seat(session->seat_handle);
}

static int libseat_event_sess(int fd, uint32_t mask, void *data) {
	struct wlr_session *session = data;
	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		if (mask & WL_EVENT_ERROR) {
			fprintf(stderr, "Failed to wait for libseat event");
		} else {
			fprintf(stderr, "Failed to wait for libseat event");
		}
		wyo_session_destroy(session);
		return 0;
	}
	if (libseat_dispatch(session->seat_handle, 0) == -1) {
		fprintf(stderr, "Failed to dispatch libseat");
		wyo_session_destroy(session);
	}
	return 1;
}

static struct libseat_seat_listener seat_listener_sess = {
	.enable_seat = handle_enable_seat_sess,
	.disable_seat = handle_disable_seat_sess,
};

static enum wlr_log_importance libseat_log_level_to_wlr_sess(
		enum libseat_log_level level) {
	switch (level) {
	case LIBSEAT_LOG_LEVEL_ERROR:
		return WLR_ERROR;
	case LIBSEAT_LOG_LEVEL_INFO:
		return WLR_INFO;
	default:
		return WLR_DEBUG;
	}
}

static void log_libseat_sess(enum libseat_log_level level,
		const char *fmt, va_list args) {
	enum wlr_log_importance importance = libseat_log_level_to_wlr_sess(level);

	static char wlr_fmt[1024];
	snprintf(wlr_fmt, sizeof(wlr_fmt), "[libseat] %s", fmt);

	_wlr_vlog(importance, wlr_fmt, args);
}

static int libseat_session_init_sess(struct wlr_session *session,
		struct wl_event_loop *event_loop) {
	libseat_set_log_handler(log_libseat_sess);
	libseat_set_log_level(LIBSEAT_LOG_LEVEL_INFO);

	// libseat will take care of updating the logind state if necessary
	setenv("XDG_SESSION_TYPE", "wayland", 1);

	session->seat_handle = libseat_open_seat(&seat_listener_sess, session);
	if (session->seat_handle == NULL) {
		fprintf(stderr, "Unable to create seat");
		return -1;
	}

	const char *seat_name = libseat_seat_name(session->seat_handle);
	if (seat_name == NULL) {
		fprintf(stderr, "Unable to get seat info");
		goto error;
	}
	snprintf(session->seat, sizeof(session->seat), "%s", seat_name);

	session->libseat_event = wl_event_loop_add_fd(event_loop, libseat_get_fd(session->seat_handle),
		WL_EVENT_READABLE, libseat_event_sess, session);
	if (session->libseat_event == NULL) {
		fprintf(stderr, "Failed to create libseat event source");
		goto error;
	}

	// We may have received enable_seat immediately after the open_seat result,
	// so, dispatch once without timeout to speed up activation.
	if (libseat_dispatch(session->seat_handle, 0) == -1) {
		fprintf(stderr, "libseat dispatch failed");
		goto error_dispatch;
	}

	fprintf(stderr, "Successfully loaded libseat session");
	return 0;

error_dispatch:
	wl_event_source_remove(session->libseat_event);
	session->libseat_event = NULL;
error:
	libseat_close_seat(session->seat_handle);
	session->seat_handle = NULL;
	return -1;
}

static void libseat_session_finish_sess(struct wlr_session *session) {
	libseat_close_seat(session->seat_handle);
	wl_event_source_remove(session->libseat_event);
	session->seat_handle = NULL;
	session->libseat_event = NULL;
}

static bool is_drm_card_sess(const char *sysname) {
	const char prefix[] = DRM_PRIMARY_MINOR_NAME;
	if (strncmp(sysname, prefix, strlen(prefix)) != 0) {
		return false;
	}
	for (size_t i = strlen(prefix); sysname[i] != '\0'; i++) {
		if (sysname[i] < '0' || sysname[i] > '9') {
			return false;
		}
	}
	return true;
}

static void read_udev_change_event_sess(struct wlr_device_change_event *event,
		struct udev_device *udev_dev) {
	const char *hotplug = udev_device_get_property_value(udev_dev, "HOTPLUG");
	if (hotplug != NULL && strcmp(hotplug, "1") == 0) {
		event->type = WLR_DEVICE_HOTPLUG;
		struct wlr_device_hotplug_event *hotplug = &event->hotplug;

		const char *connector =
			udev_device_get_property_value(udev_dev, "CONNECTOR");
		if (connector != NULL) {
			hotplug->connector_id = strtoul(connector, NULL, 10);
		}

		const char *prop =
			udev_device_get_property_value(udev_dev, "PROPERTY");
		if (prop != NULL) {
			hotplug->prop_id = strtoul(prop, NULL, 10);
		}

		return;
	}

	const char *lease = udev_device_get_property_value(udev_dev, "LEASE");
	if (lease != NULL && strcmp(lease, "1") == 0) {
		event->type = WLR_DEVICE_LEASE;
		return;
	}
}

static int handle_udev_event_sess(int fd, uint32_t mask, void *data) {
	struct wlr_session *session = data;

	struct udev_device *udev_dev = udev_monitor_receive_device(session->mon);
	if (!udev_dev) {
		return 1;
	}

	const char *sysname = udev_device_get_sysname(udev_dev);
	const char *devnode = udev_device_get_devnode(udev_dev);
	const char *action = udev_device_get_action(udev_dev);
	fprintf(stderr, "udev event for %s (%s)", sysname, action);

	if (!is_drm_card_sess(sysname) || !action || !devnode) {
		goto out;
	}

	const char *seat = udev_device_get_property_value(udev_dev, "ID_SEAT");
	if (!seat) {
		seat = "seat0";
	}
	if (session->seat[0] != '\0' && strcmp(session->seat, seat) != 0) {
		goto out;
	}

	dev_t devnum = udev_device_get_devnum(udev_dev);
	if (strcmp(action, "add") == 0) {
		struct wlr_device *dev;
		wl_list_for_each(dev, &session->devices, link) {
			if (dev->dev == devnum) {
				fprintf(stderr, "Skipping duplicate device %s", sysname);
				goto out;
			}
		}

		fprintf(stderr, "DRM device %s added", sysname);
		struct wlr_session_add_event event = {
			.path = devnode,
		};
		wl_signal_emit_mutable(&session->events.add_drm_card, &event);
	} else if (strcmp(action, "change") == 0) {
		struct wlr_device *dev;
		wl_list_for_each(dev, &session->devices, link) {
			if (dev->dev == devnum) {
				fprintf(stderr, "DRM device %s changed", sysname);
				struct wlr_device_change_event event = {0};
				read_udev_change_event_sess(&event, udev_dev);
				wl_signal_emit_mutable(&dev->events.change, &event);
				break;
			}
		}
	} else if (strcmp(action, "remove") == 0) {
		struct wlr_device *dev;
		wl_list_for_each(dev, &session->devices, link) {
			if (dev->dev == devnum) {
				fprintf(stderr, "DRM device %s removed", sysname);
				wl_signal_emit_mutable(&dev->events.remove, NULL);
				break;
			}
		}
	}

out:
	udev_device_unref(udev_dev);
	return 1;
}

static void handle_event_loop_destroy_sess(struct wl_listener *listener, void *data) {
	struct wlr_session *session =
		wl_container_of(listener, session, event_loop_destroy);
	wyo_session_destroy(session);
}

struct wlr_session *wyo_session_create(struct wl_event_loop *event_loop) {
	struct wlr_session *session = calloc(1, sizeof(*session));
	if (!session) {
		fprintf(stderr, "Allocation failed");
		return NULL;
	}

	session->event_loop = event_loop;
	wl_signal_init(&session->events.active);
	wl_signal_init(&session->events.add_drm_card);
	wl_signal_init(&session->events.destroy);
	wl_list_init(&session->devices);

	if (libseat_session_init_sess(session, event_loop) == -1) {
		fprintf(stderr, "Failed to load session backend");
		goto error_open;
	}

	session->udev = udev_new();
	if (!session->udev) {
		fprintf(stderr, "Failed to create udev context");
		goto error_session;
	}

	session->mon = udev_monitor_new_from_netlink(session->udev, "udev");
	if (!session->mon) {
		fprintf(stderr, "Failed to create udev monitor");
		goto error_udev;
	}

	udev_monitor_filter_add_match_subsystem_devtype(session->mon, "drm", NULL);
	udev_monitor_enable_receiving(session->mon);

	int fd = udev_monitor_get_fd(session->mon);

	session->udev_event = wl_event_loop_add_fd(event_loop, fd,
		WL_EVENT_READABLE, handle_udev_event_sess, session);
	if (!session->udev_event) {
		fprintf(stderr, "Failed to create udev event source");
		goto error_mon;
	}

	session->event_loop_destroy.notify = handle_event_loop_destroy_sess;
	wl_event_loop_add_destroy_listener(event_loop, &session->event_loop_destroy);

	return session;

error_mon:
	udev_monitor_unref(session->mon);
error_udev:
	udev_unref(session->udev);
error_session:
	libseat_session_finish_sess(session);
error_open:
	free(session);
	return NULL;
}

void wyo_session_destroy(struct wlr_session *session) {
	if (!session) {
		return;
	}

	wl_signal_emit_mutable(&session->events.destroy, session);

	assert(wl_list_empty(&session->events.active.listener_list));
	assert(wl_list_empty(&session->events.add_drm_card.listener_list));
	assert(wl_list_empty(&session->events.destroy.listener_list));

	wl_list_remove(&session->event_loop_destroy.link);

	wl_event_source_remove(session->udev_event);
	udev_monitor_unref(session->mon);
	udev_unref(session->udev);

	struct wlr_device *dev, *tmp_dev;
	wl_list_for_each_safe(dev, tmp_dev, &session->devices, link) {
		wyo_session_close_file(session, dev);
	}

	libseat_session_finish_sess(session);
	free(session);
}

struct wlr_device *wyo_session_open_file(struct wlr_session *session,
		const char *path) {
	int fd;
	int device_id = libseat_open_device(session->seat_handle, path, &fd);
	if (device_id == -1) {
		fprintf(stderr, "Failed to open device: '%s'", path);
		return NULL;
	}

	struct wlr_device *dev = malloc(sizeof(*dev));
	if (!dev) {
		fprintf(stderr, "Allocation failed");
		goto error;
	}

	struct stat st;
	if (fstat(fd, &st) < 0) {
		fprintf(stderr, "Stat failed");
		goto error;
	}

	dev->fd = fd;
	dev->dev = st.st_rdev;
	dev->device_id = device_id;
	wl_signal_init(&dev->events.change);
	wl_signal_init(&dev->events.remove);
	wl_list_insert(&session->devices, &dev->link);

	return dev;

error:
	libseat_close_device(session->seat_handle, device_id);
	free(dev);
	close(fd);
	return NULL;
}

void wyo_session_close_file(struct wlr_session *session,
		struct wlr_device *dev) {
	if (libseat_close_device(session->seat_handle, dev->device_id) == -1) {
		fprintf(stderr, "Failed to close device %d", dev->device_id);
	}

	assert(wl_list_empty(&dev->events.change.listener_list));
	// TODO: assert that the "remove" listener list is empty as well. Listeners
	// will typically call wyo_session_close_file() in response, and
	// wl_signal_emit_mutable() installs two phantom listeners, so we'd count
	// these two.

	close(dev->fd);
	wl_list_remove(&dev->link);
	free(dev);
}

bool wyo_session_change_vt(struct wlr_session *session, unsigned vt) {
	if (!session) {
		return false;
	}
	return libseat_switch_session(session->seat_handle, vt) == 0;
}

/* Tests if 'path' is KMS compatible by trying to open it. Returns the opened
 * device on success. */
struct wlr_device *session_open_if_kms(struct wlr_session *restrict session,
		const char *restrict path) {
	if (!path) {
		return NULL;
	}

	struct wlr_device *dev = wyo_session_open_file(session, path);
	if (!dev) {
		return NULL;
	}

	if (!drmIsKMS(dev->fd)) {
		fprintf(stderr, "Ignoring '%s': not a KMS device", path);
		wyo_session_close_file(session, dev);
		return NULL;
	}

	return dev;
}

static ssize_t explicit_find_gpus_sess(struct wlr_session *session,
		size_t ret_len, struct wlr_device *ret[static ret_len], const char *str) {
	char *gpus = strdup(str);
	if (!gpus) {
		fprintf(stderr, "Allocation failed");
		return -1;
	}

	size_t i = 0;
	char *save;
	char *ptr = strtok_r(gpus, ":", &save);
	do {
		if (i >= ret_len) {
			break;
		}

		ret[i] = session_open_if_kms(session, ptr);
		if (!ret[i]) {
			fprintf(stderr, "Unable to open %s as KMS device", ptr);
		} else {
			++i;
		}
	} while ((ptr = strtok_r(NULL, ":", &save)));

	free(gpus);
	return i;
}

static struct udev_enumerate *enumerate_drm_cards_sess(struct udev *udev) {
	struct udev_enumerate *en = udev_enumerate_new(udev);
	if (!en) {
		fprintf(stderr, "udev_enumerate_new failed");
		return NULL;
	}

	udev_enumerate_add_match_subsystem(en, "drm");
	udev_enumerate_add_match_sysname(en, DRM_PRIMARY_MINOR_NAME "[0-9]*");

	if (udev_enumerate_scan_devices(en) != 0) {
		fprintf(stderr, "udev_enumerate_scan_devices failed");
		udev_enumerate_unref(en);
		return NULL;
	}

	return en;
}

struct find_gpus_add_handler {
	bool added;
	struct wl_listener listener;
};

static void find_gpus_handle_add_sess(struct wl_listener *listener, void *data) {
	struct find_gpus_add_handler *handler =
		wl_container_of(listener, handler, listener);
	handler->added = true;
}

ssize_t wyo_session_find_gpus(struct wlr_session *session,
		size_t ret_len, struct wlr_device **ret) {
	const char *explicit = getenv("WLR_DRM_DEVICES");
	if (explicit) {
		fprintf(stderr, "Opening fixed list of KMS devices from WLR_DRM_DEVICES: %s", explicit);
		return explicit_find_gpus_sess(session, ret_len, ret, explicit);
	}

	struct udev_enumerate *en = enumerate_drm_cards_sess(session->udev);
	if (!en) {
		return -1;
	}

	if (udev_enumerate_get_list_entry(en) == NULL) {
		udev_enumerate_unref(en);
		en = NULL;
		fprintf(stderr, "Waiting for a KMS device");

		struct find_gpus_add_handler handler = {0};
		handler.listener.notify = find_gpus_handle_add_sess;
		wl_signal_add(&session->events.add_drm_card, &handler.listener);

		int64_t started_at = get_current_time_msec();
		int64_t timeout = WAIT_GPU_TIMEOUT;
		while (!handler.added) {
			int ret = wl_event_loop_dispatch(session->event_loop, (int)timeout);
			if (ret < 0) {
				fprintf(stderr, "Failed to wait for KMS device: "
					"wl_event_loop_dispatch failed");
				return -1;
			}

			int64_t now = get_current_time_msec();
			if (now >= started_at + WAIT_GPU_TIMEOUT) {
				break;
			}
			timeout = started_at + WAIT_GPU_TIMEOUT - now;
		}

		wl_list_remove(&handler.listener.link);

		en = enumerate_drm_cards_sess(session->udev);
		if (!en) {
			return -1;
		}
	}

	struct udev_list_entry *entry;
	size_t i = 0;

	udev_list_entry_foreach(entry, udev_enumerate_get_list_entry(en)) {
		if (i == ret_len) {
			break;
		}

		const char *path = udev_list_entry_get_name(entry);
		struct udev_device *dev = udev_device_new_from_syspath(session->udev, path);
		if (!dev) {
			continue;
		}

		const char *seat = udev_device_get_property_value(dev, "ID_SEAT");
		if (!seat) {
			seat = "seat0";
		}
		if (session->seat[0] && strcmp(session->seat, seat) != 0) {
			udev_device_unref(dev);
			continue;
		}

		bool is_primary = false;
		const char *boot_display = udev_device_get_sysattr_value(dev, "boot_display");
		if (boot_display && strcmp(boot_display, "1") == 0) {
		    is_primary = true;
		} else {
			// This is owned by 'dev', so we don't need to free it
			struct udev_device *pci =
				udev_device_get_parent_with_subsystem_devtype(dev, "pci", NULL);

			if (pci) {
				const char *id = udev_device_get_sysattr_value(pci, "boot_vga");
				if (id && strcmp(id, "1") == 0) {
					is_primary = true;
				}
			}
		}

		struct wlr_device *wlr_dev =
			session_open_if_kms(session, udev_device_get_devnode(dev));
		udev_device_unref(dev);
		if (!wlr_dev) {
			continue;
		}

		ret[i] = wlr_dev;
		if (is_primary) {
			struct wlr_device *tmp = ret[0];
			ret[0] = ret[i];
			ret[i] = tmp;
		}

		++i;
	}

	udev_enumerate_unref(en);

	return i;
}

struct subbackend_state {
	struct wlr_backend *backend;
	struct wlr_backend *container;
	struct wl_listener new_input;
	struct wl_listener new_output;
	struct wl_listener destroy;
	struct wl_list link;
};

static struct wlr_multi_backend *multi_backend_from_backend_multi(
		struct wlr_backend *wlr_backend) {
	assert(wlr_backend_is_multi(wlr_backend));
	struct wlr_multi_backend *backend = wl_container_of(wlr_backend, backend, backend);
	return backend;
}

static bool multi_backend_start_multi(struct wlr_backend *wlr_backend) {
	struct wlr_multi_backend *backend = multi_backend_from_backend_multi(wlr_backend);
	struct subbackend_state *sub;
	wl_list_for_each(sub, &backend->backends, link) {
		if (!wyo_backend_start(sub->backend)) {
			fprintf(stderr, "Failed to initialize backend.");
			return false;
		}
	}
	return true;
}

static void subbackend_state_destroy_multi(struct subbackend_state *sub) {
	wl_list_remove(&sub->new_input.link);
	wl_list_remove(&sub->new_output.link);
	wl_list_remove(&sub->destroy.link);
	wl_list_remove(&sub->link);
	free(sub);
}

static void multi_backend_destroy_multi(struct wlr_backend *wlr_backend) {
	struct wlr_multi_backend *backend = multi_backend_from_backend_multi(wlr_backend);

	wl_list_remove(&backend->event_loop_destroy.link);

	wyo_backend_finish(wlr_backend);

	assert(wl_list_empty(&backend->events.backend_add.listener_list));
	assert(wl_list_empty(&backend->events.backend_remove.listener_list));

	// Some backends may depend on other backends, ie. destroying a backend may
	// also destroy other backends
	while (!wl_list_empty(&backend->backends)) {
		struct subbackend_state *sub =
			wl_container_of(backend->backends.next, sub, link);
		wlr_backend_destroy(sub->backend);
	}

	free(backend);
}

static int multi_backend_get_drm_fd_multi(struct wlr_backend *backend) {
	struct wlr_multi_backend *multi = multi_backend_from_backend_multi(backend);

	struct subbackend_state *sub;
	wl_list_for_each(sub, &multi->backends, link) {
		if (sub->backend->impl->get_drm_fd) {
			return wyo_backend_get_drm_fd(sub->backend);
		}
	}

	return -1;
}

static int compare_output_state_backend_multi(const void *data_a, const void *data_b) {
	const struct wlr_backend_output_state *a = data_a;
	const struct wlr_backend_output_state *b = data_b;

	uintptr_t ptr_a = (uintptr_t)a->output->backend;
	uintptr_t ptr_b = (uintptr_t)b->output->backend;

	if (ptr_a == ptr_b) {
		return 0;
	} else if (ptr_a < ptr_b) {
		return -1;
	} else {
		return 1;
	}
}

static bool commit_multi(struct wlr_backend *backend,
		const struct wlr_backend_output_state *states, size_t states_len,
		bool test_only) {
	// Group states by backend, then perform one commit_multi per backend
	struct wlr_backend_output_state *by_backend = malloc(states_len * sizeof(by_backend[0]));
	if (by_backend == NULL) {
		return false;
	}
	memcpy(by_backend, states, states_len * sizeof(by_backend[0]));
	qsort(by_backend, states_len, sizeof(by_backend[0]), compare_output_state_backend_multi);

	bool ok = true;
	for (size_t i = 0; i < states_len;) {
		struct wlr_backend *sub = by_backend[i].output->backend;

		size_t len = 1;
		while (i + len < states_len &&
				by_backend[i + len].output->backend == sub) {
			len++;
		}

		if (test_only) {
			ok = wyo_backend_test(sub, &by_backend[i], len);
		} else {
			ok = wyo_backend_commit(sub, &by_backend[i], len);
		}
		if (!ok) {
			break;
		}
		i += len;
	}

	free(by_backend);
	return ok;
}

static bool multi_backend_test_multi(struct wlr_backend *backend,
		const struct wlr_backend_output_state *states, size_t states_len) {
	return commit_multi(backend, states, states_len, true);
}

static bool multi_backend_commit_multi(struct wlr_backend *backend,
		const struct wlr_backend_output_state *states, size_t states_len) {
	return commit_multi(backend, states, states_len, false);
}

static const struct wlr_backend_impl backend_impl_multi = {
	.start = multi_backend_start_multi,
	.destroy = multi_backend_destroy_multi,
	.get_drm_fd = multi_backend_get_drm_fd_multi,
	.test = multi_backend_test_multi,
	.commit = multi_backend_commit_multi,
};

static void handle_event_loop_destroy_multi(struct wl_listener *listener, void *data) {
	struct wlr_multi_backend *backend =
		wl_container_of(listener, backend, event_loop_destroy);
	multi_backend_destroy_multi((struct wlr_backend*)backend);
}

struct wlr_backend *wyo_multi_backend_create(struct wl_event_loop *loop) {
	struct wlr_multi_backend *backend = calloc(1, sizeof(*backend));
	if (!backend) {
		fprintf(stderr, "Backend allocation failed");
		return NULL;
	}

	wl_list_init(&backend->backends);
	wyo_backend_init(&backend->backend, &backend_impl_multi);

	wl_signal_init(&backend->events.backend_add);
	wl_signal_init(&backend->events.backend_remove);

	backend->event_loop_destroy.notify = handle_event_loop_destroy_multi;
	wl_event_loop_add_destroy_listener(loop, &backend->event_loop_destroy);

	return &backend->backend;
}

bool wlr_backend_is_multi(struct wlr_backend *b) {
	return b->impl == &backend_impl_multi;
}

static void new_input_reemit_multi(struct wl_listener *listener, void *data) {
	struct subbackend_state *state = wl_container_of(listener,
			state, new_input);
	wl_signal_emit_mutable(&state->container->events.new_input, data);
}

static void new_output_reemit_multi(struct wl_listener *listener, void *data) {
	struct subbackend_state *state = wl_container_of(listener,
			state, new_output);
	wl_signal_emit_mutable(&state->container->events.new_output, data);
}

static void handle_subbackend_destroy_multi(struct wl_listener *listener,
		void *data) {
	struct subbackend_state *state = wl_container_of(listener, state, destroy);
	subbackend_state_destroy_multi(state);
}

static struct subbackend_state *multi_backend_get_subbackend_multi(struct wlr_multi_backend *multi,
		struct wlr_backend *backend) {
	struct subbackend_state *sub = NULL;
	wl_list_for_each(sub, &multi->backends, link) {
		if (sub->backend == backend) {
			return sub;
		}
	}
	return NULL;
}

static void multi_backend_refresh_features_multi(struct wlr_multi_backend *multi) {
	multi->backend.buffer_caps = 0;
	multi->backend.features.timeline = true;

	bool has_buffer_cap = false;
	uint32_t buffer_caps_intersection =
		WLR_BUFFER_CAP_DATA_PTR | WLR_BUFFER_CAP_DMABUF | WLR_BUFFER_CAP_SHM;
	struct subbackend_state *sub = NULL;
	wl_list_for_each(sub, &multi->backends, link) {
		// Only take into account backends capable of presenting a buffer
		if (sub->backend->buffer_caps != 0) {
			has_buffer_cap = true;
			buffer_caps_intersection &= sub->backend->buffer_caps;
		}

		// timeline is only applicable to backends that support DMABUFs
		if (sub->backend->buffer_caps & WLR_BUFFER_CAP_DMABUF) {
			multi->backend.features.timeline = multi->backend.features.timeline &&
				sub->backend->features.timeline;
		}
	}

	if (has_buffer_cap) {
		multi->backend.buffer_caps = buffer_caps_intersection;
	}
}

bool wyo_multi_backend_add(struct wlr_backend *_multi,
		struct wlr_backend *backend) {
	assert(_multi && backend);
	assert(_multi != backend);

	struct wlr_multi_backend *multi = multi_backend_from_backend_multi(_multi);

	if (multi_backend_get_subbackend_multi(multi, backend)) {
		// already added
		return true;
	}

	struct subbackend_state *sub = calloc(1, sizeof(*sub));
	if (sub == NULL) {
		fprintf(stderr, "Could not add backend: allocation failed");
		return false;
	}
	wl_list_insert(multi->backends.prev, &sub->link);

	sub->backend = backend;
	sub->container = &multi->backend;

	wl_signal_add(&backend->events.destroy, &sub->destroy);
	sub->destroy.notify = handle_subbackend_destroy_multi;

	wl_signal_add(&backend->events.new_input, &sub->new_input);
	sub->new_input.notify = new_input_reemit_multi;

	wl_signal_add(&backend->events.new_output, &sub->new_output);
	sub->new_output.notify = new_output_reemit_multi;

	multi_backend_refresh_features_multi(multi);
	wl_signal_emit_mutable(&multi->events.backend_add, backend);
	return true;
}

void wyo_multi_backend_remove(struct wlr_backend *_multi,
		struct wlr_backend *backend) {
	struct wlr_multi_backend *multi = multi_backend_from_backend_multi(_multi);

	struct subbackend_state *sub =
		multi_backend_get_subbackend_multi(multi, backend);

	if (sub) {
		wl_signal_emit_mutable(&multi->events.backend_remove, backend);
		subbackend_state_destroy_multi(sub);
		multi_backend_refresh_features_multi(multi);
	}
}

bool wlr_multi_is_empty(struct wlr_backend *_backend) {
	assert(wlr_backend_is_multi(_backend));
	struct wlr_multi_backend *backend = (struct wlr_multi_backend *)_backend;
	return wl_list_length(&backend->backends) < 1;
}

void wlr_multi_for_each_backend(struct wlr_backend *_backend,
		void (*callback)(struct wlr_backend *backend, void *data), void *data) {
	assert(wlr_backend_is_multi(_backend));
	struct wlr_multi_backend *backend = (struct wlr_multi_backend *)_backend;
	struct subbackend_state *sub;
	wl_list_for_each(sub, &backend->backends, link) {
		callback(sub->backend, data);
	}
}

static struct wyo_libinput_backend *get_libinput_backend_from_backend_libin_be(
		struct wlr_backend *wlr_backend) {
	assert(wlr_backend_is_libinput(wlr_backend));
	struct wyo_libinput_backend *backend = wl_container_of(wlr_backend, backend, backend);
	return backend;
}

static int libinput_open_restricted_libin_be(const char *path,
		int flags, void *_backend) {
	struct wyo_libinput_backend *backend = _backend;
	struct wlr_device *dev = wyo_session_open_file(backend->session, path);
	if (dev == NULL) {
		return -1;
	}
	return dev->fd;
}

static void libinput_close_restricted_libin_be(int fd, void *_backend) {
	struct wyo_libinput_backend *backend = _backend;

	struct wlr_device *dev;
	bool found = false;
	wl_list_for_each(dev, &backend->session->devices, link) {
		if (dev->fd == fd) {
			found = true;
			break;
		}
	}
	if (found) {
		wyo_session_close_file(backend->session, dev);
	}
}

static const struct libinput_interface libinput_impl_libin_be = {
	.open_restricted = libinput_open_restricted_libin_be,
	.close_restricted = libinput_close_restricted_libin_be
};

static int handle_libinput_readable_libin_be(int fd, uint32_t mask, void *_backend) {
	struct wyo_libinput_backend *backend = _backend;
	int ret = libinput_dispatch(backend->libinput_context);
	if (ret != 0) {
		fprintf(stderr, "Failed to dispatch libinput: %s", strerror(-ret));
		wlr_backend_destroy(&backend->backend);
		return 0;
	}
	struct libinput_event *event;
	while ((event = libinput_get_event(backend->libinput_context))) {
		handle_libinput_event_libin(backend, event);
		libinput_event_destroy(event);
	}
	return 0;
}

static enum wlr_log_importance libinput_log_priority_to_wlr_libin_be(
		enum libinput_log_priority priority) {
	switch (priority) {
	case LIBINPUT_LOG_PRIORITY_ERROR:
		return WLR_ERROR;
	case LIBINPUT_LOG_PRIORITY_INFO:
		return WLR_INFO;
	default:
		return WLR_DEBUG;
	}
}

static void log_libinput_libin_be(struct libinput *libinput_context,
		enum libinput_log_priority priority, const char *fmt, va_list args) {
	enum wlr_log_importance importance = libinput_log_priority_to_wlr_libin_be(priority);
	static char wlr_fmt[1024];
	snprintf(wlr_fmt, sizeof(wlr_fmt), "[libinput] %s", fmt);
	_wlr_vlog(importance, wlr_fmt, args);
}

static bool backend_start_libin_be(struct wlr_backend *wlr_backend) {
	struct wyo_libinput_backend *backend =
		get_libinput_backend_from_backend_libin_be(wlr_backend);
	fprintf(stderr, "Starting libinput backend");

	backend->libinput_context = libinput_udev_create_context(&libinput_impl_libin_be,
		backend, backend->session->udev);
	if (!backend->libinput_context) {
		fprintf(stderr, "Failed to create libinput context");
		return false;
	}

	if (libinput_udev_assign_seat(backend->libinput_context,
			backend->session->seat) != 0) {
		fprintf(stderr, "Failed to assign libinput seat");
		return false;
	}

	// TODO: More sophisticated logging
	libinput_log_set_handler(backend->libinput_context, log_libinput_libin_be);
	libinput_log_set_priority(backend->libinput_context, LIBINPUT_LOG_PRIORITY_ERROR);

	int libinput_fd = libinput_get_fd(backend->libinput_context);

	handle_libinput_readable_libin_be(libinput_fd, WL_EVENT_READABLE, backend);
	if (!wyo_env_parse_bool_common("WLR_LIBINPUT_NO_DEVICES") && wl_list_empty(&backend->devices)) {
		fprintf(stderr, "libinput initialization failed, no input devices");
		fprintf(stderr, "Set WLR_LIBINPUT_NO_DEVICES=1 to suppress this check");
		return false;
	}

	if (backend->input_event) {
		wl_event_source_remove(backend->input_event);
	}
	backend->input_event = wl_event_loop_add_fd(backend->session->event_loop, libinput_fd,
			WL_EVENT_READABLE, handle_libinput_readable_libin_be, backend);
	if (!backend->input_event) {
		fprintf(stderr, "Failed to create input event on event loop");
		return false;
	}
	fprintf(stderr, "libinput successfully initialized");
	return true;
}

static void backend_destroy_libin_be(struct wlr_backend *wlr_backend) {
	if (!wlr_backend) {
		return;
	}
	struct wyo_libinput_backend *backend =
		get_libinput_backend_from_backend_libin_be(wlr_backend);

	struct wyo_libinput_input_device *dev, *tmp;
	wl_list_for_each_safe(dev, tmp, &backend->devices, link) {
		destroy_libinput_input_device(dev);
	}

	wyo_backend_finish(wlr_backend);

	wl_list_remove(&backend->session_destroy.link);
	wl_list_remove(&backend->session_signal.link);

	if (backend->input_event) {
		wl_event_source_remove(backend->input_event);
	}
	libinput_unref(backend->libinput_context);
	free(backend);
}

static const struct wlr_backend_impl backend_impl_libin_be = {
	.start = backend_start_libin_be,
	.destroy = backend_destroy_libin_be,
};

bool wlr_backend_is_libinput(struct wlr_backend *b) {
	return b->impl == &backend_impl_libin_be;
}

static void session_signal_libin_be(struct wl_listener *listener, void *data) {
	struct wyo_libinput_backend *backend =
		wl_container_of(listener, backend, session_signal);
	struct wlr_session *session = backend->session;

	if (!backend->libinput_context) {
		return;
	}

	if (session->active) {
		libinput_resume(backend->libinput_context);
	} else {
		libinput_suspend(backend->libinput_context);
	}
}

static void handle_session_destroy_libin_be(struct wl_listener *listener, void *data) {
	struct wyo_libinput_backend *backend =
		wl_container_of(listener, backend, session_destroy);
	backend_destroy_libin_be(&backend->backend);
}

struct wlr_backend *wyo_libinput_backend_create(struct wlr_session *session) {
	struct wyo_libinput_backend *backend = calloc(1, sizeof(*backend));
	if (!backend) {
		fprintf(stderr, "Allocation failed: %s", strerror(errno));
		return NULL;
	}
	wyo_backend_init(&backend->backend, &backend_impl_libin_be);

	wl_list_init(&backend->devices);

	backend->session = session;

	backend->session_signal.notify = session_signal_libin_be;
	wl_signal_add(&session->events.active, &backend->session_signal);

	backend->session_destroy.notify = handle_session_destroy_libin_be;
	wl_signal_add(&session->events.destroy, &backend->session_destroy);

	return &backend->backend;
}

struct libinput_device *wyo_libinput_get_device_handle(
		struct wlr_input_device *wlr_dev) {
	struct wyo_libinput_input_device *dev = NULL;
	switch (wlr_dev->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		dev = device_from_keyboard_libin(wyo_keyboard_from_input_device(wlr_dev));
		break;
	case WLR_INPUT_DEVICE_POINTER:
		dev = device_from_pointer_libin(wyo_pointer_from_input_device(wlr_dev));
		break;
	case WLR_INPUT_DEVICE_SWITCH:
		dev = device_from_switch_libin(wyo_switch_from_input_device(wlr_dev));
		break;
	case WLR_INPUT_DEVICE_TOUCH:
		dev = device_from_touch_libin(wyo_touch_from_input_device(wlr_dev));
		break;
	case WLR_INPUT_DEVICE_TABLET:
		dev = device_from_tablet_libin(wyo_tablet_from_input_device(wlr_dev));
		break;
	case WLR_INPUT_DEVICE_TABLET_PAD:
		dev = device_from_tablet_pad_libin(wyo_tablet_pad_from_input_device(wlr_dev));
		break;
	}

	assert(dev);
	return dev->handle;
}

uint32_t usec_to_msec(uint64_t usec) {
	return (uint32_t)(usec / 1000);
}

const char *get_libinput_device_name(struct libinput_device *device) {
	// libinput guarantees that the name is non-NULL, and an empty string if
	// unset. However wlroots uses NULL to indicate that the name is unset.
	const char *name = libinput_device_get_name(device);
	if (name[0] == '\0') {
		return NULL;
	}
	return name;
}

void destroy_libinput_input_device(struct wyo_libinput_input_device *dev) {
	if (dev->keyboard.impl) {
		wyo_keyboard_finish(&dev->keyboard);
	}
	if (dev->pointer.impl) {
		wyo_pointer_finish(&dev->pointer);
	}
	if (dev->switch_device.impl) {
		wyo_switch_finish(&dev->switch_device);
	}
	if (dev->touch.impl) {
		wyo_touch_finish(&dev->touch);
	}
	if (dev->tablet.impl) {
		finish_device_tablet_libin(dev);
	}
	if (dev->tablet_pad.impl) {
		finish_device_tablet_pad_libin(dev);
	}

	libinput_device_unref(dev->handle);
	wl_list_remove(&dev->link);
	free(dev);
}

bool wyo_input_device_is_libinput(struct wlr_input_device *wlr_dev) {
	switch (wlr_dev->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		return wyo_keyboard_from_input_device(wlr_dev)->impl ==
			&libinput_keyboard_impl;
	case WLR_INPUT_DEVICE_POINTER:
		return wyo_pointer_from_input_device(wlr_dev)->impl ==
			&libinput_pointer_impl;
	case WLR_INPUT_DEVICE_TOUCH:
		return wyo_touch_from_input_device(wlr_dev)->impl ==
			&libinput_touch_impl;
	case WLR_INPUT_DEVICE_TABLET:
		return wyo_tablet_from_input_device(wlr_dev)->impl ==
			&libinput_tablet_impl;
	case WLR_INPUT_DEVICE_TABLET_PAD:
		return wyo_tablet_pad_from_input_device(wlr_dev)->impl ==
			&libinput_tablet_pad_impl;
	case WLR_INPUT_DEVICE_SWITCH:
		return wyo_switch_from_input_device(wlr_dev)->impl ==
			&libinput_switch_impl;
	default:
		return false;
	}
}

static void handle_device_added_libin_ev(struct wyo_libinput_backend *backend,
		struct libinput_device *libinput_dev) {
	int vendor = libinput_device_get_id_vendor(libinput_dev);
	int product = libinput_device_get_id_product(libinput_dev);
	const char *name = libinput_device_get_name(libinput_dev);
	fprintf(stderr, "Adding %s [%d:%d]", name, vendor, product);

	struct wyo_libinput_input_device *dev = calloc(1, sizeof(*dev));
	if (dev == NULL) {
		fprintf(stderr, "failed to allocate wyo_libinput_input_device");
		return;
	}

	dev->handle = libinput_dev;
	libinput_device_ref(libinput_dev);
	libinput_device_set_user_data(libinput_dev, dev);

	wl_list_insert(&backend->devices, &dev->link);

	if (libinput_device_has_capability(
			libinput_dev, LIBINPUT_DEVICE_CAP_KEYBOARD)) {
		init_device_keyboard(dev);

		wl_signal_emit_mutable(&backend->backend.events.new_input,
			&dev->keyboard.base);
	}

	if (libinput_device_has_capability(
			libinput_dev, LIBINPUT_DEVICE_CAP_POINTER)) {
		init_device_pointer(dev);

		wl_signal_emit_mutable(&backend->backend.events.new_input,
			&dev->pointer.base);
	}

	if (libinput_device_has_capability(
			libinput_dev, LIBINPUT_DEVICE_CAP_SWITCH)) {
		init_device_switch(dev);
		wl_signal_emit_mutable(&backend->backend.events.new_input,
			&dev->switch_device.base);
	}

	if (libinput_device_has_capability(
			libinput_dev, LIBINPUT_DEVICE_CAP_TOUCH)) {
		init_device_touch(dev);
		wl_signal_emit_mutable(&backend->backend.events.new_input,
			&dev->touch.base);
	}

	if (libinput_device_has_capability(libinput_dev,
			LIBINPUT_DEVICE_CAP_TABLET_TOOL)) {
		init_device_tablet_libin(dev);
		wl_signal_emit_mutable(&backend->backend.events.new_input,
			&dev->tablet.base);
	}

	if (libinput_device_has_capability(
			libinput_dev, LIBINPUT_DEVICE_CAP_TABLET_PAD)) {
		init_device_tablet_pad_libin(dev);
		wl_signal_emit_mutable(&backend->backend.events.new_input,
			&dev->tablet_pad.base);
	}
}

static void handle_device_removed_libin_ev(struct wyo_libinput_backend *backend,
		struct wyo_libinput_input_device *dev) {
	int vendor = libinput_device_get_id_vendor(dev->handle);
	int product = libinput_device_get_id_product(dev->handle);
	const char *name = libinput_device_get_name(dev->handle);
	fprintf(stderr, "Removing %s [%d:%d]", name, vendor, product);

	destroy_libinput_input_device(dev);
}

void handle_libinput_event_libin(struct wyo_libinput_backend *backend,
		struct libinput_event *event) {
	struct libinput_device *libinput_dev = libinput_event_get_device(event);
	struct wyo_libinput_input_device *dev =
		libinput_device_get_user_data(libinput_dev);
	enum libinput_event_type event_type = libinput_event_get_type(event);

	if (dev == NULL && event_type != LIBINPUT_EVENT_DEVICE_ADDED) {
		fprintf(stderr, "libinput_device has no wyo_libinput_input_device");
		return;
	}

	switch (event_type) {
	case LIBINPUT_EVENT_DEVICE_ADDED:
		handle_device_added_libin_ev(backend, libinput_dev);
		break;
	case LIBINPUT_EVENT_DEVICE_REMOVED:
		handle_device_removed_libin_ev(backend, dev);
		break;
	case LIBINPUT_EVENT_KEYBOARD_KEY:
		handle_keyboard_key_libin(event, &dev->keyboard);
		break;
	case LIBINPUT_EVENT_POINTER_MOTION:
		handle_pointer_motion_libin(event, &dev->pointer);
		break;
	case LIBINPUT_EVENT_POINTER_MOTION_ABSOLUTE:
		handle_pointer_motion_abs_libin(event, &dev->pointer);
		break;
	case LIBINPUT_EVENT_POINTER_BUTTON:
		handle_pointer_button_libin(event, &dev->pointer);
		break;
	case LIBINPUT_EVENT_POINTER_AXIS:
		/* This event must be ignored in favour of the SCROLL_* events */
		break;
	case LIBINPUT_EVENT_POINTER_SCROLL_WHEEL:
		handle_pointer_axis_value120_libin(event, &dev->pointer,
			WL_POINTER_AXIS_SOURCE_WHEEL);
		break;
	case LIBINPUT_EVENT_POINTER_SCROLL_FINGER:
		handle_pointer_axis_value120_libin(event, &dev->pointer,
			WL_POINTER_AXIS_SOURCE_FINGER);
		break;
	case LIBINPUT_EVENT_POINTER_SCROLL_CONTINUOUS:
		handle_pointer_axis_value120_libin(event, &dev->pointer,
			WL_POINTER_AXIS_SOURCE_CONTINUOUS);
		break;
	case LIBINPUT_EVENT_TOUCH_DOWN:
		handle_touch_down_libin(event, &dev->touch);
		break;
	case LIBINPUT_EVENT_TOUCH_UP:
		handle_touch_up_libin(event, &dev->touch);
		break;
	case LIBINPUT_EVENT_TOUCH_MOTION:
		handle_touch_motion_libin(event, &dev->touch);
		break;
	case LIBINPUT_EVENT_TOUCH_CANCEL:
		handle_touch_cancel_libin(event, &dev->touch);
		break;
	case LIBINPUT_EVENT_TOUCH_FRAME:
		handle_touch_frame_libin(event, &dev->touch);
		break;
	case LIBINPUT_EVENT_TABLET_TOOL_AXIS:
		handle_tablet_tool_axis_libin(event, &dev->tablet);
		break;
	case LIBINPUT_EVENT_TABLET_TOOL_PROXIMITY:
		handle_tablet_tool_proximity_libin(event, &dev->tablet);
		break;
	case LIBINPUT_EVENT_TABLET_TOOL_TIP:
		handle_tablet_tool_tip_libin(event, &dev->tablet);
		break;
	case LIBINPUT_EVENT_TABLET_TOOL_BUTTON:
		handle_tablet_tool_button_libin(event, &dev->tablet);
		break;
	case LIBINPUT_EVENT_TABLET_PAD_BUTTON:
		handle_tablet_pad_button_libin(event, &dev->tablet_pad);
		break;
	case LIBINPUT_EVENT_TABLET_PAD_RING:
		handle_tablet_pad_ring_libin(event, &dev->tablet_pad);
		break;
	case LIBINPUT_EVENT_TABLET_PAD_STRIP:
		handle_tablet_pad_strip_libin(event, &dev->tablet_pad);
		break;
	case LIBINPUT_EVENT_SWITCH_TOGGLE:
		handle_switch_toggle_libin(event, &dev->switch_device);
		break;
	case LIBINPUT_EVENT_GESTURE_SWIPE_BEGIN:
		handle_pointer_swipe_begin_libin(event, &dev->pointer);
		break;
	case LIBINPUT_EVENT_GESTURE_SWIPE_UPDATE:
		handle_pointer_swipe_update_libin(event, &dev->pointer);
		break;
	case LIBINPUT_EVENT_GESTURE_SWIPE_END:
		handle_pointer_swipe_end_libin(event, &dev->pointer);
		break;
	case LIBINPUT_EVENT_GESTURE_PINCH_BEGIN:
		handle_pointer_pinch_begin_libin(event, &dev->pointer);
		break;
	case LIBINPUT_EVENT_GESTURE_PINCH_UPDATE:
		handle_pointer_pinch_update_libin(event, &dev->pointer);
		break;
	case LIBINPUT_EVENT_GESTURE_PINCH_END:
		handle_pointer_pinch_end_libin(event, &dev->pointer);
		break;
	case LIBINPUT_EVENT_GESTURE_HOLD_BEGIN:
		handle_pointer_hold_begin_libin(event, &dev->pointer);
		break;
	case LIBINPUT_EVENT_GESTURE_HOLD_END:
		handle_pointer_hold_end_libin(event, &dev->pointer);
		break;
	default:
		fprintf(stderr, "Unknown libinput event %d", event_type);
		break;
	}
}

bool button_state_from_libinput(enum libinput_button_state state, enum wlr_button_state *out) {
	switch (state) {
	case LIBINPUT_BUTTON_STATE_RELEASED:
		*out = WLR_BUTTON_RELEASED;
		return true;
	case LIBINPUT_BUTTON_STATE_PRESSED:
		*out = WLR_BUTTON_PRESSED;
		return true;
	}
	return false;
}

struct wyo_libinput_input_device *device_from_keyboard_libin(
		struct wlr_keyboard *kb) {
	assert(kb->impl == &libinput_keyboard_impl);

	struct wyo_libinput_input_device *dev = wl_container_of(kb, dev, keyboard);
	return dev;
}

static void keyboard_set_leds_libin_kb(struct wlr_keyboard *wlr_kb, uint32_t leds) {
	struct wyo_libinput_input_device *dev = device_from_keyboard_libin(wlr_kb);
	libinput_device_led_update(dev->handle, leds);
}

const struct wlr_keyboard_impl libinput_keyboard_impl = {
	.name = "libinput-keyboard",
	.led_update = keyboard_set_leds_libin_kb
};

void init_device_keyboard(struct wyo_libinput_input_device *dev) {
	const char *name = get_libinput_device_name(dev->handle);
	struct wlr_keyboard *wlr_kb = &dev->keyboard;
	wyo_keyboard_init(wlr_kb, &libinput_keyboard_impl, name);

	libinput_device_led_update(dev->handle, 0);
}

static bool key_state_from_libinput_libin_kb(enum libinput_key_state state, enum wl_keyboard_key_state *out) {
	switch (state) {
	case LIBINPUT_KEY_STATE_RELEASED:
		*out = WL_KEYBOARD_KEY_STATE_RELEASED;
		return true;
	case LIBINPUT_KEY_STATE_PRESSED:
		*out = WL_KEYBOARD_KEY_STATE_PRESSED;
		return true;
	}
	return false;
}

void handle_keyboard_key_libin(struct libinput_event *event,
		struct wlr_keyboard *kb) {
	struct libinput_event_keyboard *kbevent =
		libinput_event_get_keyboard_event(event);
	struct wlr_keyboard_key_event wlr_event = {
		.time_msec = usec_to_msec(libinput_event_keyboard_get_time_usec(kbevent)),
		.keycode = libinput_event_keyboard_get_key(kbevent),
		.update_state = true,
	};
	if (!key_state_from_libinput_libin_kb(libinput_event_keyboard_get_key_state(kbevent), &wlr_event.state)) {
		fprintf(stderr, "Unhandled libinput key state");
		return;
	}
	wyo_keyboard_notify_key(kb, &wlr_event);
}

const struct wlr_pointer_impl libinput_pointer_impl = {
	.name = "libinput-pointer",
};

void init_device_pointer(struct wyo_libinput_input_device *dev) {
	const char *name = get_libinput_device_name(dev->handle);
	struct wlr_pointer *wlr_pointer = &dev->pointer;
	wyo_pointer_init(wlr_pointer, &libinput_pointer_impl, name);
}

struct wyo_libinput_input_device *device_from_pointer_libin(
		struct wlr_pointer *wlr_pointer) {
	assert(wlr_pointer->impl == &libinput_pointer_impl);

	struct wyo_libinput_input_device *dev =
		wl_container_of(wlr_pointer, dev, pointer);
	return dev;
}

void handle_pointer_motion_libin(struct libinput_event *event,
		struct wlr_pointer *pointer) {
	struct libinput_event_pointer *pevent =
		libinput_event_get_pointer_event(event);
	struct wlr_pointer_motion_event wlr_event = {
		.pointer = pointer,
		.time_msec = usec_to_msec(libinput_event_pointer_get_time_usec(pevent)),
		.delta_x = libinput_event_pointer_get_dx(pevent),
		.delta_y = libinput_event_pointer_get_dy(pevent),
		.unaccel_dx = libinput_event_pointer_get_dx_unaccelerated(pevent),
		.unaccel_dy = libinput_event_pointer_get_dy_unaccelerated(pevent),
	};
	wl_signal_emit_mutable(&pointer->events.motion, &wlr_event);
	wl_signal_emit_mutable(&pointer->events.frame, pointer);
}

void handle_pointer_motion_abs_libin(struct libinput_event *event,
		struct wlr_pointer *pointer) {
	struct libinput_event_pointer *pevent =
		libinput_event_get_pointer_event(event);
	struct wlr_pointer_motion_absolute_event wlr_event = {
		.pointer = pointer,
		.time_msec = usec_to_msec(libinput_event_pointer_get_time_usec(pevent)),
		.x = libinput_event_pointer_get_absolute_x_transformed(pevent, 1),
		.y = libinput_event_pointer_get_absolute_y_transformed(pevent, 1),
	};
	wl_signal_emit_mutable(&pointer->events.motion_absolute, &wlr_event);
	wl_signal_emit_mutable(&pointer->events.frame, pointer);
}

static bool pointer_button_state_from_libinput_libin_ptr(enum libinput_button_state state,
		enum wl_pointer_button_state *out) {
	switch (state) {
	case LIBINPUT_BUTTON_STATE_PRESSED:
		*out = WL_POINTER_BUTTON_STATE_PRESSED;
		return true;
	case LIBINPUT_BUTTON_STATE_RELEASED:
		*out = WL_POINTER_BUTTON_STATE_RELEASED;
		return true;
	}
	return false;
}

static bool axis_source_from_libinput_libin_ptr(enum libinput_pointer_axis_source source,
		enum wl_pointer_axis_source *out) {
	switch (source) {
	case LIBINPUT_POINTER_AXIS_SOURCE_WHEEL:
		*out = WL_POINTER_AXIS_SOURCE_WHEEL;
		return true;
	case LIBINPUT_POINTER_AXIS_SOURCE_FINGER:
		*out = WL_POINTER_AXIS_SOURCE_FINGER;
		return true;
	case LIBINPUT_POINTER_AXIS_SOURCE_CONTINUOUS:
		*out = WL_POINTER_AXIS_SOURCE_CONTINUOUS;
		return true;
	case LIBINPUT_POINTER_AXIS_SOURCE_WHEEL_TILT:
		*out = WL_POINTER_AXIS_SOURCE_WHEEL_TILT;
		return true;
	}
	return false;
}

void handle_pointer_button_libin(struct libinput_event *event,
		struct wlr_pointer *pointer) {
	struct libinput_event_pointer *pevent =
		libinput_event_get_pointer_event(event);
	struct wlr_pointer_button_event wlr_event = {
		.pointer = pointer,
		.time_msec = usec_to_msec(libinput_event_pointer_get_time_usec(pevent)),
		.button = libinput_event_pointer_get_button(pevent),
	};
	if (!pointer_button_state_from_libinput_libin_ptr(libinput_event_pointer_get_button_state(pevent),
			&wlr_event.state)) {
		fprintf(stderr, "Unhandled libinput button state");
		return;
	}
	wyo_pointer_notify_button(pointer, &wlr_event);
	wl_signal_emit_mutable(&pointer->events.frame, pointer);
}

void handle_pointer_axis_libin(struct libinput_event *event,
		struct wlr_pointer *pointer) {
	struct libinput_event_pointer *pevent =
		libinput_event_get_pointer_event(event);
	struct wlr_pointer_axis_event wlr_event = {
		.pointer = pointer,
		.time_msec = usec_to_msec(libinput_event_pointer_get_time_usec(pevent)),
	};
	if (!axis_source_from_libinput_libin_ptr(libinput_event_pointer_get_axis_source(pevent), &wlr_event.source)) {
		fprintf(stderr, "Unhandled libinput pointer axis source");
		return;
	}
	const enum libinput_pointer_axis axes[] = {
		LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL,
		LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL,
	};
	for (size_t i = 0; i < sizeof(axes) / sizeof(axes[0]); ++i) {
		if (!libinput_event_pointer_has_axis(pevent, axes[i])) {
			continue;
		}

		switch (axes[i]) {
		case LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL:
			wlr_event.orientation = WL_POINTER_AXIS_VERTICAL_SCROLL;
			break;
		case LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL:
			wlr_event.orientation = WL_POINTER_AXIS_HORIZONTAL_SCROLL;
			break;
		}
		wlr_event.delta =
			libinput_event_pointer_get_axis_value(pevent, axes[i]);
		wlr_event.delta_discrete =
			libinput_event_pointer_get_axis_value_discrete(pevent, axes[i]);
		wlr_event.delta_discrete *= WLR_POINTER_AXIS_DISCRETE_STEP;
		wlr_event.relative_direction = WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL;
		if (libinput_device_config_scroll_get_natural_scroll_enabled(libinput_event_get_device(event))) {
			wlr_event.relative_direction = WL_POINTER_AXIS_RELATIVE_DIRECTION_INVERTED;
		}
		wl_signal_emit_mutable(&pointer->events.axis, &wlr_event);
	}
	wl_signal_emit_mutable(&pointer->events.frame, pointer);
}

void handle_pointer_axis_value120_libin(struct libinput_event *event,
		struct wlr_pointer *pointer, enum wl_pointer_axis_source source) {
	struct libinput_event_pointer *pevent =
		libinput_event_get_pointer_event(event);
	struct wlr_pointer_axis_event wlr_event = {
		.pointer = pointer,
		.time_msec = usec_to_msec(libinput_event_pointer_get_time_usec(pevent)),
		.source = source,
	};

	const enum libinput_pointer_axis axes[] = {
		LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL,
		LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL,
	};
	for (size_t i = 0; i < sizeof(axes) / sizeof(axes[0]); ++i) {
		if (!libinput_event_pointer_has_axis(pevent, axes[i])) {
			continue;
		}
		switch (axes[i]) {
		case LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL:
			wlr_event.orientation = WL_POINTER_AXIS_VERTICAL_SCROLL;
			break;
		case LIBINPUT_POINTER_AXIS_SCROLL_HORIZONTAL:
			wlr_event.orientation = WL_POINTER_AXIS_HORIZONTAL_SCROLL;
			break;
		}
		wlr_event.delta =
			libinput_event_pointer_get_scroll_value(pevent, axes[i]);
		if (source == WL_POINTER_AXIS_SOURCE_WHEEL) {
			wlr_event.delta_discrete =
				libinput_event_pointer_get_scroll_value_v120(pevent, axes[i]);
		}
		wl_signal_emit_mutable(&pointer->events.axis, &wlr_event);
	}
	wl_signal_emit_mutable(&pointer->events.frame, pointer);
}

void handle_pointer_swipe_begin_libin(struct libinput_event *event,
		struct wlr_pointer *pointer) {
	struct libinput_event_gesture *gevent =
		libinput_event_get_gesture_event(event);
	struct wlr_pointer_swipe_begin_event wlr_event = {
		.pointer = pointer,
		.time_msec =
			usec_to_msec(libinput_event_gesture_get_time_usec(gevent)),
		.fingers = libinput_event_gesture_get_finger_count(gevent),
	};
	wl_signal_emit_mutable(&pointer->events.swipe_begin, &wlr_event);
}

void handle_pointer_swipe_update_libin(struct libinput_event *event,
		struct wlr_pointer *pointer) {
	struct libinput_event_gesture *gevent =
		libinput_event_get_gesture_event(event);
	struct wlr_pointer_swipe_update_event wlr_event = {
		.pointer = pointer,
		.time_msec =
			usec_to_msec(libinput_event_gesture_get_time_usec(gevent)),
		.fingers = libinput_event_gesture_get_finger_count(gevent),
		.dx = libinput_event_gesture_get_dx(gevent),
		.dy = libinput_event_gesture_get_dy(gevent),
	};
	wl_signal_emit_mutable(&pointer->events.swipe_update, &wlr_event);
}

void handle_pointer_swipe_end_libin(struct libinput_event *event,
		struct wlr_pointer *pointer) {
	struct libinput_event_gesture *gevent =
		libinput_event_get_gesture_event(event);
	struct wlr_pointer_swipe_end_event wlr_event = {
		.pointer = pointer,
		.time_msec =
			usec_to_msec(libinput_event_gesture_get_time_usec(gevent)),
		.cancelled = libinput_event_gesture_get_cancelled(gevent),
	};
	wl_signal_emit_mutable(&pointer->events.swipe_end, &wlr_event);
}

void handle_pointer_pinch_begin_libin(struct libinput_event *event,
		struct wlr_pointer *pointer) {
	struct libinput_event_gesture *gevent =
		libinput_event_get_gesture_event(event);
	struct wlr_pointer_pinch_begin_event wlr_event = {
		.pointer = pointer,
		.time_msec =
			usec_to_msec(libinput_event_gesture_get_time_usec(gevent)),
		.fingers = libinput_event_gesture_get_finger_count(gevent),
	};
	wl_signal_emit_mutable(&pointer->events.pinch_begin, &wlr_event);
}

void handle_pointer_pinch_update_libin(struct libinput_event *event,
		struct wlr_pointer *pointer) {
	struct libinput_event_gesture *gevent =
		libinput_event_get_gesture_event(event);
	struct wlr_pointer_pinch_update_event wlr_event = {
		.pointer = pointer,
		.time_msec =
			usec_to_msec(libinput_event_gesture_get_time_usec(gevent)),
		.fingers = libinput_event_gesture_get_finger_count(gevent),
		.dx = libinput_event_gesture_get_dx(gevent),
		.dy = libinput_event_gesture_get_dy(gevent),
		.scale = libinput_event_gesture_get_scale(gevent),
		.rotation = libinput_event_gesture_get_angle_delta(gevent),
	};
	wl_signal_emit_mutable(&pointer->events.pinch_update, &wlr_event);
}

void handle_pointer_pinch_end_libin(struct libinput_event *event,
		struct wlr_pointer *pointer) {
	struct libinput_event_gesture *gevent =
		libinput_event_get_gesture_event(event);
	struct wlr_pointer_pinch_end_event wlr_event = {
		.pointer = pointer,
		.time_msec =
			usec_to_msec(libinput_event_gesture_get_time_usec(gevent)),
		.cancelled = libinput_event_gesture_get_cancelled(gevent),
	};
	wl_signal_emit_mutable(&pointer->events.pinch_end, &wlr_event);
}

void handle_pointer_hold_begin_libin(struct libinput_event *event,
		struct wlr_pointer *pointer) {
	struct libinput_event_gesture *gevent =
		libinput_event_get_gesture_event(event);
	struct wlr_pointer_hold_begin_event wlr_event = {
		.pointer = pointer,
		.time_msec =
			usec_to_msec(libinput_event_gesture_get_time_usec(gevent)),
		.fingers = libinput_event_gesture_get_finger_count(gevent),
	};
	wl_signal_emit_mutable(&pointer->events.hold_begin, &wlr_event);
}

void handle_pointer_hold_end_libin(struct libinput_event *event,
		struct wlr_pointer *pointer) {
	struct libinput_event_gesture *gevent =
		libinput_event_get_gesture_event(event);
	struct wlr_pointer_hold_end_event wlr_event = {
		.pointer = pointer,
		.time_msec =
			usec_to_msec(libinput_event_gesture_get_time_usec(gevent)),
		.cancelled = libinput_event_gesture_get_cancelled(gevent),
	};
	wl_signal_emit_mutable(&pointer->events.hold_end, &wlr_event);
}

const struct wlr_switch_impl libinput_switch_impl = {
	.name = "libinput-switch",
};

void init_device_switch(struct wyo_libinput_input_device *dev) {
	const char *name = get_libinput_device_name(dev->handle);
	struct wlr_switch *wlr_switch = &dev->switch_device;
	wyo_switch_init(wlr_switch, &libinput_switch_impl, name);
}

struct wyo_libinput_input_device *device_from_switch_libin(
		struct wlr_switch *wlr_switch) {
	assert(wlr_switch->impl == &libinput_switch_impl);

	struct wyo_libinput_input_device *dev =
		wl_container_of(wlr_switch, dev, switch_device);
	return dev;
}

static bool switch_type_from_libinput_libin_sw(enum libinput_switch type, enum wlr_switch_type *out) {
	switch (type) {
	case LIBINPUT_SWITCH_LID:
		*out = WLR_SWITCH_TYPE_LID;
		return true;
	case LIBINPUT_SWITCH_TABLET_MODE:
		*out = WLR_SWITCH_TYPE_TABLET_MODE;
		return true;
#if HAVE_LIBINPUT_SWITCH_KEYPAD_SLIDE
	case LIBINPUT_SWITCH_KEYPAD_SLIDE:
		*out = WLR_SWITCH_TYPE_KEYPAD_SLIDE;
		return true;
#endif
	}
	return false;
}

static bool switch_state_from_libinput_libin_sw(enum libinput_switch_state state, enum wlr_switch_state *out) {
	switch (state) {
	case LIBINPUT_SWITCH_STATE_OFF:
		*out = WLR_SWITCH_STATE_OFF;
		return true;
	case LIBINPUT_SWITCH_STATE_ON:
		*out = WLR_SWITCH_STATE_ON;
		return true;
	}
	return false;
}

void handle_switch_toggle_libin(struct libinput_event *event,
		struct wlr_switch *wlr_switch) {
	struct libinput_event_switch *sevent =
		libinput_event_get_switch_event(event);
	struct wlr_switch_toggle_event wlr_event = {
		.time_msec = usec_to_msec(libinput_event_switch_get_time_usec(sevent)),
	};
	if (!switch_type_from_libinput_libin_sw(libinput_event_switch_get_switch(sevent), &wlr_event.switch_type)) {
		fprintf(stderr, "Unhandled libinput switch type");
		return;
	}
	if (!switch_state_from_libinput_libin_sw(libinput_event_switch_get_switch_state(sevent), &wlr_event.switch_state)) {
		fprintf(stderr, "Unhandled libinput switch state");
		return;
	}
	wl_signal_emit_mutable(&wlr_switch->events.toggle, &wlr_event);
}

const struct wlr_tablet_pad_impl libinput_tablet_pad_impl = {
	.name = "libinput-tablet-pad",
};

static void group_destroy_libin_tp(struct wlr_tablet_pad_group *group) {
	free(group->buttons);
	free(group->strips);
	free(group->rings);
	free(group);
}

static void add_pad_group_from_libinput_libin_tp(struct wlr_tablet_pad *pad,
		struct libinput_device *device, unsigned int index) {
	struct libinput_tablet_pad_mode_group *li_group =
		libinput_device_tablet_pad_get_mode_group(device, index);
	struct wlr_tablet_pad_group *group = calloc(1, sizeof(*group));
	if (!group) {
		fprintf(stderr, "failed to allocate wyo_tablet_pad_group");
		return;
	}

	for (size_t i = 0; i < pad->ring_count; ++i) {
		if (libinput_tablet_pad_mode_group_has_ring(li_group, i)) {
			++group->ring_count;
		}
	}
	group->rings = calloc(group->ring_count, sizeof(unsigned int));
	if (group->rings == NULL) {
		goto group_fail;
	}

	size_t ring = 0;
	for (size_t i = 0; i < pad->ring_count; ++i) {
		if (libinput_tablet_pad_mode_group_has_ring(li_group, i)) {
			group->rings[ring++] = i;
		}
	}

	for (size_t i = 0; i < pad->strip_count; ++i) {
		if (libinput_tablet_pad_mode_group_has_strip(li_group, i)) {
			++group->strip_count;
		}
	}
	group->strips = calloc(group->strip_count, sizeof(unsigned int));
	if (group->strips == NULL) {
		goto group_fail;
	}
	size_t strip = 0;
	for (size_t i = 0; i < pad->strip_count; ++i) {
		if (libinput_tablet_pad_mode_group_has_strip(li_group, i)) {
			group->strips[strip++] = i;
		}
	}

	for (size_t i = 0; i < pad->button_count; ++i) {
		if (libinput_tablet_pad_mode_group_has_button(li_group, i)) {
			++group->button_count;
		}
	}
	group->buttons = calloc(group->button_count, sizeof(unsigned int));
	if (group->buttons == NULL) {
		goto group_fail;
	}
	size_t button = 0;
	for (size_t i = 0; i < pad->button_count; ++i) {
		if (libinput_tablet_pad_mode_group_has_button(li_group, i)) {
			group->buttons[button++] = i;
		}
	}

	group->mode_count = libinput_tablet_pad_mode_group_get_num_modes(li_group);

	libinput_tablet_pad_mode_group_ref(li_group);

	wl_list_insert(&pad->groups, &group->link);
	return;

group_fail:
	fprintf(stderr, "failed to configure wyo_tablet_pad_group");
	group_destroy_libin_tp(group);
}

void init_device_tablet_pad_libin(struct wyo_libinput_input_device *dev) {
	struct libinput_device *handle = dev->handle;
	const char *name = get_libinput_device_name(handle);
	struct wlr_tablet_pad *wyo_tablet_pad = &dev->tablet_pad;
	wyo_tablet_pad_init(wyo_tablet_pad, &libinput_tablet_pad_impl, name);

	wyo_tablet_pad->button_count =
		libinput_device_tablet_pad_get_num_buttons(handle);
	wyo_tablet_pad->ring_count =
		libinput_device_tablet_pad_get_num_rings(handle);
	wyo_tablet_pad->strip_count =
		libinput_device_tablet_pad_get_num_strips(handle);

	struct udev_device *udev = libinput_device_get_udev_device(handle);
	char **dst = wl_array_add(&wyo_tablet_pad->paths, sizeof(char *));
	*dst = strdup(udev_device_get_syspath(udev));
	udev_device_unref(udev);

	int groups = libinput_device_tablet_pad_get_num_mode_groups(handle);
	for (int i = 0; i < groups; ++i) {
		add_pad_group_from_libinput_libin_tp(wyo_tablet_pad, handle, i);
	}
}

void finish_device_tablet_pad_libin(struct wyo_libinput_input_device *dev) {
	struct wlr_tablet_pad_group *group, *tmp;
	wl_list_for_each_safe(group, tmp, &dev->tablet_pad.groups, link) {
		group_destroy_libin_tp(group);
	}

	wyo_tablet_pad_finish(&dev->tablet_pad);

	int groups = libinput_device_tablet_pad_get_num_mode_groups(dev->handle);
	for (int i = 0; i < groups; ++i) {
		struct libinput_tablet_pad_mode_group *li_group =
			libinput_device_tablet_pad_get_mode_group(dev->handle, i);
		libinput_tablet_pad_mode_group_unref(li_group);
	}
}

struct wyo_libinput_input_device *device_from_tablet_pad_libin(
		struct wlr_tablet_pad *wyo_tablet_pad) {
	assert(wyo_tablet_pad->impl == &libinput_tablet_pad_impl);

	struct wyo_libinput_input_device *dev =
		wl_container_of(wyo_tablet_pad, dev, tablet_pad);
	return dev;
}

void handle_tablet_pad_button_libin(struct libinput_event *event,
		struct wlr_tablet_pad *tablet_pad) {
	struct libinput_event_tablet_pad *pevent =
		libinput_event_get_tablet_pad_event(event);
	struct wlr_tablet_pad_button_event wlr_event = {
		.time_msec = usec_to_msec(libinput_event_tablet_pad_get_time_usec(pevent)),
		.button = libinput_event_tablet_pad_get_button_number(pevent),
		.mode = libinput_event_tablet_pad_get_mode(pevent),
		.group = libinput_tablet_pad_mode_group_get_index(
			libinput_event_tablet_pad_get_mode_group(pevent)),
	};
	if (!button_state_from_libinput(libinput_event_tablet_pad_get_button_state(pevent), &wlr_event.state)) {
		fprintf(stderr, "Unhandled libinput button state");
		return;
	}
	wl_signal_emit_mutable(&tablet_pad->events.button, &wlr_event);
}

void handle_tablet_pad_ring_libin(struct libinput_event *event,
		struct wlr_tablet_pad *tablet_pad) {
	struct libinput_event_tablet_pad *pevent =
		libinput_event_get_tablet_pad_event(event);
	struct wlr_tablet_pad_ring_event wlr_event = {
		.time_msec = usec_to_msec(libinput_event_tablet_pad_get_time_usec(pevent)),
		.ring = libinput_event_tablet_pad_get_ring_number(pevent),
		.position = libinput_event_tablet_pad_get_ring_position(pevent),
		.mode = libinput_event_tablet_pad_get_mode(pevent),
		.source = WLR_TABLET_PAD_RING_SOURCE_UNKNOWN,
	};
	switch (libinput_event_tablet_pad_get_ring_source(pevent)) {
	case LIBINPUT_TABLET_PAD_RING_SOURCE_UNKNOWN:
		wlr_event.source = WLR_TABLET_PAD_RING_SOURCE_UNKNOWN;
		break;
	case LIBINPUT_TABLET_PAD_RING_SOURCE_FINGER:
		wlr_event.source = WLR_TABLET_PAD_RING_SOURCE_FINGER;
		break;
	}
	wl_signal_emit_mutable(&tablet_pad->events.ring, &wlr_event);
}

void handle_tablet_pad_strip_libin(struct libinput_event *event,
		struct wlr_tablet_pad *tablet_pad) {
	struct libinput_event_tablet_pad *pevent =
		libinput_event_get_tablet_pad_event(event);
	struct wlr_tablet_pad_strip_event wlr_event = {
		.time_msec = usec_to_msec(libinput_event_tablet_pad_get_time_usec(pevent)),
		.strip = libinput_event_tablet_pad_get_strip_number(pevent),
		.position = libinput_event_tablet_pad_get_strip_position(pevent),
		.mode = libinput_event_tablet_pad_get_mode(pevent),
		.source = WLR_TABLET_PAD_STRIP_SOURCE_UNKNOWN,
	};
	switch (libinput_event_tablet_pad_get_strip_source(pevent)) {
	case LIBINPUT_TABLET_PAD_STRIP_SOURCE_UNKNOWN:
		wlr_event.source = WLR_TABLET_PAD_STRIP_SOURCE_UNKNOWN;
		break;
	case LIBINPUT_TABLET_PAD_STRIP_SOURCE_FINGER:
		wlr_event.source = WLR_TABLET_PAD_STRIP_SOURCE_FINGER;
		break;
	}
	wl_signal_emit_mutable(&tablet_pad->events.strip, &wlr_event);
}

struct tablet_tool {
	struct wlr_tablet_tool wlr_tool;
	struct libinput_tablet_tool *handle;
	struct wl_list link; // wyo_libinput_input_device.tablet_tools
};

const struct wlr_tablet_impl libinput_tablet_impl = {
	.name = "libinput-tablet-tool",
};

struct libinput_tablet_tool *wyo_libinput_get_tablet_tool_handle(
		struct wlr_tablet_tool *wyo_tablet_tool) {

	struct tablet_tool *tool =
		wl_container_of(wyo_tablet_tool, tool, wlr_tool);

	assert(tool);
	return tool->handle;
}

void init_device_tablet_libin(struct wyo_libinput_input_device *dev) {
	const char *name = get_libinput_device_name(dev->handle);
	struct wlr_tablet *wlr_tablet = &dev->tablet;
	wyo_tablet_init(wlr_tablet, &libinput_tablet_impl, name);

#if HAVE_LIBINPUT_BUSTYPE
	if (libinput_device_get_id_bustype(dev->handle) == BUS_USB)
#endif
	{
		wlr_tablet->usb_vendor_id = libinput_device_get_id_vendor(dev->handle);
		wlr_tablet->usb_product_id = libinput_device_get_id_product(dev->handle);
	}

	libinput_device_get_size(dev->handle, &wlr_tablet->width_mm,
		&wlr_tablet->height_mm);

	struct udev_device *udev = libinput_device_get_udev_device(dev->handle);
	char **dst = wl_array_add(&wlr_tablet->paths, sizeof(char *));
	*dst = strdup(udev_device_get_syspath(udev));
	udev_device_unref(udev);

	wl_list_init(&dev->tablet_tools);
}

static void tool_destroy_libin_tt(struct tablet_tool *tool) {
	wl_signal_emit_mutable(&tool->wlr_tool.events.destroy, &tool->wlr_tool);
	libinput_tablet_tool_unref(tool->handle);
	libinput_tablet_tool_set_user_data(tool->handle, NULL);
	wl_list_remove(&tool->link);
	free(tool);
}

void finish_device_tablet_libin(struct wyo_libinput_input_device *dev) {
	struct tablet_tool *tool, *tmp;
	wl_list_for_each_safe(tool, tmp, &dev->tablet_tools, link) {
		tool_destroy_libin_tt(tool);
	}

	wyo_tablet_finish(&dev->tablet);
}

struct wyo_libinput_input_device *device_from_tablet_libin(
		struct wlr_tablet *wlr_tablet) {
	assert(wlr_tablet->impl == &libinput_tablet_impl);

	struct wyo_libinput_input_device *dev =
		wl_container_of(wlr_tablet, dev, tablet);
	return dev;
}

static bool type_from_libinput_libin_tt(enum libinput_tablet_tool_type type,
		enum wlr_tablet_tool_type *out) {
	switch (type) {
	case LIBINPUT_TABLET_TOOL_TYPE_PEN:
		*out = WLR_TABLET_TOOL_TYPE_PEN;
		return true;
	case LIBINPUT_TABLET_TOOL_TYPE_ERASER:
		*out = WLR_TABLET_TOOL_TYPE_ERASER;
		return true;
	case LIBINPUT_TABLET_TOOL_TYPE_BRUSH:
		*out = WLR_TABLET_TOOL_TYPE_BRUSH;
		return true;
	case LIBINPUT_TABLET_TOOL_TYPE_PENCIL:
		*out = WLR_TABLET_TOOL_TYPE_PENCIL;
		return true;
	case LIBINPUT_TABLET_TOOL_TYPE_AIRBRUSH:
		*out = WLR_TABLET_TOOL_TYPE_AIRBRUSH;
		return true;
	case LIBINPUT_TABLET_TOOL_TYPE_MOUSE:
		*out = WLR_TABLET_TOOL_TYPE_MOUSE;
		return true;
	case LIBINPUT_TABLET_TOOL_TYPE_LENS:
		*out = WLR_TABLET_TOOL_TYPE_LENS;
		return true;
	case LIBINPUT_TABLET_TOOL_TYPE_TOTEM:
		*out = WLR_TABLET_TOOL_TYPE_TOTEM;
		return true;
	}
	return false;
}

static bool proximity_state_from_libinput_libin_tt(enum libinput_tablet_tool_proximity_state state,
		enum wlr_tablet_tool_proximity_state *out) {
	switch (state) {
	case LIBINPUT_TABLET_TOOL_PROXIMITY_STATE_OUT:
		*out = WLR_TABLET_TOOL_PROXIMITY_OUT;
		return true;
	case LIBINPUT_TABLET_TOOL_PROXIMITY_STATE_IN:
		*out = WLR_TABLET_TOOL_PROXIMITY_IN;
		return true;
	}
	return false;
}

static bool tip_state_from_libinput_libin_tt(enum libinput_tablet_tool_tip_state state,
		enum wlr_tablet_tool_tip_state *out) {
	switch (state) {
	case LIBINPUT_TABLET_TOOL_TIP_UP:
		*out = WLR_TABLET_TOOL_TIP_UP;
		return true;
	case LIBINPUT_TABLET_TOOL_TIP_DOWN:
		*out = WLR_TABLET_TOOL_TIP_DOWN;
		return true;
	}
	return false;
}

static struct tablet_tool *get_tablet_tool_libin_tt(
		struct wyo_libinput_input_device *dev,
		struct libinput_tablet_tool *libinput_tool) {
	struct tablet_tool *tool =
		libinput_tablet_tool_get_user_data(libinput_tool);
	if (tool) {
		return tool;
	}

	enum wlr_tablet_tool_type type;
	if (!type_from_libinput_libin_tt(libinput_tablet_tool_get_type(libinput_tool), &type)) {
		fprintf(stderr, "Unhandled libinput tablet tool type");
		return NULL;
	}

	tool = calloc(1, sizeof(*tool));
	if (tool == NULL) {
		fprintf(stderr, "failed to allocate wyo_libinput_tablet_tool");
		return NULL;
	}

	tool->wlr_tool.type = type;
	tool->wlr_tool.hardware_serial =
		libinput_tablet_tool_get_serial(libinput_tool);
	tool->wlr_tool.hardware_wacom =
		libinput_tablet_tool_get_tool_id(libinput_tool);

	tool->wlr_tool.pressure = libinput_tablet_tool_has_pressure(libinput_tool);
	tool->wlr_tool.distance = libinput_tablet_tool_has_distance(libinput_tool);
	tool->wlr_tool.tilt = libinput_tablet_tool_has_tilt(libinput_tool);
	tool->wlr_tool.rotation = libinput_tablet_tool_has_rotation(libinput_tool);
	tool->wlr_tool.slider = libinput_tablet_tool_has_slider(libinput_tool);
	tool->wlr_tool.wheel = libinput_tablet_tool_has_wheel(libinput_tool);

	wl_signal_init(&tool->wlr_tool.events.destroy);

	tool->handle = libinput_tablet_tool_ref(libinput_tool);
	libinput_tablet_tool_set_user_data(libinput_tool, tool);

	wl_list_insert(&dev->tablet_tools, &tool->link);
	return tool;
}

void handle_tablet_tool_axis_libin(struct libinput_event *event,
		struct wlr_tablet *wlr_tablet) {
	struct libinput_event_tablet_tool *tevent =
		libinput_event_get_tablet_tool_event(event);
	struct wyo_libinput_input_device *dev = device_from_tablet_libin(wlr_tablet);
	struct tablet_tool *tool =
		get_tablet_tool_libin_tt(dev, libinput_event_tablet_tool_get_tool(tevent));

	struct wlr_tablet_tool_axis_event wlr_event = {
		.tablet = wlr_tablet,
		.tool = &tool->wlr_tool,
		.time_msec = usec_to_msec(libinput_event_tablet_tool_get_time_usec(tevent)),
	};
	if (libinput_event_tablet_tool_x_has_changed(tevent)) {
		wlr_event.updated_axes |= WLR_TABLET_TOOL_AXIS_X;
		wlr_event.x = libinput_event_tablet_tool_get_x_transformed(tevent, 1);
		wlr_event.dx = libinput_event_tablet_tool_get_dx(tevent);
	}
	if (libinput_event_tablet_tool_y_has_changed(tevent)) {
		wlr_event.updated_axes |= WLR_TABLET_TOOL_AXIS_Y;
		wlr_event.y = libinput_event_tablet_tool_get_y_transformed(tevent, 1);
		wlr_event.dy = libinput_event_tablet_tool_get_dy(tevent);
	}
	if (libinput_event_tablet_tool_pressure_has_changed(tevent)) {
		wlr_event.updated_axes |= WLR_TABLET_TOOL_AXIS_PRESSURE;
		wlr_event.pressure = libinput_event_tablet_tool_get_pressure(tevent);
	}
	if (libinput_event_tablet_tool_distance_has_changed(tevent)) {
		wlr_event.updated_axes |= WLR_TABLET_TOOL_AXIS_DISTANCE;
		wlr_event.distance = libinput_event_tablet_tool_get_distance(tevent);
	}
	if (libinput_event_tablet_tool_tilt_x_has_changed(tevent)) {
		wlr_event.updated_axes |= WLR_TABLET_TOOL_AXIS_TILT_X;
		wlr_event.tilt_x = libinput_event_tablet_tool_get_tilt_x(tevent);
	}
	if (libinput_event_tablet_tool_tilt_y_has_changed(tevent)) {
		wlr_event.updated_axes |= WLR_TABLET_TOOL_AXIS_TILT_Y;
		wlr_event.tilt_y = libinput_event_tablet_tool_get_tilt_y(tevent);
	}
	if (libinput_event_tablet_tool_rotation_has_changed(tevent)) {
		wlr_event.updated_axes |= WLR_TABLET_TOOL_AXIS_ROTATION;
		wlr_event.rotation = libinput_event_tablet_tool_get_rotation(tevent);
	}
	if (libinput_event_tablet_tool_slider_has_changed(tevent)) {
		wlr_event.updated_axes |= WLR_TABLET_TOOL_AXIS_SLIDER;
		wlr_event.slider = libinput_event_tablet_tool_get_slider_position(tevent);
	}
	if (libinput_event_tablet_tool_wheel_has_changed(tevent)) {
		wlr_event.updated_axes |= WLR_TABLET_TOOL_AXIS_WHEEL;
		wlr_event.wheel_delta = libinput_event_tablet_tool_get_wheel_delta(tevent);
	}
	wl_signal_emit_mutable(&wlr_tablet->events.axis, &wlr_event);
}

void handle_tablet_tool_proximity_libin(struct libinput_event *event,
		struct wlr_tablet *wlr_tablet) {
	struct libinput_event_tablet_tool *tevent =
		libinput_event_get_tablet_tool_event(event);
	struct wyo_libinput_input_device *dev = device_from_tablet_libin(wlr_tablet);
	struct tablet_tool *tool =
		get_tablet_tool_libin_tt(dev, libinput_event_tablet_tool_get_tool(tevent));

	struct wlr_tablet_tool_proximity_event wlr_event = {
		.tablet = wlr_tablet,
		.tool = &tool->wlr_tool,
		.time_msec = usec_to_msec(libinput_event_tablet_tool_get_time_usec(tevent)),
		.x = libinput_event_tablet_tool_get_x_transformed(tevent, 1),
		.y = libinput_event_tablet_tool_get_y_transformed(tevent, 1),
	};

	if (!proximity_state_from_libinput_libin_tt(libinput_event_tablet_tool_get_proximity_state(tevent),
			&wlr_event.state)) {
		fprintf(stderr, "Unhandled libinput tablet tool proximity state");
		return;
	}

	wl_signal_emit_mutable(&wlr_tablet->events.proximity, &wlr_event);

	if (libinput_event_tablet_tool_get_proximity_state(tevent) ==
			LIBINPUT_TABLET_TOOL_PROXIMITY_STATE_IN) {
		handle_tablet_tool_axis_libin(event, wlr_tablet);
	}

	// If the tool is not unique, libinput will not find it again after the
	// proximity out, so we should destroy it
	if (!libinput_tablet_tool_is_unique(tool->handle)
			&& libinput_event_tablet_tool_get_proximity_state(tevent) ==
			LIBINPUT_TABLET_TOOL_PROXIMITY_STATE_OUT) {
		// The tool isn't unique, it can't be on multiple tablets
		tool_destroy_libin_tt(tool);
	}
}

void handle_tablet_tool_tip_libin(struct libinput_event *event,
		struct wlr_tablet *wlr_tablet) {
	handle_tablet_tool_axis_libin(event, wlr_tablet);
	struct libinput_event_tablet_tool *tevent =
		libinput_event_get_tablet_tool_event(event);
	struct wyo_libinput_input_device *dev = device_from_tablet_libin(wlr_tablet);
	struct tablet_tool *tool =
		get_tablet_tool_libin_tt(dev, libinput_event_tablet_tool_get_tool(tevent));

	struct wlr_tablet_tool_tip_event wlr_event = {
		.tablet = wlr_tablet,
		.tool = &tool->wlr_tool,
		.time_msec = usec_to_msec(libinput_event_tablet_tool_get_time_usec(tevent)),
		.x = libinput_event_tablet_tool_get_x_transformed(tevent, 1),
		.y = libinput_event_tablet_tool_get_y_transformed(tevent, 1),
	};

	if (!tip_state_from_libinput_libin_tt(libinput_event_tablet_tool_get_tip_state(tevent), &wlr_event.state)) {
		fprintf(stderr, "Unhandled libinput tablet tool tip state");
		return;
	}

	wl_signal_emit_mutable(&wlr_tablet->events.tip, &wlr_event);
}

void handle_tablet_tool_button_libin(struct libinput_event *event,
		struct wlr_tablet *wlr_tablet) {
	handle_tablet_tool_axis_libin(event, wlr_tablet);
	struct libinput_event_tablet_tool *tevent =
		libinput_event_get_tablet_tool_event(event);
	struct wyo_libinput_input_device *dev = device_from_tablet_libin(wlr_tablet);
	struct tablet_tool *tool =
		get_tablet_tool_libin_tt(dev, libinput_event_tablet_tool_get_tool(tevent));

	struct wlr_tablet_tool_button_event wlr_event = {
		.tablet = wlr_tablet,
		.tool = &tool->wlr_tool,
		.time_msec = usec_to_msec(libinput_event_tablet_tool_get_time_usec(tevent)),
		.button = libinput_event_tablet_tool_get_button(tevent),
	};

	if (!button_state_from_libinput(libinput_event_tablet_tool_get_button_state(tevent), &wlr_event.state)) {
		fprintf(stderr, "Unhandled libinput button state");
		return;
	}

	wl_signal_emit_mutable(&wlr_tablet->events.button, &wlr_event);
}

const struct wlr_touch_impl libinput_touch_impl = {
	.name = "libinput-touch",
};

void init_device_touch(struct wyo_libinput_input_device *dev) {
	const char *name = get_libinput_device_name(dev->handle);
	struct wlr_touch *wlr_touch = &dev->touch;
	wyo_touch_init(wlr_touch, &libinput_touch_impl, name);

	libinput_device_get_size(dev->handle, &wlr_touch->width_mm,
		&wlr_touch->height_mm);
}

struct wyo_libinput_input_device *device_from_touch_libin(
		struct wlr_touch *wlr_touch) {
	assert(wlr_touch->impl == &libinput_touch_impl);

	struct wyo_libinput_input_device *dev =
		wl_container_of(wlr_touch, dev, touch);
	return dev;
}

void handle_touch_down_libin(struct libinput_event *event,
		struct wlr_touch *touch) {
	struct libinput_event_touch *tevent =
		libinput_event_get_touch_event(event);
	struct wlr_touch_down_event wlr_event = { 0 };
	wlr_event.touch = touch;
	wlr_event.time_msec =
		usec_to_msec(libinput_event_touch_get_time_usec(tevent));
	wlr_event.touch_id = libinput_event_touch_get_seat_slot(tevent);
	wlr_event.x = libinput_event_touch_get_x_transformed(tevent, 1);
	wlr_event.y = libinput_event_touch_get_y_transformed(tevent, 1);
	wl_signal_emit_mutable(&touch->events.down, &wlr_event);
}

void handle_touch_up_libin(struct libinput_event *event,
		struct wlr_touch *touch) {
	struct libinput_event_touch *tevent =
		libinput_event_get_touch_event(event);
	struct wlr_touch_up_event wlr_event = {
		.touch = touch,
		.time_msec = usec_to_msec(libinput_event_touch_get_time_usec(tevent)),
		.touch_id = libinput_event_touch_get_seat_slot(tevent),
	};
	wl_signal_emit_mutable(&touch->events.up, &wlr_event);
}

void handle_touch_motion_libin(struct libinput_event *event,
		struct wlr_touch *touch) {
	struct libinput_event_touch *tevent =
		libinput_event_get_touch_event(event);
	struct wlr_touch_motion_event wlr_event = {
		.touch = touch,
		.time_msec = usec_to_msec(libinput_event_touch_get_time_usec(tevent)),
		.touch_id = libinput_event_touch_get_seat_slot(tevent),
		.x = libinput_event_touch_get_x_transformed(tevent, 1),
		.y = libinput_event_touch_get_y_transformed(tevent, 1),
	};
	wl_signal_emit_mutable(&touch->events.motion, &wlr_event);
}

void handle_touch_cancel_libin(struct libinput_event *event,
		struct wlr_touch *touch) {
	struct libinput_event_touch *tevent =
		libinput_event_get_touch_event(event);
	struct wlr_touch_cancel_event wlr_event = {
		.touch = touch,
		.time_msec = usec_to_msec(libinput_event_touch_get_time_usec(tevent)),
		.touch_id = libinput_event_touch_get_seat_slot(tevent),
	};
	wl_signal_emit_mutable(&touch->events.cancel, &wlr_event);
}

void handle_touch_frame_libin(struct libinput_event *event,
		struct wlr_touch *touch) {
	wl_signal_emit_mutable(&touch->events.frame, NULL);
}

#pragma GCC diagnostic pop

/* DRM backend, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

int32_t calculate_refresh_rate(const drmModeModeInfo *mode) {
	int32_t refresh = (mode->clock * 1000000LL / mode->htotal +
		mode->vtotal / 2) / mode->vtotal;

	if (mode->flags & DRM_MODE_FLAG_INTERLACE) {
		refresh *= 2;
	}

	if (mode->flags & DRM_MODE_FLAG_DBLSCAN) {
		refresh /= 2;
	}

	if (mode->vscan > 1) {
		refresh /= mode->vscan;
	}

	return refresh;
}

enum wlr_output_mode_aspect_ratio get_picture_aspect_ratio(const drmModeModeInfo *mode) {
	switch (mode->flags & DRM_MODE_FLAG_PIC_AR_MASK) {
	case DRM_MODE_FLAG_PIC_AR_NONE:
		return WLR_OUTPUT_MODE_ASPECT_RATIO_NONE;
	case DRM_MODE_FLAG_PIC_AR_4_3:
		return WLR_OUTPUT_MODE_ASPECT_RATIO_4_3;
	case DRM_MODE_FLAG_PIC_AR_16_9:
		return WLR_OUTPUT_MODE_ASPECT_RATIO_16_9;
	case DRM_MODE_FLAG_PIC_AR_64_27:
		return WLR_OUTPUT_MODE_ASPECT_RATIO_64_27;
	case DRM_MODE_FLAG_PIC_AR_256_135:
		return WLR_OUTPUT_MODE_ASPECT_RATIO_256_135;
	default:
		fprintf(stderr, "Unknown mode picture aspect ratio: %u",
			mode->flags & DRM_MODE_FLAG_PIC_AR_MASK);
		return WLR_OUTPUT_MODE_ASPECT_RATIO_NONE;
	}
}

void parse_edid(struct wlr_drm_connector *conn, size_t len, const uint8_t *data) {
	struct wyo_output *output = &conn->output;

	free(output->make);
	free(output->model);
	free(output->serial);
	output->make = NULL;
	output->model = NULL;
	output->serial = NULL;

	struct di_info *info = di_info_parse_edid(data, len);
	if (info == NULL) {
		fprintf(stderr, "Failed to parse EDID");
		return;
	}

	const struct di_edid *edid = di_info_get_edid(info);
	const struct di_edid_vendor_product *vendor_product = di_edid_get_vendor_product(edid);
	char pnp_id[] = {
		vendor_product->manufacturer[0],
		vendor_product->manufacturer[1],
		vendor_product->manufacturer[2],
		'\0',
	};
	const char *manu = get_pnp_manufacturer(vendor_product->manufacturer);
	if (!manu) {
		manu = pnp_id;
	}
	output->make = strdup(manu);

	output->model = di_info_get_model(info);
	output->serial = di_info_get_serial(info);

	const struct di_color_primaries *color_characteristics = di_info_get_default_color_primaries(info);
	if (color_characteristics->has_primaries) {
		output->default_primaries_value = (struct wlr_color_primaries) {
			.red = { .x = color_characteristics->primary[0].x, .y = color_characteristics->primary[0].y },
			.green = { .x = color_characteristics->primary[1].x, .y = color_characteristics->primary[1].y },
			.blue = { .x = color_characteristics->primary[2].x, .y = color_characteristics->primary[2].y },
			.white = { .x = color_characteristics->default_white.x, .y = color_characteristics->default_white.y },
		};
		output->default_primaries = &output->default_primaries_value;
	}

	const struct di_supported_signal_colorimetry *colorimetry = di_info_get_supported_signal_colorimetry(info);
	bool has_bt2020 = colorimetry->bt2020_cycc || colorimetry->bt2020_ycc || colorimetry->bt2020_rgb;
	if (conn->props.colorspace != 0 && has_bt2020) {
		output->supported_primaries |= WLR_COLOR_NAMED_PRIMARIES_BT2020;
	}

	const struct di_hdr_static_metadata *hdr_static_metadata = di_info_get_hdr_static_metadata(info);
	if (conn->props.hdr_output_metadata != 0 && hdr_static_metadata->type1 && hdr_static_metadata->pq) {
		output->supported_transfer_functions |= WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ;
	}

	di_info_destroy(info);
}

const char *drm_connector_status_str(drmModeConnection status) {
	switch (status) {
	case DRM_MODE_CONNECTED:
		return "connected";
	case DRM_MODE_DISCONNECTED:
		return "disconnected";
	case DRM_MODE_UNKNOWNCONNECTION:
		return "unknown";
	}
	return "<unsupported>";
}

static bool is_taken_drmu(size_t n, const uint32_t arr[static n], uint32_t key) {
	for (size_t i = 0; i < n; ++i) {
		if (arr[i] == key) {
			return true;
		}
	}
	return false;
}

/*
 * Store all of the non-recursive state in a struct, so we aren't literally
 * passing 12 arguments to a function.
 */
struct match_state {
	const size_t num_conns;
	const uint32_t *restrict conns;
	const size_t num_crtcs;
	size_t score;
	size_t replaced;
	uint32_t *restrict res;
	uint32_t *restrict best;
	const uint32_t *restrict orig;
	bool exit_early;
};

/**
 * Step to process a CRTC.
 *
 * This is a naive implementation of maximum bipartite matching.
 *
 * score: The number of connectors we've matched so far.
 * replaced: The number of changes from the original solution.
 * crtc_index: The index of the current CRTC.
 *
 * This tries to match a solution as close to st->orig as it can.
 *
 * Returns whether we've set a new best element with this solution.
 */
static bool match_connectors_with_crtcs__drmu(struct match_state *st,
		size_t score, size_t replaced, size_t crtc_index) {
	// Finished
	if (crtc_index >= st->num_crtcs) {
		if (score > st->score ||
				(score == st->score && replaced < st->replaced)) {
			st->score = score;
			st->replaced = replaced;
			memcpy(st->best, st->res, sizeof(st->best[0]) * st->num_crtcs);

			st->exit_early = (st->score == st->num_crtcs
					|| st->score == st->num_conns)
					&& st->replaced == 0;

			return true;
		} else {
			return false;
		}
	}

	bool has_best = false;

	/*
	 * Attempt to use the current solution first, to try and avoid
	 * recalculating everything
	 */
	if (st->orig[crtc_index] != UNMATCHED && !is_taken_drmu(crtc_index, st->res, st->orig[crtc_index])) {
		st->res[crtc_index] = st->orig[crtc_index];
		size_t crtc_score = st->conns[st->res[crtc_index]] != 0 ? 1 : 0;
		if (match_connectors_with_crtcs__drmu(st, score + crtc_score, replaced, crtc_index + 1)) {
			has_best = true;
		}
	}
	if (st->exit_early) {
		return true;
	}

	if (st->orig[crtc_index] != UNMATCHED) {
		++replaced;
	}

	for (size_t candidate = 0; candidate < st->num_conns; ++candidate) {
		// We tried this earlier
		if (candidate == st->orig[crtc_index]) {
			continue;
		}

		// Not compatible
		if (!(st->conns[candidate] & (1 << crtc_index))) {
			continue;
		}

		// Already taken
		if (is_taken_drmu(crtc_index, st->res, candidate)) {
			continue;
		}

		st->res[crtc_index] = candidate;
		size_t crtc_score = st->conns[candidate] != 0 ? 1 : 0;
		if (match_connectors_with_crtcs__drmu(st, score + crtc_score, replaced, crtc_index + 1)) {
			has_best = true;
		}

		if (st->exit_early) {
			return true;
		}
	}

	// Maybe this CRTC can't be matched
	st->res[crtc_index] = UNMATCHED;
	if (match_connectors_with_crtcs__drmu(st, score, replaced, crtc_index + 1)) {
		has_best = true;
	}

	return has_best;
}

void match_connectors_with_crtcs(size_t num_conns,
		const uint32_t conns[static restrict num_conns],
		size_t num_crtcs, const uint32_t prev_crtcs[static restrict num_crtcs],
		uint32_t new_crtcs[static restrict num_crtcs]) {
	uint32_t solution[num_crtcs];
	for (size_t i = 0; i < num_crtcs; ++i) {
		solution[i] = UNMATCHED;
	}

	struct match_state st = {
		.num_conns = num_conns,
		.num_crtcs = num_crtcs,
		.score = 0,
		.replaced = SIZE_MAX,
		.conns = conns,
		.res = solution,
		.best = new_crtcs,
		.orig = prev_crtcs,
		.exit_early = false,
	};

	match_connectors_with_crtcs__drmu(&st, 0, 0, 0);
}

void generate_cvt_mode(drmModeModeInfo *mode, int hdisplay, int vdisplay,
		float vrefresh) {
	// TODO: depending on capabilities advertised in the EDID, use reduced
	// blanking if possible (and update sync polarity)
	struct di_cvt_options options = {
		.red_blank_ver = DI_CVT_REDUCED_BLANKING_NONE,
		.h_pixels = hdisplay,
		.v_lines = vdisplay,
		.ip_freq_rqd = vrefresh ? vrefresh : 60,
	};
	struct di_cvt_timing timing;
	di_cvt_compute(&timing, &options);

	uint16_t hsync_start = hdisplay + timing.h_front_porch;
	uint16_t vsync_start = timing.v_lines_rnd + timing.v_front_porch;
	uint16_t hsync_end = hsync_start + timing.h_sync;
	uint16_t vsync_end = vsync_start + timing.v_sync;

	*mode = (drmModeModeInfo){
		.clock = roundf(timing.act_pixel_freq * 1000),
		.hdisplay = hdisplay,
		.vdisplay = timing.v_lines_rnd,
		.hsync_start = hsync_start,
		.vsync_start = vsync_start,
		.hsync_end = hsync_end,
		.vsync_end = vsync_end,
		.htotal = hsync_end + timing.h_back_porch,
		.vtotal = vsync_end + timing.v_back_porch,
		.vrefresh = roundf(timing.act_frame_rate),
		.flags = DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_PVSYNC,
	};
	snprintf(mode->name, sizeof(mode->name), "%dx%d", hdisplay, vdisplay);
}

/*
 * Creates a mapping between property names and an array index where to store
 * the ids.  The prop_info arrays must be sorted by name, as bsearch is used to
 * search them.
 */
struct prop_info {
	const char *name;
	size_t index;
};

static const struct prop_info connector_info[] = {
#define INDEX(name) (offsetof(struct wlr_drm_connector_props, name) / sizeof(uint32_t))
	{ "CRTC_ID", INDEX(crtc_id) },
	{ "Colorspace", INDEX(colorspace) },
	{ "DPMS", INDEX(dpms) },
	{ "EDID", INDEX(edid) },
	{ "HDR_OUTPUT_METADATA", INDEX(hdr_output_metadata) },
	{ "PATH", INDEX(path) },
	{ "content type", INDEX(content_type) },
	{ "link-status", INDEX(link_status) },
	{ "max bpc", INDEX(max_bpc) },
	{ "non-desktop", INDEX(non_desktop) },
	{ "panel orientation", INDEX(panel_orientation) },
	{ "subconnector", INDEX(subconnector) },
	{ "vrr_capable", INDEX(vrr_capable) },
#undef INDEX
};

static const struct prop_info crtc_info[] = {
#define INDEX(name) (offsetof(struct wlr_drm_crtc_props, name) / sizeof(uint32_t))
	{ "ACTIVE", INDEX(active) },
	{ "GAMMA_LUT", INDEX(gamma_lut) },
	{ "GAMMA_LUT_SIZE", INDEX(gamma_lut_size) },
	{ "MODE_ID", INDEX(mode_id) },
	{ "OUT_FENCE_PTR", INDEX(out_fence_ptr) },
	{ "VRR_ENABLED", INDEX(vrr_enabled) },
#undef INDEX
};

static const struct prop_info plane_info[] = {
#define INDEX(name) (offsetof(struct wlr_drm_plane_props, name) / sizeof(uint32_t))
	{ "CRTC_H", INDEX(crtc_h) },
	{ "CRTC_ID", INDEX(crtc_id) },
	{ "CRTC_W", INDEX(crtc_w) },
	{ "CRTC_X", INDEX(crtc_x) },
	{ "CRTC_Y", INDEX(crtc_y) },
	{ "FB_DAMAGE_CLIPS", INDEX(fb_damage_clips) },
	{ "FB_ID", INDEX(fb_id) },
	{ "HOTSPOT_X", INDEX(hotspot_x) },
	{ "HOTSPOT_Y", INDEX(hotspot_y) },
	{ "IN_FENCE_FD", INDEX(in_fence_fd) },
	{ "IN_FORMATS", INDEX(in_formats) },
	{ "SIZE_HINTS", INDEX(size_hints) },
	{ "SRC_H", INDEX(src_h) },
	{ "SRC_W", INDEX(src_w) },
	{ "SRC_X", INDEX(src_x) },
	{ "SRC_Y", INDEX(src_y) },
	{ "rotation", INDEX(rotation) },
	{ "type", INDEX(type) },
#undef INDEX
};

static int cmp_prop_info_drmp(const void *arg1, const void *arg2) {
	const char *key = arg1;
	const struct prop_info *elem = arg2;

	return strcmp(key, elem->name);
}

static bool scan_properties_drmp(int fd, uint32_t id, uint32_t type, uint32_t *result,
		const struct prop_info *info, size_t info_len) {
	drmModeObjectProperties *props = drmModeObjectGetProperties(fd, id, type);
	if (!props) {
		fprintf(stderr, "Failed to get DRM object %" PRIu32 " properties", id);
		return false;
	}

	for (uint32_t i = 0; i < props->count_props; ++i) {
		drmModePropertyRes *prop = drmModeGetProperty(fd, props->props[i]);
		if (!prop) {
			fprintf(stderr, "Failed to get property %" PRIu32 " of DRM object %" PRIu32, props->props[i], id);
			continue;
		}

		const struct prop_info *p =
			bsearch(prop->name, info, info_len, sizeof(info[0]), cmp_prop_info_drmp);
		if (p) {
			result[p->index] = prop->prop_id;
		}

		drmModeFreeProperty(prop);
	}

	drmModeFreeObjectProperties(props);
	return true;
}

bool get_drm_connector_props(int fd, uint32_t id, struct wlr_drm_connector_props *out) {
	return scan_properties_drmp(fd, id, DRM_MODE_OBJECT_CONNECTOR, (uint32_t *)out,
		connector_info, sizeof(connector_info) / sizeof(connector_info[0]));
}

bool get_drm_crtc_props(int fd, uint32_t id, struct wlr_drm_crtc_props *out) {
	return scan_properties_drmp(fd, id, DRM_MODE_OBJECT_CRTC, (uint32_t *)out,
		crtc_info, sizeof(crtc_info) / sizeof(crtc_info[0]));
}

bool get_drm_plane_props(int fd, uint32_t id, struct wlr_drm_plane_props *out) {
	return scan_properties_drmp(fd, id, DRM_MODE_OBJECT_PLANE, (uint32_t *)out,
		plane_info, sizeof(plane_info) / sizeof(plane_info[0]));
}

bool get_drm_prop(int fd, uint32_t obj, uint32_t prop, uint64_t *ret) {
	drmModeObjectProperties *props =
		drmModeObjectGetProperties(fd, obj, DRM_MODE_OBJECT_ANY);
	if (!props) {
		return false;
	}

	bool found = false;

	for (uint32_t i = 0; i < props->count_props; ++i) {
		if (props->props[i] == prop) {
			*ret = props->prop_values[i];
			found = true;
			break;
		}
	}

	drmModeFreeObjectProperties(props);
	return found;
}

void *get_drm_prop_blob(int fd, uint32_t obj, uint32_t prop, size_t *ret_len) {
	uint64_t blob_id;
	if (!get_drm_prop(fd, obj, prop, &blob_id)) {
		return NULL;
	}

	drmModePropertyBlobRes *blob = drmModeGetPropertyBlob(fd, blob_id);
	if (!blob) {
		return NULL;
	}

	void *ptr = malloc(blob->length);
	if (!ptr) {
		drmModeFreePropertyBlob(blob);
		return NULL;
	}

	memcpy(ptr, blob->data, blob->length);
	*ret_len = blob->length;

	drmModeFreePropertyBlob(blob);
	return ptr;
}

char *get_drm_prop_enum(int fd, uint32_t obj, uint32_t prop_id) {
	uint64_t value;
	if (!get_drm_prop(fd, obj, prop_id, &value)) {
		return NULL;
	}

	drmModePropertyRes *prop = drmModeGetProperty(fd, prop_id);
	if (!prop) {
		return NULL;
	}

	char *str = NULL;
	for (int i = 0; i < prop->count_enums; i++) {
		if (prop->enums[i].value == value) {
			str = strdup(prop->enums[i].name);
			break;
		}
	}

	drmModeFreeProperty(prop);

	return str;
}

bool introspect_drm_prop_range(int fd, uint32_t prop_id,
		uint64_t *min, uint64_t *max) {
	drmModePropertyRes *prop = drmModeGetProperty(fd, prop_id);
	if (!prop) {
		return false;
	}

	if (drmModeGetPropertyType(prop) != DRM_MODE_PROP_RANGE) {
		drmModeFreeProperty(prop);
		return false;
	}

	assert(prop->count_values == 2);

	if (min != NULL) {
		*min = prop->values[0];
	}
	if (max != NULL) {
		*max = prop->values[1];
	}

	drmModeFreeProperty(prop);
	return true;
}

void drm_fb_clear(struct wlr_drm_fb **fb_ptr) {
	if (*fb_ptr == NULL) {
		return;
	}

	struct wlr_drm_fb *fb = *fb_ptr;
	wyo_buffer_unlock(fb->wlr_buf); // may destroy the buffer

	*fb_ptr = NULL;
}

struct wlr_drm_fb *drm_fb_lock(struct wlr_drm_fb *fb) {
	wyo_buffer_lock(fb->wlr_buf);
	return fb;
}

static void drm_fb_handle_destroy_drmfb(struct wlr_addon *addon) {
	struct wlr_drm_fb *fb = wl_container_of(addon, fb, addon);
	drm_fb_destroy(fb);
}

static const struct wlr_addon_interface fb_addon_impl_drmfb = {
	.name = "wlr_drm_fb",
	.destroy = drm_fb_handle_destroy_drmfb,
};

static uint32_t get_fb_for_bo_drmfb(struct wlr_drm_backend *drm,
		struct wlr_dmabuf_attributes *dmabuf, uint32_t handles[static 4]) {
	uint64_t modifiers[4] = {0};
	for (int i = 0; i < dmabuf->n_planes; i++) {
		// KMS requires all BO planes to have the same modifier
		modifiers[i] = dmabuf->modifier;
	}

	uint32_t id = 0;
	if (drm->addfb2_modifiers && dmabuf->modifier != DRM_FORMAT_MOD_INVALID) {
		if (drmModeAddFB2WithModifiers(drm->fd, dmabuf->width, dmabuf->height,
				dmabuf->format, handles, dmabuf->stride, dmabuf->offset,
				modifiers, &id, DRM_MODE_FB_MODIFIERS) != 0) {
			fprintf(stderr, "drmModeAddFB2WithModifiers failed");
		}
	} else {
		if (dmabuf->modifier != DRM_FORMAT_MOD_INVALID &&
				dmabuf->modifier != DRM_FORMAT_MOD_LINEAR) {
			fprintf(stderr, "Cannot import DRM framebuffer with explicit "
				"modifier 0x%"PRIX64, dmabuf->modifier);
			return 0;
		}

		int ret = drmModeAddFB2(drm->fd, dmabuf->width, dmabuf->height,
			dmabuf->format, handles, dmabuf->stride, dmabuf->offset, &id, 0);
		if (ret != 0 && dmabuf->format == DRM_FORMAT_ARGB8888 &&
				dmabuf->n_planes == 1 && dmabuf->offset[0] == 0) {
			// Some big-endian machines don't support drmModeAddFB2. Try a
			// last-resort fallback for ARGB8888 buffers, like Xorg's
			// modesetting driver does.
			fprintf(stderr, "drmModeAddFB2 failed (%s), falling back to "
				"legacy drmModeAddFB", strerror(-ret));

			uint32_t depth = 32;
			uint32_t bpp = 32;
			ret = drmModeAddFB(drm->fd, dmabuf->width, dmabuf->height, depth,
				bpp, dmabuf->stride[0], handles[0], &id);
			if (ret != 0) {
				fprintf(stderr, "drmModeAddFB failed");
			}
		} else if (ret != 0) {
			fprintf(stderr, "drmModeAddFB2 failed");
		}
	}

	return id;
}

static void close_all_bo_handles_drmfb(struct wlr_drm_backend *drm,
		uint32_t handles[static 4]) {
	for (int i = 0; i < 4; ++i) {
		if (handles[i] == 0) {
			continue;
		}

		// If multiple planes share the same BO handle, avoid double-closing it
		bool already_closed = false;
		for (int j = 0; j < i; ++j) {
			if (handles[i] == handles[j]) {
				already_closed = true;
				break;
			}
		}
		if (already_closed) {
			continue;
		}

		if (drmCloseBufferHandle(drm->fd, handles[i]) != 0) {
			fprintf(stderr, "drmCloseBufferHandle failed");
		}
	}
}

static void drm_poisoned_fb_handle_destroy_drmfb(struct wlr_addon *addon) {
	wyo_addon_finish(addon);
	free(addon);
}

static const struct wlr_addon_interface poisoned_fb_addon_impl_drmfb = {
	.name = "wlr_drm_poisoned_fb",
	.destroy = drm_poisoned_fb_handle_destroy_drmfb,
};

static bool is_buffer_poisoned_drmfb(struct wlr_drm_backend *drm,
		struct wlr_buffer *buf) {
	return wyo_addon_find(&buf->addons, drm, &poisoned_fb_addon_impl_drmfb) != NULL;
}

/**
 * Mark the buffer as "poisoned", ie. it cannot be imported into KMS. This
 * allows us to avoid repeatedly trying to import it when it's not
 * scanout-capable.
 */
static void poison_buffer_drmfb(struct wlr_drm_backend *drm,
		struct wlr_buffer *buf) {
	struct wlr_addon *addon = calloc(1, sizeof(*addon));
	if (addon == NULL) {
		fprintf(stderr, "Allocation failed");
		return;
	}
	wyo_addon_init(addon, &buf->addons, drm, &poisoned_fb_addon_impl_drmfb);
	fprintf(stderr, "Poisoning buffer");
}

static struct wlr_drm_fb *drm_fb_create_drmfb(struct wlr_drm_backend *drm,
		struct wlr_buffer *buf, const struct wlr_drm_format_set *formats) {
	struct wlr_dmabuf_attributes attribs;
	if (!wyo_buffer_get_dmabuf(buf, &attribs)) {
		fprintf(stderr, "Failed to get DMA-BUF from buffer");
		return NULL;
	}

	if (is_buffer_poisoned_drmfb(drm, buf)) {
		fprintf(stderr, "Buffer is poisoned");
		return NULL;
	}

	struct wlr_drm_fb *fb = calloc(1, sizeof(*fb));
	if (!fb) {
		fprintf(stderr, "Allocation failed");
		return NULL;
	}

	if (formats && !wyo_drm_format_set_has(formats, attribs.format,
			attribs.modifier)) {
		// The format isn't supported by the plane. Try stripping the alpha
		// channel, if any.
		const struct wlr_pixel_format_info *info =
			drm_get_pixel_format_info(attribs.format);
		if (info != NULL && info->opaque_substitute != DRM_FORMAT_INVALID &&
				wyo_drm_format_set_has(formats, info->opaque_substitute, attribs.modifier)) {
			attribs.format = info->opaque_substitute;
		} else {
			fprintf(stderr, "Buffer format 0x%"PRIX32" with modifier "
				"0x%"PRIX64" cannot be scanned out",
				attribs.format, attribs.modifier);
			goto error_fb;
		}
	}

	uint32_t handles[4] = {0};
	for (int i = 0; i < attribs.n_planes; ++i) {
		int ret = drmPrimeFDToHandle(drm->fd, attribs.fd[i], &handles[i]);
		if (ret != 0) {
			fprintf(stderr, "drmPrimeFDToHandle failed");
			goto error_bo_handle;
		}
	}

	fb->id = get_fb_for_bo_drmfb(drm, &attribs, handles);
	if (!fb->id) {
		fprintf(stderr, "Failed to import BO in KMS");
		poison_buffer_drmfb(drm, buf);
		goto error_bo_handle;
	}

	close_all_bo_handles_drmfb(drm, handles);

	fb->backend = drm;
	fb->wlr_buf = buf;

	wyo_addon_init(&fb->addon, &buf->addons, drm, &fb_addon_impl_drmfb);
	wl_list_insert(&drm->fbs, &fb->link);

	return fb;

error_bo_handle:
	close_all_bo_handles_drmfb(drm, handles);
error_fb:
	free(fb);
	return NULL;
}

void drm_fb_destroy(struct wlr_drm_fb *fb) {
	struct wlr_drm_backend *drm = fb->backend;

	wl_list_remove(&fb->link);
	wyo_addon_finish(&fb->addon);

	int ret = drmModeCloseFB(drm->fd, fb->id);
	if (ret == -EINVAL) {
		ret = drmModeRmFB(drm->fd, fb->id);
	}
	if (ret != 0) {
		fprintf(stderr, "Failed to close FB: %s", strerror(-ret));
	}

	free(fb);
}

bool drm_fb_import(struct wlr_drm_fb **fb_ptr, struct wlr_drm_backend *drm,
		struct wlr_buffer *buf, const struct wlr_drm_format_set *formats) {
	struct wlr_drm_fb *fb;
	struct wlr_addon *addon = wyo_addon_find(&buf->addons, drm, &fb_addon_impl_drmfb);
	if (addon != NULL) {
		fb = wl_container_of(addon, fb, addon);
	} else {
		fb = drm_fb_create_drmfb(drm, buf, formats);
		if (!fb) {
			return false;
		}
	}

	wyo_buffer_lock(buf);
	drm_fb_move(fb_ptr, &fb);
	return true;
}

void drm_fb_move(struct wlr_drm_fb **new, struct wlr_drm_fb **old) {
	drm_fb_clear(new);
	*new = *old;
	*old = NULL;
}

void drm_fb_copy(struct wlr_drm_fb **new, struct wlr_drm_fb *old) {
	drm_fb_clear(new);
	if (old != NULL) {
		*new = drm_fb_lock(old);
	}
}

#if HAVE_LIBLIFTOFF
#endif

// Output state which needs a KMS commit to be applied
static const uint32_t COMMIT_OUTPUT_STATE_drm =
	WYO_OUTPUT_STATE_BUFFER |
	WYO_OUTPUT_STATE_MODE |
	WYO_OUTPUT_STATE_ENABLED |
	WYO_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED |
	WYO_OUTPUT_STATE_LAYERS |
	WYO_OUTPUT_STATE_WAIT_TIMELINE |
	WYO_OUTPUT_STATE_SIGNAL_TIMELINE |
	WYO_OUTPUT_STATE_COLOR_TRANSFORM |
	WYO_OUTPUT_STATE_IMAGE_DESCRIPTION;

static const uint32_t SUPPORTED_OUTPUT_STATE_drm =
	WYO_OUTPUT_STATE_BACKEND_OPTIONAL | COMMIT_OUTPUT_STATE_drm;

bool check_drm_features(struct wlr_drm_backend *drm) {
	if (drmGetCap(drm->fd, DRM_CAP_CURSOR_WIDTH, &drm->cursor_width)) {
		drm->cursor_width = 64;
	}
	if (drmGetCap(drm->fd, DRM_CAP_CURSOR_HEIGHT, &drm->cursor_height)) {
		drm->cursor_height = 64;
	}

	uint64_t cap;
	if (drmGetCap(drm->fd, DRM_CAP_PRIME, &cap) ||
			!(cap & DRM_PRIME_CAP_IMPORT)) {
		fprintf(stderr, "PRIME import not supported");
		return false;
	}

	if (drm->parent) {
		if (drmGetCap(drm->parent->fd, DRM_CAP_PRIME, &cap) ||
				!(cap & DRM_PRIME_CAP_EXPORT)) {
			fprintf(stderr,
				"PRIME export not supported on primary GPU");
			return false;
		}
	}

	if (drmSetClientCap(drm->fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1)) {
		fprintf(stderr, "DRM universal planes unsupported");
		return false;
	}

	if (drmGetCap(drm->fd, DRM_CAP_CRTC_IN_VBLANK_EVENT, &cap) || !cap) {
		fprintf(stderr, "DRM_CRTC_IN_VBLANK_EVENT unsupported");
		return false;
	}

	if (drmGetCap(drm->fd, DRM_CAP_TIMESTAMP_MONOTONIC, &cap) || !cap) {
		fprintf(stderr, "DRM_CAP_TIMESTAMP_MONOTONIC unsupported");
		return false;
	}

	if (wyo_env_parse_bool_common("WLR_DRM_FORCE_LIBLIFTOFF")) {
#if HAVE_LIBLIFTOFF
		fprintf(stderr,
			"WLR_DRM_FORCE_LIBLIFTOFF set, forcing libliftoff interface");
		if (drmSetClientCap(drm->fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0) {
			fprintf(stderr, "drmSetClientCap(ATOMIC) failed");
			return false;
		}
		drm->iface = &liftoff_iface;
#else
		fprintf(stderr, "libliftoff interface not available");
		return false;
#endif
	} else if (wyo_env_parse_bool_common("WLR_DRM_NO_ATOMIC")) {
		fprintf(stderr,
			"WLR_DRM_NO_ATOMIC set, forcing legacy DRM interface");
		drm->iface = &legacy_iface;
	} else if (drmSetClientCap(drm->fd, DRM_CLIENT_CAP_ATOMIC, 1)) {
		fprintf(stderr,
			"Atomic modesetting unsupported, using legacy DRM interface");
		drm->iface = &legacy_iface;
	} else {
		fprintf(stderr, "Using atomic DRM interface");
		drm->iface = &atomic_iface;
	}
#ifdef DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT
	if (drm->iface == &atomic_iface && drmSetClientCap(drm->fd, DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT, 1) == 0) {
		fprintf(stderr, "DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT supported");
	}
#endif

	if (drm->iface == &legacy_iface) {
		drm->supports_tearing_page_flips = drmGetCap(drm->fd, DRM_CAP_ASYNC_PAGE_FLIP, &cap) == 0 && cap == 1;
	} else {
		drm->supports_tearing_page_flips = drmGetCap(drm->fd, DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP, &cap) == 0 && cap == 1;
		drm->backend.features.timeline = drmGetCap(drm->fd, DRM_CAP_SYNCOBJ_TIMELINE, &cap) == 0 && cap == 1;
	}

	if (wyo_env_parse_bool_common("WLR_DRM_NO_MODIFIERS")) {
		fprintf(stderr, "WLR_DRM_NO_MODIFIERS set, disabling modifiers");
	} else {
		int ret = drmGetCap(drm->fd, DRM_CAP_ADDFB2_MODIFIERS, &cap);
		drm->addfb2_modifiers = ret == 0 && cap == 1;
		fprintf(stderr, "ADDFB2 modifiers %s",
			drm->addfb2_modifiers ? "supported" : "unsupported");
	}

	return true;
}

static bool init_plane_cursor_sizes_drm(struct wlr_drm_plane *plane,
		const struct drm_plane_size_hint *hints, size_t hints_len) {
	assert(hints_len > 0);
	plane->cursor_sizes = calloc(hints_len, sizeof(plane->cursor_sizes[0]));
	if (plane->cursor_sizes == NULL) {
		return false;
	}
	plane->cursor_sizes_len = hints_len;

	for (size_t i = 0; i < hints_len; i++) {
		const struct drm_plane_size_hint hint = hints[i];
		plane->cursor_sizes[i] = (struct wyo_output_cursor_size){
			.width = hint.width,
			.height = hint.height,
		};
	}

	return true;
}

static bool init_plane_drm(struct wlr_drm_backend *drm,
		struct wlr_drm_plane *p, const drmModePlane *drm_plane) {
	uint32_t id = drm_plane->plane_id;

	struct wlr_drm_plane_props props = {0};
	if (!get_drm_plane_props(drm->fd, id, &props)) {
		return false;
	}

	uint64_t type;
	if (!get_drm_prop(drm->fd, id, props.type, &type)) {
		return false;
	}

	p->type = type;
	p->id = id;
	p->props = props;
	p->initial_crtc_id = drm_plane->crtc_id;

	for (size_t i = 0; i < drm_plane->count_formats; ++i) {
		// Force a LINEAR layout for the cursor if the driver doesn't support
		// modifiers
		wyo_drm_format_set_add(&p->formats, drm_plane->formats[i],
			DRM_FORMAT_MOD_LINEAR);
		if (type != DRM_PLANE_TYPE_CURSOR) {
			wyo_drm_format_set_add(&p->formats, drm_plane->formats[i],
				DRM_FORMAT_MOD_INVALID);
		}
	}

	if (p->props.in_formats && drm->addfb2_modifiers) {
		uint64_t blob_id;
		if (!get_drm_prop(drm->fd, p->id, p->props.in_formats, &blob_id)) {
			fprintf(stderr, "Failed to read IN_FORMATS property");
			return false;
		}

		drmModePropertyBlobRes *blob = drmModeGetPropertyBlob(drm->fd, blob_id);
		if (!blob) {
			fprintf(stderr, "Failed to read IN_FORMATS blob");
			return false;
		}

		drmModeFormatModifierIterator iter = {0};
		while (drmModeFormatModifierBlobIterNext(blob, &iter)) {
			wyo_drm_format_set_add(&p->formats, iter.fmt, iter.mod);
		}

		drmModeFreePropertyBlob(blob);
	}

	uint64_t size_hints_blob_id = 0;
	if (p->props.size_hints) {
		if (!get_drm_prop(drm->fd, p->id, p->props.size_hints, &size_hints_blob_id)) {
			fprintf(stderr, "Failed to read SIZE_HINTS property");
			return false;
		}
	}
	if (size_hints_blob_id != 0) {
		drmModePropertyBlobRes *blob = drmModeGetPropertyBlob(drm->fd, size_hints_blob_id);
		if (!blob) {
			fprintf(stderr, "Failed to read SIZE_HINTS blob");
			return false;
		}

		const struct drm_plane_size_hint *size_hints = blob->data;
		size_t size_hints_len = blob->length / sizeof(size_hints[0]);
		if (!init_plane_cursor_sizes_drm(p, size_hints, size_hints_len)) {
			return false;
		}

		drmModeFreePropertyBlob(blob);
	} else {
		const struct drm_plane_size_hint size_hint = {
			.width = drm->cursor_width,
			.height = drm->cursor_height,
		};
		if (!init_plane_cursor_sizes_drm(p, &size_hint, 1)) {
			return false;
		}
	}

	assert(drm->num_crtcs <= 32);
	for (size_t j = 0; j < drm->num_crtcs; j++) {
		uint32_t crtc_bit = 1 << j;
		if ((drm_plane->possible_crtcs & crtc_bit) == 0) {
			continue;
		}

		struct wlr_drm_crtc *crtc = &drm->crtcs[j];
		if (type == DRM_PLANE_TYPE_PRIMARY && !crtc->primary) {
			crtc->primary = p;
			break;
		}
		if (type == DRM_PLANE_TYPE_CURSOR && !crtc->cursor) {
			crtc->cursor = p;
			break;
		}
	}

	return true;
}

static bool init_planes_drm(struct wlr_drm_backend *drm) {
	drmModePlaneRes *plane_res = drmModeGetPlaneResources(drm->fd);
	if (!plane_res) {
		fprintf(stderr, "Failed to get DRM plane resources");
		return false;
	}

	fprintf(stderr, "Found %"PRIu32" DRM planes", plane_res->count_planes);

	drm->num_planes = plane_res->count_planes;
	drm->planes = calloc(drm->num_planes, sizeof(*drm->planes));
	if (drm->planes == NULL) {
		fprintf(stderr, "Allocation failed");
		goto error;
	}

	for (uint32_t i = 0; i < plane_res->count_planes; ++i) {
		uint32_t id = plane_res->planes[i];

		drmModePlane *drm_plane = drmModeGetPlane(drm->fd, id);
		if (!drm_plane) {
			fprintf(stderr, "Failed to get DRM plane");
			goto error;
		}

		struct wlr_drm_plane *plane = &drm->planes[i];
		if (!init_plane_drm(drm, plane, drm_plane)) {
			goto error;
		}

		drmModeFreePlane(drm_plane);
	}

	drmModeFreePlaneResources(plane_res);
	return true;

error:
	free(drm->planes);
	drmModeFreePlaneResources(plane_res);
	return false;
}

bool init_drm_resources(struct wlr_drm_backend *drm) {
	drmModeRes *res = drmModeGetResources(drm->fd);
	if (!res) {
		fprintf(stderr, "Failed to get DRM resources");
		return false;
	}

	fprintf(stderr, "Found %d DRM CRTCs", res->count_crtcs);

	drm->num_crtcs = res->count_crtcs;
	if (drm->num_crtcs == 0) {
		drmModeFreeResources(res);
		return true;
	}

	drm->crtcs = calloc(drm->num_crtcs, sizeof(drm->crtcs[0]));
	if (!drm->crtcs) {
		fprintf(stderr, "Allocation failed");
		goto error_res;
	}

	for (size_t i = 0; i < drm->num_crtcs; ++i) {
		struct wlr_drm_crtc *crtc = &drm->crtcs[i];
		crtc->id = res->crtcs[i];

		drmModeCrtc *drm_crtc = drmModeGetCrtc(drm->fd, crtc->id);
		if (drm_crtc == NULL) {
			fprintf(stderr, "drmModeGetCrtc failed");
			goto error_res;
		}
		crtc->legacy_gamma_size = drm_crtc->gamma_size;
		drmModeFreeCrtc(drm_crtc);

		if (!get_drm_crtc_props(drm->fd, crtc->id, &crtc->props)) {
			goto error_crtcs;
		}

		wl_list_init(&crtc->layers);
	}

	if (!init_planes_drm(drm)) {
		goto error_crtcs;
	}

	if (drm->iface->init != NULL && !drm->iface->init(drm)) {
		goto error_crtcs;
	}

	drmModeFreeResources(res);

	return true;

error_crtcs:
	free(drm->crtcs);
error_res:
	drmModeFreeResources(res);
	return false;
}

static void drm_plane_finish_surface_drm(struct wlr_drm_plane *plane) {
	if (!plane) {
		return;
	}

	drm_fb_clear(&plane->queued_fb);
	if (plane->queued_release_timeline != NULL) {
		wyo_drm_syncobj_timeline_signal(plane->queued_release_timeline, plane->queued_release_point);
		wyo_drm_syncobj_timeline_unref(plane->queued_release_timeline);
		plane->queued_release_timeline = NULL;
	}
	drm_fb_clear(&plane->current_fb);
	if (plane->current_release_timeline != NULL) {
		wyo_drm_syncobj_timeline_signal(plane->current_release_timeline, plane->current_release_point);
		wyo_drm_syncobj_timeline_unref(plane->current_release_timeline);
		plane->current_release_timeline = NULL;
	}

	finish_drm_surface(&plane->mgpu_surf);
}

void finish_drm_resources(struct wlr_drm_backend *drm) {
	if (!drm) {
		return;
	}

	if (drm->iface->finish != NULL) {
		drm->iface->finish(drm);
	}

	for (size_t i = 0; i < drm->num_crtcs; ++i) {
		struct wlr_drm_crtc *crtc = &drm->crtcs[i];

		if (crtc->mode_id && crtc->own_mode_id) {
			drmModeDestroyPropertyBlob(drm->fd, crtc->mode_id);
		}
		if (crtc->gamma_lut) {
			drmModeDestroyPropertyBlob(drm->fd, crtc->gamma_lut);
		}
	}

	free(drm->crtcs);

	for (size_t i = 0; i < drm->num_planes; ++i) {
		struct wlr_drm_plane *plane = &drm->planes[i];
		drm_plane_finish_surface_drm(plane);
		wyo_drm_format_set_finish(&plane->formats);
		free(plane->cursor_sizes);
	}

	free(drm->planes);
}

static struct wlr_drm_connector *get_drm_connector_from_output_drm(
		struct wyo_output *wlr_output) {
	assert(wyo_output_is_drm(wlr_output));
	struct wlr_drm_connector *conn = wl_container_of(wlr_output, conn, output);
	return conn;
}

static void layer_handle_addon_destroy_drm(struct wlr_addon *addon) {
	struct wlr_drm_layer *layer = wl_container_of(addon, layer, addon);
	wyo_addon_finish(&layer->addon);
	wl_list_remove(&layer->link);
#if HAVE_LIBLIFTOFF
	liftoff_layer_destroy(layer->liftoff);
#endif
	drm_fb_clear(&layer->pending_fb);
	drm_fb_clear(&layer->queued_fb);
	drm_fb_clear(&layer->current_fb);
	free(layer->candidate_planes);
	free(layer);
}

const struct wlr_addon_interface layer_impl = {
	.name = "wlr_drm_layer",
	.destroy = layer_handle_addon_destroy_drm,
};

struct wlr_drm_layer *get_drm_layer(struct wlr_drm_backend *drm,
		struct wyo_output_layer *wlr_layer) {
	struct wlr_addon *addon =
		wyo_addon_find(&wlr_layer->addons, drm, &layer_impl);
	assert(addon != NULL);
	struct wlr_drm_layer *layer = wl_container_of(addon, layer, addon);
	return layer;
}

static struct wlr_drm_layer *get_or_create_layer_drm(struct wlr_drm_backend *drm,
		struct wlr_drm_crtc *crtc, struct wyo_output_layer *wlr_layer) {
	struct wlr_drm_layer *layer;
	struct wlr_addon *addon =
		wyo_addon_find(&wlr_layer->addons, drm, &layer_impl);
	if (addon != NULL) {
		layer = wl_container_of(addon, layer, addon);
		return layer;
	}

	layer = calloc(1, sizeof(*layer));
	if (layer == NULL) {
		return NULL;
	}

	layer->wlr = wlr_layer;

#if HAVE_LIBLIFTOFF
	layer->liftoff = liftoff_layer_create(crtc->liftoff);
	if (layer->liftoff == NULL) {
		free(layer);
		return NULL;
	}
#else
	abort(); // unreachable
#endif

	layer->candidate_planes = calloc(drm->num_planes, sizeof(layer->candidate_planes[0]));
	if (layer->candidate_planes == NULL) {
#if HAVE_LIBLIFTOFF
		liftoff_layer_destroy(layer->liftoff);
#endif
		free(layer);
		return NULL;
	}

	wyo_addon_init(&layer->addon, &wlr_layer->addons, drm, &layer_impl);
	wl_list_insert(&crtc->layers, &layer->link);

	return layer;
}

void drm_page_flip_destroy(struct wlr_drm_page_flip *page_flip) {
	if (!page_flip) {
		return;
	}

	wl_list_remove(&page_flip->link);
	free(page_flip->connectors);
	free(page_flip);
}

static struct wlr_drm_page_flip *drm_page_flip_create_drm(struct wlr_drm_backend *drm,
		const struct wlr_drm_device_state *state) {
	struct wlr_drm_page_flip *page_flip = calloc(1, sizeof(*page_flip));
	if (page_flip == NULL) {
		return NULL;
	}
	page_flip->connectors_len = state->connectors_len;
	page_flip->connectors =
		calloc(page_flip->connectors_len, sizeof(page_flip->connectors[0]));
	if (page_flip->connectors == NULL) {
		free(page_flip);
		return NULL;
	}
	for (size_t i = 0; i < state->connectors_len; i++) {
		struct wlr_drm_connector *conn = state->connectors[i].connector;
		page_flip->connectors[i] = (struct wlr_drm_page_flip_connector){
			.connector = conn,
			.crtc_id = conn->crtc->id,
		};
	}
	wl_list_insert(&drm->page_flips, &page_flip->link);
	return page_flip;
}

static struct wlr_drm_connector *drm_page_flip_pop_drm(
		struct wlr_drm_page_flip *page_flip, uint32_t crtc_id) {
	bool found = false;
	size_t i;
	for (i = 0; i < page_flip->connectors_len; i++) {
		if (page_flip->connectors[i].crtc_id == crtc_id) {
			found = true;
			break;
		}
	}
	if (!found) {
		return NULL;
	}

	struct wlr_drm_connector *conn = page_flip->connectors[i].connector;
	if (i != page_flip->connectors_len - 1) {
		page_flip->connectors[i] = page_flip->connectors[page_flip->connectors_len - 1];
	}
	page_flip->connectors_len--;
	return conn;
}

static void drm_connector_set_pending_page_flip_drm(struct wlr_drm_connector *conn,
		struct wlr_drm_page_flip *page_flip) {
	if (conn->pending_page_flip != NULL) {
		struct wlr_drm_page_flip *page_flip = conn->pending_page_flip;
		for (size_t i = 0; i < page_flip->connectors_len; i++) {
			if (page_flip->connectors[i].connector == conn) {
				page_flip->connectors[i].connector = NULL;
			}
		}
	}
	conn->pending_page_flip = page_flip;
}

static void drm_connector_apply_commit_drm(const struct wlr_drm_connector_state *state,
		struct wlr_drm_page_flip *page_flip) {
	struct wlr_drm_connector *conn = state->connector;
	struct wlr_drm_crtc *crtc = conn->crtc;

	drm_fb_copy(&crtc->primary->queued_fb, state->primary_fb);
	if (crtc->primary->queued_release_timeline != NULL) {
		wyo_drm_syncobj_timeline_signal(crtc->primary->queued_release_timeline, crtc->primary->queued_release_point);
		wyo_drm_syncobj_timeline_unref(crtc->primary->queued_release_timeline);
	}
	if (state->base->signal_timeline != NULL) {
		crtc->primary->queued_release_timeline = wyo_drm_syncobj_timeline_ref(state->base->signal_timeline);
		crtc->primary->queued_release_point = state->base->signal_point;
	} else {
		crtc->primary->queued_release_timeline = NULL;
		crtc->primary->queued_release_point = 0;
	}

	crtc->primary->viewport = state->primary_viewport;
	if (crtc->cursor != NULL) {
		drm_fb_copy(&crtc->cursor->queued_fb, state->cursor_fb);
	}
	drm_fb_clear(&conn->cursor_pending_fb);

	struct wlr_drm_layer *layer;
	wl_list_for_each(layer, &crtc->layers, link) {
		drm_fb_move(&layer->queued_fb, &layer->pending_fb);
	}

	drm_connector_set_pending_page_flip_drm(conn, page_flip);

	if (state->base->committed & WYO_OUTPUT_STATE_MODE) {
		conn->refresh = calculate_refresh_rate(&state->mode);
	}

	if (!state->active) {
		drm_plane_finish_surface_drm(crtc->primary);
		drm_plane_finish_surface_drm(crtc->cursor);
		drm_fb_clear(&conn->cursor_pending_fb);

		conn->cursor_enabled = false;
		conn->crtc = NULL;

		// Legacy uAPI doesn't support requesting page-flip events when
		// turning off a CRTC
		if (page_flip != NULL && conn->backend->iface == &legacy_iface) {
			drm_page_flip_pop_drm(page_flip, crtc->id);
			conn->pending_page_flip = NULL;
			if (page_flip->connectors_len == 0) {
				drm_page_flip_destroy(page_flip);
			}
		}
	}
}

static void drm_connector_rollback_commit_drm(const struct wlr_drm_connector_state *state) {
	struct wlr_drm_crtc *crtc = state->connector->crtc;

	// The set_cursor() hook is a bit special: it's not really synchronized
	// to commit() or test(). Once set_cursor() returns true, the new
	// cursor is effectively committed. So don't roll it back here, or we
	// risk ending up in a state where we don't have a cursor FB but
	// wlr_drm_connector.cursor_enabled is true.
	// TODO: fix our output interface to avoid this issue.

	struct wlr_drm_layer *layer;
	wl_list_for_each(layer, &crtc->layers, link) {
		drm_fb_clear(&layer->pending_fb);
	}
}

static bool drm_commit_drm(struct wlr_drm_backend *drm,
		const struct wlr_drm_device_state *state,
		uint32_t flags, bool test_only) {
	// Disallow atomic-only flags
	assert((flags & ~DRM_MODE_PAGE_FLIP_FLAGS) == 0);

	struct wlr_drm_page_flip *page_flip = NULL;
	if (flags & DRM_MODE_PAGE_FLIP_EVENT) {
		page_flip = drm_page_flip_create_drm(drm, state);
		if (page_flip == NULL) {
			return false;
		}
		page_flip->async = (flags & DRM_MODE_PAGE_FLIP_ASYNC);
	}

	bool ok = drm->iface->commit(drm, state, page_flip, flags, test_only);
	if (ok && !test_only) {
		for (size_t i = 0; i < state->connectors_len; i++) {
			drm_connector_apply_commit_drm(&state->connectors[i], page_flip);
		}
	} else {
		for (size_t i = 0; i < state->connectors_len; i++) {
			drm_connector_rollback_commit_drm(&state->connectors[i]);
		}
		drm_page_flip_destroy(page_flip);
	}
	return ok;
}

static void drm_connector_state_init_drm(struct wlr_drm_connector_state *state,
		struct wlr_drm_connector *conn,
		const struct wyo_output_state *base) {
	*state = (struct wlr_drm_connector_state){
		.connector = conn,
		.base = base,
		.active = output_pending_enabled(&conn->output, base),
		.primary_in_fence_fd = -1,
	};

	struct wyo_output_mode *mode = conn->output.current_mode;
	int32_t width = conn->output.width;
	int32_t height = conn->output.height;
	int32_t refresh = conn->output.refresh;

	if (base->committed & WYO_OUTPUT_STATE_MODE) {
		switch (base->mode_type) {
		case WYO_OUTPUT_STATE_MODE_FIXED:
			mode = base->mode;
			break;
		case WYO_OUTPUT_STATE_MODE_CUSTOM:
			mode = NULL;
			width = base->custom_mode.width;
			height = base->custom_mode.height;
			refresh = base->custom_mode.refresh;
			break;
		}
	}

	if (mode) {
		struct wlr_drm_mode *drm_mode = wl_container_of(mode, drm_mode, wlr_mode);
		state->mode = drm_mode->drm_mode;
	} else {
		generate_cvt_mode(&state->mode, width, height, (float)refresh / 1000);
		state->mode.type = DRM_MODE_TYPE_USERDEF;
	}

	if (output_pending_enabled(&conn->output, base)) {
		// The CRTC must be set up before this function is called
		assert(conn->crtc != NULL);

		struct wlr_drm_plane *primary = conn->crtc->primary;
		if (primary->queued_fb != NULL) {
			state->primary_fb = drm_fb_lock(primary->queued_fb);
			state->primary_viewport = primary->viewport;
		} else if (primary->current_fb != NULL) {
			state->primary_fb = drm_fb_lock(primary->current_fb);
			state->primary_viewport = primary->viewport;
		}

		if (conn->cursor_enabled) {
			struct wlr_drm_plane *cursor = conn->crtc->cursor;
			assert(cursor != NULL);
			if (conn->cursor_pending_fb != NULL) {
				state->cursor_fb = drm_fb_lock(conn->cursor_pending_fb);
			} else if (cursor->queued_fb != NULL) {
				state->cursor_fb = drm_fb_lock(cursor->queued_fb);
			} else if (cursor->current_fb != NULL) {
				state->cursor_fb = drm_fb_lock(cursor->current_fb);
			}
		}
	}
}

static void drm_connector_state_finish_drm(struct wlr_drm_connector_state *state) {
	drm_fb_clear(&state->primary_fb);
	drm_fb_clear(&state->cursor_fb);
	wyo_drm_syncobj_timeline_unref(state->wait_timeline);
}

static bool drm_connector_state_update_primary_fb_drm(struct wlr_drm_connector *conn,
		struct wlr_drm_connector_state *state) {
	struct wlr_drm_backend *drm = conn->backend;

	assert(state->base->committed & WYO_OUTPUT_STATE_BUFFER);

	struct wlr_drm_crtc *crtc = conn->crtc;
	assert(crtc != NULL);

	struct wlr_drm_plane *plane = crtc->primary;
	struct wlr_buffer *source_buf = state->base->buffer;

	struct wlr_drm_syncobj_timeline *wait_timeline = NULL;
	uint64_t wait_point = 0;
	if (state->base->committed & WYO_OUTPUT_STATE_WAIT_TIMELINE) {
		wait_timeline = state->base->wait_timeline;
		wait_point = state->base->wait_point;
	}
	assert(state->wait_timeline == NULL);

	struct wlr_buffer *local_buf;
	if (drm->mgpu_renderer.wlr_rend) {
		struct wlr_drm_format format = {0};
		if (!drm_plane_pick_render_format(plane, &format, &drm->mgpu_renderer)) {
			fprintf(stderr, "Failed to pick primary plane format");
			return false;
		}

		// TODO: fallback to modifier-less buffer allocation
		bool ok = init_drm_surface(&plane->mgpu_surf, &drm->mgpu_renderer,
			source_buf->width, source_buf->height, &format);
		wyo_drm_format_finish(&format);
		if (!ok) {
			return false;
		}

		local_buf = drm_surface_blit(&plane->mgpu_surf, source_buf,
			wait_timeline, wait_point);
		if (local_buf == NULL) {
			return false;
		}

		if (plane->mgpu_surf.timeline != NULL) {
			state->wait_timeline = wyo_drm_syncobj_timeline_ref(plane->mgpu_surf.timeline);
			state->wait_point = plane->mgpu_surf.point;
		}
	} else {
		local_buf = wyo_buffer_lock(source_buf);

		if (wait_timeline != NULL) {
			state->wait_timeline = wyo_drm_syncobj_timeline_ref(wait_timeline);
			state->wait_point = wait_point;
		}
	}

	bool ok = drm_fb_import(&state->primary_fb, drm, local_buf,
		&plane->formats);
	wyo_buffer_unlock(local_buf);
	if (!ok) {
		wlr_drm_conn_log(conn, WLR_DEBUG,
			"Failed to import buffer for scan-out");
		return false;
	}

	output_state_get_buffer_src_box(state->base, &state->primary_viewport.src_box);
	output_state_get_buffer_dst_box(state->base, &state->primary_viewport.dst_box);

	return true;
}

static bool drm_connector_set_pending_layer_fbs_drm(struct wlr_drm_connector *conn,
		const struct wyo_output_state *state) {
	struct wlr_drm_backend *drm = conn->backend;

	struct wlr_drm_crtc *crtc = conn->crtc;
	if (!crtc || drm->mgpu_renderer.wlr_rend) {
		return false;
	}

	if (!crtc->liftoff) {
		return true; // libliftoff is disabled
	}

	assert(state->committed & WYO_OUTPUT_STATE_LAYERS);

	for (size_t i = 0; i < state->layers_len; i++) {
		struct wyo_output_layer_state *layer_state = &state->layers[i];
		struct wlr_drm_layer *layer =
			get_or_create_layer_drm(drm, crtc, layer_state->layer);
		if (!layer) {
			return false;
		}

		if (layer_state->buffer != NULL) {
			drm_fb_import(&layer->pending_fb, drm, layer_state->buffer, NULL);
		} else {
			drm_fb_clear(&layer->pending_fb);
		}
	}

	return true;
}

static bool drm_connector_alloc_crtc_drm(struct wlr_drm_connector *conn);

static bool drm_connector_prepare_drm(struct wlr_drm_connector_state *conn_state, bool test_only) {
	const struct wyo_output_state *state = conn_state->base;
	struct wlr_drm_connector *conn = conn_state->connector;
	struct wyo_output *output = &conn->output;

	uint32_t unsupported = state->committed & ~SUPPORTED_OUTPUT_STATE_drm;
	if (unsupported != 0) {
		fprintf(stderr, "Unsupported output state fields: 0x%"PRIx32,
			unsupported);
		return false;
	}

	if ((state->committed & WYO_OUTPUT_STATE_ENABLED) && state->enabled &&
			output->width == 0 && output->height == 0 &&
			!(state->committed & WYO_OUTPUT_STATE_MODE)) {
		wlr_drm_conn_log(conn, WLR_DEBUG,
			"Can't enable an output without a mode");
		return false;
	}

	if ((state->committed & WYO_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED) &&
			state->adaptive_sync_enabled &&
			!output->adaptive_sync_supported) {
		wlr_drm_conn_log(conn, WLR_DEBUG,
				"Can't enable adaptive sync: connector doesn't support VRR");
		return false;
	}

	if ((state->committed & WYO_OUTPUT_STATE_BUFFER) && conn->backend->mgpu_renderer.wlr_rend) {
		struct wlr_dmabuf_attributes dmabuf;
		if (!wyo_buffer_get_dmabuf(state->buffer, &dmabuf)) {
			wlr_drm_conn_log(conn, WLR_DEBUG, "Buffer is not a DMA-BUF");
			return false;
		}

		if (!wyo_drm_format_set_has(&conn->backend->mgpu_formats, dmabuf.format, dmabuf.modifier)) {
			wlr_drm_conn_log(conn, WLR_DEBUG,
				"Buffer format 0x%"PRIX32" with modifier 0x%"PRIX64" cannot be "
				"imported into multi-GPU renderer",
				dmabuf.format, dmabuf.modifier);
			return false;
		}
	}

	if ((state->committed & WYO_OUTPUT_STATE_COLOR_TRANSFORM) && state->color_transform != NULL &&
			state->color_transform->type != COLOR_TRANSFORM_LUT_3X1D) {
		wlr_drm_conn_log(conn, WLR_DEBUG,
			"Only 3x1D LUT color transforms are supported");
		return false;
	}

	if ((state->committed & WYO_OUTPUT_STATE_IMAGE_DESCRIPTION) &&
			conn->backend->iface != &atomic_iface) {
		fprintf(stderr, "Image descriptions are only supported by the atomic interface");
		return false;
	}

	if (test_only && conn->backend->mgpu_renderer.wlr_rend) {
		// If we're running as a secondary GPU, we can't perform an atomic
		// commit without blitting a buffer.
		return true;
	}

	if (state->committed & WYO_OUTPUT_STATE_BUFFER) {
		if (!drm_connector_state_update_primary_fb_drm(conn, conn_state)) {
			return false;
		}

		if (conn_state->base->tearing_page_flip && !conn->backend->supports_tearing_page_flips) {
			fprintf(stderr, "Attempted to submit a tearing page flip to an unsupported backend!");
			return false;
		}
	}
	if (state->committed & WYO_OUTPUT_STATE_LAYERS) {
		if (!drm_connector_set_pending_layer_fbs_drm(conn, conn_state->base)) {
			return false;
		}
	}

	if (conn_state->active && !conn_state->primary_fb) {
		wlr_drm_conn_log(conn, WLR_DEBUG,
			"No primary frame buffer available for this connector");
		return false;
	}

	return true;
}

static bool drm_connector_commit_state_drm(struct wlr_drm_connector *conn,
		const struct wyo_output_state *state, bool test_only) {
	struct wlr_drm_backend *drm = conn->backend;

	if (!drm->session->active) {
		return false;
	}

	if (test_only && (state->committed & COMMIT_OUTPUT_STATE_drm) == 0) {
		// This commit doesn't change the KMS state
		return true;
	}

	if (output_pending_enabled(&conn->output, state) && !drm_connector_alloc_crtc_drm(conn)) {
		wlr_drm_conn_log(conn, WLR_DEBUG,
			"No CRTC available for this connector");
		return false;
	}

	bool ok = false;
	struct wlr_drm_connector_state pending = {0};
	drm_connector_state_init_drm(&pending, conn, state);
	struct wlr_drm_device_state pending_dev = {
		.modeset = state->allow_reconfiguration,
		// The wlr_output API requires non-modeset commits with a new buffer to
		// wait for the frame event. However compositors often perform
		// non-modesets commits without a new buffer without waiting for the
		// frame event. In that case we need to make the KMS commit blocking,
		// otherwise the kernel will error out with EBUSY.
		.nonblock = !state->allow_reconfiguration &&
			(state->committed & WYO_OUTPUT_STATE_BUFFER),
		.connectors = &pending,
		.connectors_len = 1,
	};

	if (!drm_connector_prepare_drm(&pending, test_only)) {
		goto out;
	}

	if (test_only && conn->backend->mgpu_renderer.wlr_rend) {
		// If we're running as a secondary GPU, we can't perform an atomic
		// commit without blitting a buffer.
		ok = true;
		goto out;
	}

	if (!pending.active && conn->crtc == NULL) {
		// Disabling an already-disabled connector
		ok = true;
		goto out;
	}

	if (!test_only && pending_dev.modeset) {
		if (pending.active) {
			wlr_drm_conn_log(conn, WLR_INFO, "Modesetting with %dx%d @ %.3f Hz",
				pending.mode.hdisplay, pending.mode.vdisplay,
				(float)calculate_refresh_rate(&pending.mode) / 1000);
		} else {
			wlr_drm_conn_log(conn, WLR_INFO, "Turning off");
		}
	}

	// wlr_drm_interface.crtc_commit will perform either a non-blocking
	// page-flip, either a blocking modeset. When performing a blocking modeset
	// we'll wait for all queued page-flips to complete, so we don't need this
	// safeguard.
	if (!test_only && pending_dev.nonblock && conn->pending_page_flip != NULL) {
		wlr_drm_conn_log(conn, WLR_ERROR, "Failed to page-flip output: "
			"a page-flip is already pending");
		goto out;
	}

	uint32_t flags = 0;
	if (!test_only && pending.active) {
		flags |= DRM_MODE_PAGE_FLIP_EVENT;
	}
	if (pending.base->tearing_page_flip) {
		flags |= DRM_MODE_PAGE_FLIP_ASYNC;
	}

	ok = drm_commit_drm(drm, &pending_dev, flags, test_only);

out:
	drm_connector_state_finish_drm(&pending);
	return ok;
}

static bool drm_connector_test_drm(struct wyo_output *output,
		const struct wyo_output_state *state) {
	struct wlr_drm_connector *conn = get_drm_connector_from_output_drm(output);
	return drm_connector_commit_state_drm(conn, state, true);
}

static bool drm_connector_commit_drm(struct wyo_output *output,
		const struct wyo_output_state *state) {
	struct wlr_drm_connector *conn = get_drm_connector_from_output_drm(output);
	return drm_connector_commit_state_drm(conn, state, false);
}

size_t drm_crtc_get_gamma_lut_size(struct wlr_drm_backend *drm,
		struct wlr_drm_crtc *crtc) {
	if (crtc->props.gamma_lut_size == 0 || drm->iface == &legacy_iface) {
		return (size_t)crtc->legacy_gamma_size;
	}

	uint64_t gamma_lut_size;
	if (!get_drm_prop(drm->fd, crtc->id, crtc->props.gamma_lut_size,
			&gamma_lut_size)) {
		fprintf(stderr, "Unable to get gamma lut size");
		return 0;
	}

	return gamma_lut_size;
}

static size_t drm_connector_get_gamma_size_drm(struct wyo_output *output) {
	struct wlr_drm_connector *conn = get_drm_connector_from_output_drm(output);
	struct wlr_drm_backend *drm = conn->backend;
	struct wlr_drm_crtc *crtc = conn->crtc;

	if (crtc == NULL) {
		return 0;
	}

	return drm_crtc_get_gamma_lut_size(drm, crtc);
}

static void realloc_crtcs_drm(struct wlr_drm_backend *drm,
	struct wlr_drm_connector *want_conn);

static bool drm_connector_alloc_crtc_drm(struct wlr_drm_connector *conn) {
	if (conn->crtc == NULL) {
		realloc_crtcs_drm(conn->backend, conn);
	}
	bool ok = conn->crtc != NULL;
	if (!ok) {
		wlr_drm_conn_log(conn, WLR_DEBUG, "Failed to find free CRTC");
	}
	return ok;
}

static struct wlr_drm_mode *drm_mode_create_drm(const drmModeModeInfo *modeinfo) {
	struct wlr_drm_mode *mode = calloc(1, sizeof(*mode));
	if (!mode) {
		return NULL;
	}

	mode->drm_mode = *modeinfo;
	mode->wlr_mode.width = mode->drm_mode.hdisplay;
	mode->wlr_mode.height = mode->drm_mode.vdisplay;
	mode->wlr_mode.refresh = calculate_refresh_rate(modeinfo);
	mode->wlr_mode.picture_aspect_ratio = (enum wyo_output_mode_aspect_ratio)get_picture_aspect_ratio(modeinfo);
	if (modeinfo->type & DRM_MODE_TYPE_PREFERRED) {
		mode->wlr_mode.preferred = true;
	}

	return mode;
}

struct wyo_output_mode *wyo_drm_connector_add_mode(struct wyo_output *output,
		const drmModeModeInfo *modeinfo) {
	struct wlr_drm_connector *conn = get_drm_connector_from_output_drm(output);

	if (modeinfo->type != DRM_MODE_TYPE_USERDEF) {
		return NULL;
	}

	struct wyo_output_mode *wlr_mode;
	wl_list_for_each(wlr_mode, &conn->output.modes, link) {
		struct wlr_drm_mode *mode = wl_container_of(wlr_mode, mode, wlr_mode);
		if (memcmp(&mode->drm_mode, modeinfo, sizeof(*modeinfo)) == 0) {
			return wlr_mode;
		}
	}

	struct wlr_drm_mode *mode = drm_mode_create_drm(modeinfo);
	if (!mode) {
		return NULL;
	}

	wl_list_insert(&conn->output.modes, &mode->wlr_mode.link);

	wlr_drm_conn_log(conn, WLR_INFO, "Registered custom mode "
			"%"PRId32"x%"PRId32"@%"PRId32,
			mode->wlr_mode.width, mode->wlr_mode.height,
			mode->wlr_mode.refresh);

	return &mode->wlr_mode;
}

const drmModeModeInfo *wyo_drm_mode_get_info(struct wyo_output_mode *wlr_mode) {
	const struct wlr_drm_mode *mode = wl_container_of(wlr_mode, mode, wlr_mode);
	return &mode->drm_mode;
}

static bool drm_connector_set_cursor_drm(struct wyo_output *output,
		struct wlr_buffer *buffer, int hotspot_x, int hotspot_y) {
	struct wlr_drm_connector *conn = get_drm_connector_from_output_drm(output);
	struct wlr_drm_backend *drm = conn->backend;
	struct wlr_drm_crtc *crtc = conn->crtc;

	if (!crtc) {
		return false;
	}

	struct wlr_drm_plane *plane = crtc->cursor;
	if (plane == NULL) {
		return false;
	}

	if (conn->cursor_hotspot_x != hotspot_x ||
			conn->cursor_hotspot_y != hotspot_y) {
		// Update cursor hotspot
		conn->cursor_x -= hotspot_x - conn->cursor_hotspot_x;
		conn->cursor_y -= hotspot_y - conn->cursor_hotspot_y;
		conn->cursor_hotspot_x = hotspot_x;
		conn->cursor_hotspot_y = hotspot_y;
	}

	conn->cursor_enabled = false;
	drm_fb_clear(&conn->cursor_pending_fb);
	if (buffer != NULL) {
		bool found = false;
		for (size_t i = 0; i < plane->cursor_sizes_len; i++) {
			struct wyo_output_cursor_size size = plane->cursor_sizes[i];
			if (size.width == buffer->width && size.height == buffer->height) {
				found = true;
				break;
			}
		}
		if (!found) {
			wlr_drm_conn_log(conn, WLR_DEBUG, "Cursor buffer size mismatch");
			return false;
		}

		struct wlr_buffer *local_buf;
		if (drm->mgpu_renderer.wlr_rend) {
			struct wlr_drm_format format = {0};
			if (!drm_plane_pick_render_format(plane, &format, &drm->mgpu_renderer)) {
				fprintf(stderr, "Failed to pick cursor plane format");
				return false;
			}

			bool ok = init_drm_surface(&plane->mgpu_surf, &drm->mgpu_renderer,
				buffer->width, buffer->height, &format);
			wyo_drm_format_finish(&format);
			if (!ok) {
				return false;
			}

			local_buf = drm_surface_blit(&plane->mgpu_surf, buffer, NULL, 0);
			if (local_buf == NULL) {
				return false;
			}
		} else {
			local_buf = wyo_buffer_lock(buffer);
		}

		bool ok = drm_fb_import(&conn->cursor_pending_fb, drm, local_buf,
			&plane->formats);
		wyo_buffer_unlock(local_buf);
		if (!ok) {
			return false;
		}

		conn->cursor_enabled = true;
		conn->cursor_width = buffer->width;
		conn->cursor_height = buffer->height;
	}

	return true;
}

static bool drm_connector_move_cursor_drm(struct wyo_output *output,
		int x, int y) {
	struct wlr_drm_connector *conn = get_drm_connector_from_output_drm(output);
	if (!conn->crtc) {
		return false;
	}
	struct wlr_drm_plane *plane = conn->crtc->cursor;
	if (!plane) {
		return false;
	}

	struct wlr_box box = { .x = x, .y = y };

	int width, height;
	wyo_output_transformed_resolution(output, &width, &height);

	enum wl_output_transform transform =
		wyo_output_transform_invert(output->transform);
	wyo_box_transform(&box, &box, transform, width, height);

	box.x -= conn->cursor_hotspot_x;
	box.y -= conn->cursor_hotspot_y;

	conn->cursor_x = box.x;
	conn->cursor_y = box.y;

	return true;
}

bool drm_connector_is_cursor_visible(struct wlr_drm_connector *conn) {
	return conn->cursor_enabled &&
		conn->cursor_x < conn->output.width &&
		conn->cursor_y < conn->output.height &&
		conn->cursor_x + conn->cursor_width >= 0 &&
		conn->cursor_y + conn->cursor_height >= 0;
}

static void dealloc_crtc_drm(struct wlr_drm_connector *conn);

/**
 * Destroy the compositor-facing part of a connector.
 *
 * The connector isn't destroyed when disconnected. Only the compositor-facing
 * wlr_output interface is cleaned up.
 */
static void drm_connector_destroy_output_drm(struct wyo_output *output) {
	struct wlr_drm_connector *conn = get_drm_connector_from_output_drm(output);

	wyo_output_finish(output);

	dealloc_crtc_drm(conn);

	conn->status = DRM_MODE_DISCONNECTED;
	drm_connector_set_pending_page_flip_drm(conn, NULL);

	struct wlr_drm_mode *mode, *mode_tmp;
	wl_list_for_each_safe(mode, mode_tmp, &conn->output.modes, wlr_mode.link) {
		wl_list_remove(&mode->wlr_mode.link);
		free(mode);
	}

	conn->output = (struct wyo_output){0};
}

static const struct wlr_drm_format_set *drm_connector_get_cursor_formats_drm(
		struct wyo_output *output, uint32_t buffer_caps) {
	if (!(buffer_caps & WLR_BUFFER_CAP_DMABUF)) {
		return NULL;
	}
	struct wlr_drm_connector *conn = get_drm_connector_from_output_drm(output);
	if (!drm_connector_alloc_crtc_drm(conn)) {
		return NULL;
	}
	struct wlr_drm_plane *plane = conn->crtc->cursor;
	if (!plane) {
		return NULL;
	}
	if (conn->backend->mgpu_renderer.wlr_rend) {
		return &conn->backend->mgpu_formats;
	}
	return &plane->formats;
}

static const struct wyo_output_cursor_size *drm_connector_get_cursor_sizes_drm(struct wyo_output *output,
		size_t *len) {
	struct wlr_drm_connector *conn = get_drm_connector_from_output_drm(output);
	if (!drm_connector_alloc_crtc_drm(conn)) {
		return NULL;
	}
	struct wlr_drm_plane *plane = conn->crtc->cursor;
	if (!plane) {
		return NULL;
	}
	*len = plane->cursor_sizes_len;
	return plane->cursor_sizes;
}

static const struct wlr_drm_format_set *drm_connector_get_primary_formats_drm(
		struct wyo_output *output, uint32_t buffer_caps) {
	if (!(buffer_caps & WLR_BUFFER_CAP_DMABUF)) {
		return NULL;
	}
	struct wlr_drm_connector *conn = get_drm_connector_from_output_drm(output);
	if (!drm_connector_alloc_crtc_drm(conn)) {
		return NULL;
	}
	if (conn->backend->mgpu_renderer.wlr_rend) {
		return &conn->backend->mgpu_formats;
	}
	return &conn->crtc->primary->formats;
}

static const struct wyo_output_impl output_impl_drm = {
	.set_cursor = drm_connector_set_cursor_drm,
	.move_cursor = drm_connector_move_cursor_drm,
	.destroy = drm_connector_destroy_output_drm,
	.test = drm_connector_test_drm,
	.commit = drm_connector_commit_drm,
	.get_gamma_size = drm_connector_get_gamma_size_drm,
	.get_cursor_formats = drm_connector_get_cursor_formats_drm,
	.get_cursor_sizes = drm_connector_get_cursor_sizes_drm,
	.get_primary_formats = drm_connector_get_primary_formats_drm,
};

bool wyo_output_is_drm(struct wyo_output *output) {
	return output->impl == &output_impl_drm;
}

uint32_t wyo_drm_connector_get_id(struct wyo_output *output) {
	struct wlr_drm_connector *conn = get_drm_connector_from_output_drm(output);
	return conn->id;
}

enum wl_output_transform wyo_drm_connector_get_panel_orientation(
		struct wyo_output *output) {
	struct wlr_drm_connector *conn = get_drm_connector_from_output_drm(output);
	if (!conn->props.panel_orientation) {
		return WL_OUTPUT_TRANSFORM_NORMAL;
	}

	char *orientation = get_drm_prop_enum(conn->backend->fd, conn->id,
		conn->props.panel_orientation);
	if (orientation == NULL) {
		return WL_OUTPUT_TRANSFORM_NORMAL;
	}

	enum wl_output_transform tr;
	if (strcmp(orientation, "Normal") == 0) {
		tr = WL_OUTPUT_TRANSFORM_NORMAL;
	} else if (strcmp(orientation, "Left Side Up") == 0) {
		tr = WL_OUTPUT_TRANSFORM_90;
	} else if (strcmp(orientation, "Upside Down") == 0) {
		tr = WL_OUTPUT_TRANSFORM_180;
	} else if (strcmp(orientation, "Right Side Up") == 0) {
		tr = WL_OUTPUT_TRANSFORM_270;
	} else {
		wlr_drm_conn_log(conn, WLR_ERROR, "Unknown panel orientation: %s", orientation);
		tr = WL_OUTPUT_TRANSFORM_NORMAL;
	}

	free(orientation);
	return tr;
}

static const int32_t subpixel_map[] = {
	[DRM_MODE_SUBPIXEL_UNKNOWN] = WL_OUTPUT_SUBPIXEL_UNKNOWN,
	[DRM_MODE_SUBPIXEL_HORIZONTAL_RGB] = WL_OUTPUT_SUBPIXEL_HORIZONTAL_RGB,
	[DRM_MODE_SUBPIXEL_HORIZONTAL_BGR] = WL_OUTPUT_SUBPIXEL_HORIZONTAL_BGR,
	[DRM_MODE_SUBPIXEL_VERTICAL_RGB] = WL_OUTPUT_SUBPIXEL_VERTICAL_RGB,
	[DRM_MODE_SUBPIXEL_VERTICAL_BGR] = WL_OUTPUT_SUBPIXEL_VERTICAL_BGR,
	[DRM_MODE_SUBPIXEL_NONE] = WL_OUTPUT_SUBPIXEL_NONE,
};

static void dealloc_crtc_drm(struct wlr_drm_connector *conn) {
	if (conn->crtc == NULL) {
		return;
	}

	wlr_drm_conn_log(conn, WLR_DEBUG, "De-allocating CRTC %" PRIu32,
		conn->crtc->id);

	struct wyo_output_state state;
	wyo_output_state_init(&state);
	wyo_output_state_set_enabled(&state, false);
	if (!drm_connector_commit_state_drm(conn, &state, false)) {
		// On GPU unplug, disabling the CRTC can fail with EPERM
		wlr_drm_conn_log(conn, WLR_ERROR, "Failed to disable CRTC %"PRIu32,
			conn->crtc->id);
	}
	wyo_output_state_finish(&state);
}

static void format_nullable_crtc_drm(char *str, size_t size, struct wlr_drm_crtc *crtc) {
	if (crtc != NULL) {
		snprintf(str, size, "CRTC %"PRIu32, crtc->id);
	} else {
		snprintf(str, size, "no CRTC");
	}
}

static void realloc_crtcs_drm(struct wlr_drm_backend *drm,
		struct wlr_drm_connector *want_conn) {
	assert(drm->num_crtcs > 0);

	size_t num_connectors = wl_list_length(&drm->connectors);
	if (num_connectors == 0) {
		return;
	}

	fprintf(stderr, "Reallocating CRTCs");

	struct wlr_drm_connector *connectors[num_connectors];
	uint32_t connector_constraints[num_connectors];
	uint32_t previous_match[drm->num_crtcs];
	uint32_t new_match[drm->num_crtcs];

	for (size_t i = 0; i < drm->num_crtcs; ++i) {
		previous_match[i] = UNMATCHED;
	}

	size_t i = 0;
	struct wlr_drm_connector *conn;
	wl_list_for_each(conn, &drm->connectors, link) {
		connectors[i] = conn;

		if (conn->crtc) {
			previous_match[conn->crtc - drm->crtcs] = i;
		}

		// Only request a CRTC if the connected is currently enabled or it's the
		// connector the user wants to enable
		bool want_crtc = conn == want_conn || conn->output.enabled;

		if (conn->status == DRM_MODE_CONNECTED && want_crtc) {
			connector_constraints[i] = conn->possible_crtcs;
		} else {
			// Will always fail to match anything
			connector_constraints[i] = 0;
		}

		++i;
	}

	match_connectors_with_crtcs(num_connectors, connector_constraints,
		drm->num_crtcs, previous_match, new_match);

	// Converts our crtc=>connector result into a connector=>crtc one.
	struct wlr_drm_crtc *connector_match[num_connectors];
	for (size_t i = 0 ; i < num_connectors; ++i) {
		connector_match[i] = NULL;
	}
	for (size_t i = 0; i < drm->num_crtcs; ++i) {
		if (new_match[i] != UNMATCHED) {
			connector_match[new_match[i]] = &drm->crtcs[i];
		}
	}

	for (size_t i = 0; i < num_connectors; ++i) {
		struct wlr_drm_connector *conn = connectors[i];
		struct wlr_drm_crtc *new_crtc = connector_match[i];

		char old_crtc_str[16], new_crtc_str[16];
		format_nullable_crtc_drm(old_crtc_str, sizeof(old_crtc_str), conn->crtc);
		format_nullable_crtc_drm(new_crtc_str, sizeof(new_crtc_str), new_crtc);

		char crtc_str[64];
		if (conn->crtc != new_crtc) {
			snprintf(crtc_str, sizeof(crtc_str), "%s → %s", old_crtc_str, new_crtc_str);
		} else {
			snprintf(crtc_str, sizeof(crtc_str), "%s (no change)", new_crtc_str);
		}

		fprintf(stderr, "  Connector %s (%s%s): %s",
			conn->name, drm_connector_status_str(conn->status),
			connector_constraints[i] != 0 ? ", needs CRTC" : "",
			crtc_str);
	}

	// Refuse to remove a CRTC from an enabled connector, and refuse to
	// change the CRTC of an enabled connector.
	for (size_t i = 0; i < num_connectors; ++i) {
		struct wlr_drm_connector *conn = connectors[i];
		if (conn->status != DRM_MODE_CONNECTED || !conn->output.enabled) {
			continue;
		}
		if (connector_match[i] == NULL) {
			fprintf(stderr, "Could not match a CRTC for previously connected output; "
				"keeping old configuration");
			return;
		}
		assert(conn->crtc != NULL);
		if (connector_match[i] != conn->crtc) {
			fprintf(stderr, "Cannot switch CRTC for enabled output; "
				"keeping old configuration");
			return;
		}
	}

	// Apply new configuration
	for (size_t i = 0; i < num_connectors; ++i) {
		struct wlr_drm_connector *conn = connectors[i];

		if (conn->crtc != NULL && connector_match[i]) {
			// We don't need to change anything
			continue;
		}

		dealloc_crtc_drm(conn);
		if (connector_match[i] != NULL) {
			conn->crtc = connector_match[i];
		}
	}
}

static struct wlr_drm_crtc *connector_get_current_crtc_drm(
		struct wlr_drm_connector *wlr_conn, const drmModeConnector *drm_conn) {
	struct wlr_drm_backend *drm = wlr_conn->backend;

	uint32_t crtc_id = 0;
	if (wlr_conn->props.crtc_id != 0) {
		uint64_t value;
		if (!get_drm_prop(drm->fd, wlr_conn->id,
				wlr_conn->props.crtc_id, &value)) {
			wlr_drm_conn_log(wlr_conn, WLR_ERROR,
				"Failed to get CRTC_ID connector property");
			return NULL;
		}
		crtc_id = (uint32_t)value;
	} else if (drm_conn->encoder_id != 0) {
		// Fallback to the legacy API
		drmModeEncoder *enc = drmModeGetEncoder(drm->fd, drm_conn->encoder_id);
		if (enc == NULL) {
			wlr_drm_conn_log(wlr_conn, WLR_ERROR,
				"drmModeGetEncoder() failed");
			return NULL;
		}
		crtc_id = enc->crtc_id;
		drmModeFreeEncoder(enc);
	}
	if (crtc_id == 0) {
		return NULL;
	}

	for (size_t i = 0; i < drm->num_crtcs; ++i) {
		if (drm->crtcs[i].id == crtc_id) {
			return &drm->crtcs[i];
		}
	}

	wlr_drm_conn_log(wlr_conn, WLR_ERROR,
		"Failed to find current CRTC ID %" PRIu32, crtc_id);
	return NULL;
}

static struct wlr_drm_connector *create_drm_connector_drm(struct wlr_drm_backend *drm,
		const drmModeConnector *drm_conn) {
	struct wlr_drm_connector *wlr_conn = calloc(1, sizeof(*wlr_conn));
	if (!wlr_conn) {
		fprintf(stderr, "Allocation failed");
		return NULL;
	}

	wlr_conn->backend = drm;
	wlr_conn->status = DRM_MODE_DISCONNECTED;
	wlr_conn->id = drm_conn->connector_id;

	if (!get_drm_connector_props(drm->fd, wlr_conn->id, &wlr_conn->props)) {
		free(wlr_conn);
		return NULL;
	}

	const char *conn_type_name =
		drmModeGetConnectorTypeName(drm_conn->connector_type);
	if (conn_type_name == NULL) {
		conn_type_name = "Unknown";
	}

	snprintf(wlr_conn->name, sizeof(wlr_conn->name),
		"%s-%"PRIu32, conn_type_name, drm_conn->connector_type_id);

	wlr_conn->possible_crtcs =
		drmModeConnectorGetPossibleCrtcs(drm->fd, drm_conn);
	if (wlr_conn->possible_crtcs == 0) {
		wlr_drm_conn_log(wlr_conn, WLR_ERROR, "No CRTC possible");
	}

	wlr_conn->crtc = connector_get_current_crtc_drm(wlr_conn, drm_conn);

	wl_list_insert(drm->connectors.prev, &wlr_conn->link);
	return wlr_conn;
}

static drmModeModeInfo *connector_get_current_mode_drm(struct wlr_drm_connector *wlr_conn) {
	struct wlr_drm_backend *drm = wlr_conn->backend;

	if (wlr_conn->crtc == NULL) {
		return NULL;
	}

	if (wlr_conn->crtc->props.mode_id != 0) {
		size_t size = 0;
		drmModeModeInfo *mode = get_drm_prop_blob(drm->fd, wlr_conn->crtc->id,
			wlr_conn->crtc->props.mode_id, &size);
		assert(mode == NULL || size == sizeof(*mode));
		return mode;
	} else {
		// Fallback to the legacy API
		drmModeCrtc *drm_crtc = drmModeGetCrtc(drm->fd, wlr_conn->crtc->id);
		if (drm_crtc == NULL) {
			fprintf(stderr, "drmModeGetCrtc failed");
			return NULL;
		}
		if (!drm_crtc->mode_valid) {
			drmModeFreeCrtc(drm_crtc);
			return NULL;
		}
		drmModeModeInfo *mode = malloc(sizeof(*mode));
		if (mode == NULL) {
			fprintf(stderr, "Allocation failed");
			drmModeFreeCrtc(drm_crtc);
			return NULL;
		}
		*mode = drm_crtc->mode;
		drmModeFreeCrtc(drm_crtc);
		return mode;
	}
}

static bool connect_drm_connector_drm(struct wlr_drm_connector *wlr_conn,
		const drmModeConnector *drm_conn) {
	struct wlr_drm_backend *drm = wlr_conn->backend;
	struct wyo_output *output = &wlr_conn->output;

	fprintf(stderr, "Current CRTC: %d",
		wlr_conn->crtc ? (int)wlr_conn->crtc->id : -1);

	// keep track of all the modes ourselves first. We must only fill out
	// the modes list after wyo_output_init()
	struct wl_list modes;
	wl_list_init(&modes);

	struct wyo_output_state state;
	wyo_output_state_init(&state);
	wyo_output_state_set_enabled(&state, wlr_conn->crtc != NULL);

	drmModeModeInfo *current_modeinfo = connector_get_current_mode_drm(wlr_conn);

	fprintf(stderr, "Detected modes:");

	bool found_current_mode = false;
	for (int i = 0; i < drm_conn->count_modes; ++i) {
		if (drm_conn->modes[i].flags & DRM_MODE_FLAG_INTERLACE) {
			continue;
		}

		struct wlr_drm_mode *mode = drm_mode_create_drm(&drm_conn->modes[i]);
		if (!mode) {
			fprintf(stderr, "Allocation failed");
			free(current_modeinfo);
			wyo_output_state_finish(&state);
			return false;
		}

		// If this is the current mode set on the conn's crtc,
		// then set it as the conn's output current mode.
		if (current_modeinfo != NULL && memcmp(&mode->drm_mode,
				current_modeinfo, sizeof(*current_modeinfo)) == 0) {
			wyo_output_state_set_mode(&state, &mode->wlr_mode);
			found_current_mode = true;
		}

		fprintf(stderr, "  %"PRId32"x%"PRId32" @ %.3f Hz %s",
			mode->wlr_mode.width, mode->wlr_mode.height,
			(float)mode->wlr_mode.refresh / 1000,
			mode->wlr_mode.preferred ? "(preferred)" : "");

		wl_list_insert(modes.prev, &mode->wlr_mode.link);
	}

	if (current_modeinfo != NULL) {
		int32_t refresh = calculate_refresh_rate(current_modeinfo);

		if (!found_current_mode) {
			wyo_output_state_set_custom_mode(&state,
				current_modeinfo->hdisplay, current_modeinfo->vdisplay, refresh);
		}

		uint64_t mode_id = 0;
		get_drm_prop(drm->fd, wlr_conn->crtc->id,
			wlr_conn->crtc->props.mode_id, &mode_id);

		wlr_conn->crtc->own_mode_id = false;
		wlr_conn->crtc->mode_id = mode_id;
		wlr_conn->refresh = refresh;
	}

	free(current_modeinfo);

	wyo_output_init(output, &drm->backend, &output_impl_drm, drm->session->event_loop, &state);
	wyo_output_state_finish(&state);

	// fill out the modes
	wl_list_insert_list(&output->modes, &modes);

	wyo_output_set_name(output, wlr_conn->name);

	output->phys_width = drm_conn->mmWidth;
	output->phys_height = drm_conn->mmHeight;
	fprintf(stderr, "Physical size: %"PRId32"x%"PRId32,
		output->phys_width, output->phys_height);
	if (drm_conn->subpixel < sizeof(subpixel_map) / sizeof(subpixel_map[0])) {
		output->subpixel = subpixel_map[drm_conn->subpixel];
	} else {
		fprintf(stderr, "Unknown subpixel value: %d", (int)drm_conn->subpixel);
	}

	uint64_t non_desktop;
	if (get_drm_prop(drm->fd, wlr_conn->id,
				wlr_conn->props.non_desktop, &non_desktop)) {
		if (non_desktop == 1) {
			fprintf(stderr, "Non-desktop connector");
		}
		output->non_desktop = non_desktop;
	}

	memset(wlr_conn->max_bpc_bounds, 0, sizeof(wlr_conn->max_bpc_bounds));
	if (wlr_conn->props.max_bpc != 0) {
		if (!introspect_drm_prop_range(drm->fd, wlr_conn->props.max_bpc,
				&wlr_conn->max_bpc_bounds[0], &wlr_conn->max_bpc_bounds[1])) {
			fprintf(stderr, "Failed to introspect 'max bpc' property");
		}
	}

	uint64_t vrr_capable = 0;
	if (wlr_conn->props.vrr_capable != 0) {
		get_drm_prop(drm->fd, wlr_conn->id, wlr_conn->props.vrr_capable, &vrr_capable);
	}
	output->adaptive_sync_supported = vrr_capable;

	size_t edid_len = 0;
	uint8_t *edid = get_drm_prop_blob(drm->fd,
		wlr_conn->id, wlr_conn->props.edid, &edid_len);
	if (edid_len > 0) {
		parse_edid(wlr_conn, edid_len, edid);
	} else {
		fprintf(stderr, "Connector has no EDID");
	}
	free(edid);

	char *subconnector = NULL;
	if (wlr_conn->props.subconnector) {
		subconnector = get_drm_prop_enum(drm->fd,
			wlr_conn->id, wlr_conn->props.subconnector);
	}
	if (subconnector && strcmp(subconnector, "Native") == 0) {
		free(subconnector);
		subconnector = NULL;
	}

	char description[128];
	snprintf(description, sizeof(description), "%s %s%s%s (%s%s%s)",
		output->make, output->model,
		output->serial ? " " : "",
		output->serial ? output->serial : "",
		output->name,
		subconnector ? " via " : "",
		subconnector ? subconnector : "");
	wyo_output_set_description(output, description);

	free(subconnector);
	wlr_conn->status = DRM_MODE_CONNECTED;
	return true;
}

static void disconnect_drm_connector_drm(struct wlr_drm_connector *conn);

void scan_drm_connectors(struct wlr_drm_backend *drm,
		struct wlr_device_hotplug_event *event) {
	if (event != NULL && event->connector_id != 0) {
		fprintf(stderr, "Scanning DRM connector %"PRIu32" on %s",
			event->connector_id, drm->name);
	} else {
		fprintf(stderr, "Scanning DRM connectors on %s", drm->name);
	}

	drmModeRes *res = drmModeGetResources(drm->fd);
	if (!res) {
		fprintf(stderr, "Failed to get DRM resources");
		return;
	}

	size_t seen_len = wl_list_length(&drm->connectors);
	// +1 so length can never be 0, which is undefined behaviour.
	// Last element isn't used.
	bool seen[seen_len + 1];
	memset(seen, false, sizeof(seen));
	size_t new_outputs_len = 0;
	struct wlr_drm_connector *new_outputs[res->count_connectors + 1];

	for (int i = 0; i < res->count_connectors; ++i) {
		uint32_t conn_id = res->connectors[i];

		ssize_t index = -1;
		struct wlr_drm_connector *c, *wlr_conn = NULL;
		wl_list_for_each(c, &drm->connectors, link) {
			index++;
			if (c->id == conn_id) {
				wlr_conn = c;
				break;
			}
		}

		if (wlr_conn && wlr_conn->lease) {
			continue;
		}

		// If the hotplug event contains a connector ID, ignore any other
		// connector.
		if (event != NULL && event->connector_id != 0 &&
				event->connector_id != conn_id) {
			if (wlr_conn != NULL) {
				seen[index] = true;
			}
			continue;
		}

		drmModeConnector *drm_conn = drmModeGetConnector(drm->fd, conn_id);
		if (!drm_conn) {
			fprintf(stderr, "Failed to get DRM connector");
			continue;
		}

		if (!wlr_conn) {
			wlr_conn = create_drm_connector_drm(drm, drm_conn);
			if (wlr_conn == NULL) {
				continue;
			}
			fprintf(stderr, "Found connector '%s'", wlr_conn->name);
		} else {
			seen[index] = true;
		}

		// This can only happen *after* hotplug, since we haven't read the
		// connector properties yet
		if (wlr_conn->props.link_status != 0) {
			uint64_t link_status;
			if (!get_drm_prop(drm->fd, wlr_conn->id,
					wlr_conn->props.link_status, &link_status)) {
				wlr_drm_conn_log(wlr_conn, WLR_ERROR,
					"Failed to get link status prop");
				continue;
			}

			if (link_status == DRM_MODE_LINK_STATUS_BAD) {
				// We need to reload our list of modes and force a modeset
				wlr_drm_conn_log(wlr_conn, WLR_INFO, "Bad link detected");
				disconnect_drm_connector_drm(wlr_conn);
			}
		}

		if (wlr_conn->status == DRM_MODE_DISCONNECTED &&
				drm_conn->connection == DRM_MODE_CONNECTED) {
			fprintf(stderr, "'%s' connected", wlr_conn->name);
			if (!connect_drm_connector_drm(wlr_conn, drm_conn)) {
				wlr_drm_conn_log(wlr_conn, WLR_ERROR, "Failed to connect DRM connector");
				continue;
			}
			new_outputs[new_outputs_len++] = wlr_conn;
		} else if (wlr_conn->status == DRM_MODE_CONNECTED &&
				drm_conn->connection != DRM_MODE_CONNECTED) {
			fprintf(stderr, "'%s' disconnected", wlr_conn->name);
			disconnect_drm_connector_drm(wlr_conn);
		}

		drmModeFreeConnector(drm_conn);
	}

	drmModeFreeResources(res);

	// Iterate in reverse order because we'll remove items from the list and
	// still want indices to remain correct.
	struct wlr_drm_connector *conn, *tmp_conn;
	size_t index = wl_list_length(&drm->connectors);
	wl_list_for_each_reverse_safe(conn, tmp_conn, &drm->connectors, link) {
		index--;
		if (index >= seen_len || seen[index]) {
			continue;
		}

		fprintf(stderr, "'%s' disappeared", conn->name);
		destroy_drm_connector(conn);
	}

	for (size_t i = 0; i < new_outputs_len; ++i) {
		struct wlr_drm_connector *conn = new_outputs[i];

		wlr_drm_conn_log(conn, WLR_INFO, "Requesting modeset");
		wl_signal_emit_mutable(&drm->backend.events.new_output,
			&conn->output);
	}
}

void scan_drm_leases(struct wlr_drm_backend *drm) {
	drmModeLesseeListRes *list = drmModeListLessees(drm->fd);
	if (list == NULL) {
		fprintf(stderr, "drmModeListLessees failed");
		return;
	}

	struct wlr_drm_connector *conn;
	wl_list_for_each(conn, &drm->connectors, link) {
		if (conn->lease == NULL) {
			continue;
		}

		bool found = false;
		for (size_t i = 0; i < list->count; i++) {
			if (list->lessees[i] == conn->lease->lessee_id) {
				found = true;
				break;
			}
		}
		if (!found) {
			fprintf(stderr, "DRM lease %"PRIu32" has been terminated",
				conn->lease->lessee_id);
			drm_lease_destroy(conn->lease);
		}
	}

	drmFree(list);
}

bool commit_drm_device(struct wlr_drm_backend *drm,
		const struct wlr_backend_output_state *output_states, size_t output_states_len,
		bool test_only) {
	if (!drm->session->active) {
		return false;
	}

	struct wlr_drm_connector_state *conn_states = calloc(output_states_len, sizeof(conn_states[0]));
	if (conn_states == NULL) {
		return false;
	}

	bool ok = false;
	bool modeset = false;
	size_t conn_states_len = 0;
	for (size_t i = 0; i < output_states_len; i++) {
		const struct wlr_backend_output_state *output_state = &output_states[i];
		struct wyo_output *output = (struct wyo_output *)output_state->output;
		if (!output->enabled && !output_pending_enabled(output, (struct wyo_output_state *)&output_state->base)) {
			// KMS rejects commits which disable already-disabled connectors
			// and have the DRM_MODE_PAGE_FLIP_EVENT flag
			continue;
		}

		struct wlr_drm_connector *conn = get_drm_connector_from_output_drm(output);

		if (output_pending_enabled(output, (struct wyo_output_state *)&output_state->base) && !drm_connector_alloc_crtc_drm(conn)) {
			wlr_drm_conn_log(conn, WLR_DEBUG,
				"No CRTC available for this connector");
			goto out;
		}

		struct wlr_drm_connector_state *conn_state = &conn_states[conn_states_len];
		drm_connector_state_init_drm(conn_state, conn, (struct wyo_output_state *)&output_state->base);
		conn_states_len++;

		if (!drm_connector_prepare_drm(conn_state, test_only)) {
			goto out;
		}

		if (output_state->base.tearing_page_flip) {
			fprintf(stderr, "Tearing not supported for DRM device-wide commits");
			goto out;
		}

		modeset |= output_state->base.allow_reconfiguration;
	}

	if (test_only && drm->mgpu_renderer.wlr_rend) {
		// If we're running as a secondary GPU, we can't perform an atomic
		// commit without blitting a buffer.
		ok = true;
		goto out;
	}

	uint32_t flags = 0;
	if (!test_only) {
		flags |= DRM_MODE_PAGE_FLIP_EVENT;
	}
	struct wlr_drm_device_state dev_state = {
		.modeset = modeset,
		.connectors = conn_states,
		.connectors_len = conn_states_len,
	};
	ok = drm_commit_drm(drm, &dev_state, flags, test_only);

out:
	for (size_t i = 0; i < conn_states_len; i++) {
		drm_connector_state_finish_drm(&conn_states[i]);
	}
	free(conn_states);
	return ok;
}

static int mhz_to_nsec_drm(int mhz) {
	return 1000000000000LL / mhz;
}

static void handle_page_flip_drm(int fd, unsigned seq,
		unsigned tv_sec, unsigned tv_usec, unsigned crtc_id, void *data) {
	struct wlr_drm_page_flip *page_flip = data;

	struct wlr_drm_connector *conn = drm_page_flip_pop_drm(page_flip, crtc_id);
	if (conn != NULL) {
		conn->pending_page_flip = NULL;
	}

	uint32_t present_flags = WLR_OUTPUT_PRESENT_HW_CLOCK | WLR_OUTPUT_PRESENT_HW_COMPLETION;
	if (!page_flip->async) {
		present_flags |= WLR_OUTPUT_PRESENT_VSYNC;
	}

	if (page_flip->connectors_len == 0) {
		drm_page_flip_destroy(page_flip);
	}

	if (conn == NULL) {
		return;
	}

	struct wlr_drm_backend *drm = conn->backend;

	if (conn->status != DRM_MODE_CONNECTED || conn->crtc == NULL) {
		wlr_drm_conn_log(conn, WLR_DEBUG,
			"Ignoring page-flip event for disabled connector");
		return;
	}

	struct wlr_drm_plane *plane = conn->crtc->primary;
	if (plane->queued_fb) {
		drm_fb_move(&plane->current_fb, &plane->queued_fb);
		if (plane->current_release_timeline != NULL) {
			wyo_drm_syncobj_timeline_signal(plane->current_release_timeline, plane->current_release_point);
			wyo_drm_syncobj_timeline_unref(plane->current_release_timeline);
		}
		plane->current_release_timeline = plane->queued_release_timeline;
		plane->current_release_point = plane->queued_release_point;
		plane->queued_release_timeline = NULL;
		plane->queued_release_point = 0;
	}
	if (conn->crtc->cursor && conn->crtc->cursor->queued_fb) {
		drm_fb_move(&conn->crtc->cursor->current_fb,
			&conn->crtc->cursor->queued_fb);
	}

	struct wlr_drm_layer *layer;
	wl_list_for_each(layer, &conn->crtc->layers, link) {
		drm_fb_move(&layer->current_fb, &layer->queued_fb);
	}

	/* Don't report ZERO_COPY in multi-gpu situations, because we had to copy
	 * data between the GPUs, even if we were using the direct scanout
	 * interface.
	 */
	if (!drm->mgpu_renderer.wlr_rend) {
		present_flags |= WLR_OUTPUT_PRESENT_ZERO_COPY;
	}

	struct wyo_output_event_present present_event = {
		/* The DRM backend guarantees that the presentation event will be for
		 * the last submitted frame. */
		.commit_seq = conn->output.commit_seq,
		.presented = drm->session->active,
		.when = {
			.tv_sec = tv_sec,
			.tv_nsec = tv_usec * 1000,
		},
		.seq = seq,
		.refresh = mhz_to_nsec_drm(conn->refresh),
		.flags = present_flags,
	};
	wyo_output_send_present(&conn->output, &present_event);

	if (drm->session->active) {
		wyo_output_send_frame(&conn->output);
	}
}

int handle_drm_event(int fd, uint32_t mask, void *data) {
	struct wlr_drm_backend *drm = data;

	drmEventContext event = {
		.version = 3,
		.page_flip_handler2 = handle_page_flip_drm,
	};

	if (drmHandleEvent(fd, &event) != 0) {
		fprintf(stderr, "drmHandleEvent failed");
		wlr_backend_destroy(&drm->backend);
	}
	return 1;
}

static void disconnect_drm_connector_drm(struct wlr_drm_connector *conn) {
	if (conn->status == DRM_MODE_DISCONNECTED) {
		return;
	}

	// This will cleanup the compositor-facing wlr_output, but won't destroy
	// our wlr_drm_connector.
	wyo_output_destroy(&conn->output);

	assert(conn->status == DRM_MODE_DISCONNECTED);
}

void destroy_drm_connector(struct wlr_drm_connector *conn) {
	disconnect_drm_connector_drm(conn);

	wl_list_remove(&conn->link);
	free(conn);
}

int wyo_drm_backend_get_non_master_fd(struct wlr_backend *backend) {
	assert(backend);

	struct wlr_drm_backend *drm = get_drm_backend_from_backend(backend);
	int fd = open(drm->name, O_RDWR | O_CLOEXEC);

	if (fd < 0) {
		fprintf(stderr, "Unable to clone DRM fd for client fd");
		return -1;
	}

	if (drmIsMaster(fd) && drmDropMaster(fd) < 0) {
		fprintf(stderr, "Failed to drop master");
		close(fd);
		return -1;
	}

	return fd;
}

struct wlr_drm_lease *wyo_drm_create_lease(struct wyo_output **outputs,
		size_t n_outputs, int *lease_fd_ptr) {
	assert(outputs);

	if (n_outputs == 0) {
		fprintf(stderr, "Can't lease 0 outputs");
		return NULL;
	}

	struct wlr_drm_backend *drm =
			get_drm_backend_from_backend(outputs[0]->backend);

	int n_objects = 0;
	uint32_t objects[4 * n_outputs + 1];
	for (size_t i = 0; i < n_outputs; ++i) {
		struct wlr_drm_connector *conn =
				get_drm_connector_from_output_drm(outputs[i]);
		assert(conn->lease == NULL);

		if (conn->backend != drm) {
			fprintf(stderr, "Can't lease output from different backends");
			return NULL;
		}

		objects[n_objects++] = conn->id;
		fprintf(stderr, "Connector %d", conn->id);

		if (!drm_connector_alloc_crtc_drm(conn)) {
			fprintf(stderr, "Failed to allocate connector CRTC");
			return NULL;
		}

		objects[n_objects++] = conn->crtc->id;
		fprintf(stderr, "CRTC %d", conn->crtc->id);

		objects[n_objects++] = conn->crtc->primary->id;
		fprintf(stderr, "Primary plane %d", conn->crtc->primary->id);

		if (conn->crtc->cursor) {
			fprintf(stderr, "Cursor plane %d", conn->crtc->cursor->id);
			objects[n_objects++] = conn->crtc->cursor->id;
		}
	}

	assert(n_objects != 0);

	struct wlr_drm_lease *lease = calloc(1, sizeof(*lease));
	if (lease == NULL) {
		return NULL;
	}

	lease->backend = drm;
	wl_signal_init(&lease->events.destroy);

	fprintf(stderr, "Issuing DRM lease with %d objects", n_objects);
	int lease_fd = drmModeCreateLease(drm->fd, objects, n_objects, O_CLOEXEC,
			&lease->lessee_id);
	if (lease_fd < 0) {
		free(lease);
		return NULL;
	}
	*lease_fd_ptr = lease_fd;

	fprintf(stderr, "Issued DRM lease %"PRIu32, lease->lessee_id);
	for (size_t i = 0; i < n_outputs; ++i) {
		struct wlr_drm_connector *conn =
				get_drm_connector_from_output_drm(outputs[i]);
		conn->lease = lease;
		conn->crtc->lease = lease;
		disconnect_drm_connector_drm(conn);
	}

	return lease;
}

void wlr_drm_lease_terminate(struct wlr_drm_lease *lease) {
	struct wlr_drm_backend *drm = lease->backend;

	fprintf(stderr, "Terminating DRM lease %d", lease->lessee_id);
	int ret = drmModeRevokeLease(drm->fd, lease->lessee_id);
	if (ret < 0) {
		fprintf(stderr, "Failed to terminate lease");
	}

	drm_lease_destroy(lease);
}

void drm_lease_destroy(struct wlr_drm_lease *lease) {
	struct wlr_drm_backend *drm = lease->backend;

	wl_signal_emit_mutable(&lease->events.destroy, NULL);

	assert(wl_list_empty(&lease->events.destroy.listener_list));

	struct wlr_drm_connector *conn;
	wl_list_for_each(conn, &drm->connectors, link) {
		if (conn->lease == lease) {
			conn->lease = NULL;
		}
	}

	for (size_t i = 0; i < drm->num_crtcs; ++i) {
		if (drm->crtcs[i].lease == lease) {
			drm->crtcs[i].lease = NULL;
		}
	}

	free(lease);
	scan_drm_connectors(drm, NULL);
}

static char *atomic_commit_flags_str_drmat(uint32_t flags) {
	const char *const l[] = {
		(flags & DRM_MODE_PAGE_FLIP_EVENT) ? "PAGE_FLIP_EVENT" : NULL,
		(flags & DRM_MODE_PAGE_FLIP_ASYNC) ? "PAGE_FLIP_ASYNC" : NULL,
		(flags & DRM_MODE_ATOMIC_TEST_ONLY) ? "ATOMIC_TEST_ONLY" : NULL,
		(flags & DRM_MODE_ATOMIC_NONBLOCK) ? "ATOMIC_NONBLOCK" : NULL,
		(flags & DRM_MODE_ATOMIC_ALLOW_MODESET) ? "ATOMIC_ALLOW_MODESET" : NULL,
	};

	char *buf = NULL;
	size_t size = 0;
	FILE *f = open_memstream(&buf, &size);
	if (f == NULL) {
		return NULL;
	}

	for (size_t i = 0; i < sizeof(l) / sizeof(l[0]); i++) {
		if (l[i] == NULL) {
			continue;
		}
		if (ftell(f) > 0) {
			fprintf(f, " | ");
		}
		fprintf(f, "%s", l[i]);
	}

	if (ftell(f) == 0) {
		fprintf(f, "none");
	}

	fclose(f);

	return buf;
}

struct atomic {
	drmModeAtomicReq *req;
	bool failed;
};

static void atomic_begin_drmat(struct atomic *atom) {
	*atom = (struct atomic){0};

	atom->req = drmModeAtomicAlloc();
	if (!atom->req) {
		fprintf(stderr, "Allocation failed");
		atom->failed = true;
		return;
	}
}

static bool atomic_commit_drmat(struct atomic *atom, struct wlr_drm_backend *drm,
		const struct wlr_drm_device_state *state,
		struct wlr_drm_page_flip *page_flip, uint32_t flags) {
	if (atom->failed) {
		return false;
	}

	int ret = drmModeAtomicCommit(drm->fd, atom->req, flags, page_flip);
	if (ret != 0) {
		enum wlr_log_importance log_level = WLR_ERROR;
		if (flags & DRM_MODE_ATOMIC_TEST_ONLY) {
			log_level = WLR_DEBUG;
		}

		if (state->connectors_len == 1) {
			struct wlr_drm_connector *conn = state->connectors[0].connector;
			wlr_drm_conn_log_errno(conn, log_level, "Atomic commit failed");
		} else {
			wlr_log_errno(log_level, "Atomic commit failed");
		}
		char *flags_str = atomic_commit_flags_str_drmat(flags);
		fprintf(stderr, "(Atomic commit flags: %s)",
			flags_str ? flags_str : "<error>");
		free(flags_str);
		return false;
	}

	return true;
}

static void atomic_finish_drmat(struct atomic *atom) {
	drmModeAtomicFree(atom->req);
}

static void atomic_add_drmat(struct atomic *atom, uint32_t id, uint32_t prop, uint64_t val) {
	if (!atom->failed && drmModeAtomicAddProperty(atom->req, id, prop, val) < 0) {
		fprintf(stderr, "Failed to add atomic DRM property");
		atom->failed = true;
	}
}

static bool create_mode_blob_drmat(struct wlr_drm_connector *conn,
		const struct wlr_drm_connector_state *state, uint32_t *blob_id) {
	if (!state->active) {
		*blob_id = 0;
		return true;
	}

	if (drmModeCreatePropertyBlob(conn->backend->fd, &state->mode,
			sizeof(drmModeModeInfo), blob_id)) {
		fprintf(stderr, "Unable to create mode property blob");
		return false;
	}

	return true;
}

static bool create_gamma_lut_blob_drmat(struct wlr_drm_backend *drm,
		size_t size, const uint16_t *lut, uint32_t *blob_id) {
	if (size == 0) {
		*blob_id = 0;
		return true;
	}

	struct drm_color_lut *gamma = malloc(size * sizeof(*gamma));
	if (gamma == NULL) {
		fprintf(stderr, "Failed to allocate gamma table");
		return false;
	}

	const uint16_t *r = lut;
	const uint16_t *g = lut + size;
	const uint16_t *b = lut + 2 * size;
	for (size_t i = 0; i < size; i++) {
		gamma[i].red = r[i];
		gamma[i].green = g[i];
		gamma[i].blue = b[i];
	}

	if (drmModeCreatePropertyBlob(drm->fd, gamma,
			size * sizeof(*gamma), blob_id) != 0) {
		fprintf(stderr, "Unable to create gamma LUT property blob");
		free(gamma);
		return false;
	}
	free(gamma);

	return true;
}

bool create_fb_damage_clips_blob(struct wlr_drm_backend *drm,
		int width, int height, const pixman_region32_t *damage, uint32_t *blob_id) {
	pixman_region32_t clipped;
	pixman_region32_init(&clipped);
	pixman_region32_intersect_rect(&clipped, damage, 0, 0, width, height);

	int rects_len;
	const pixman_box32_t *rects = pixman_region32_rectangles(&clipped, &rects_len);

	int ret;
	if (rects_len > 0) {
		ret = drmModeCreatePropertyBlob(drm->fd, rects, sizeof(*rects) * rects_len, blob_id);
	} else {
		ret = 0;
		*blob_id = 0;
	}
	pixman_region32_fini(&clipped);
	if (ret != 0) {
		fprintf(stderr, "Failed to create FB_DAMAGE_CLIPS property blob");
		return false;
	}

	return true;
}

static uint8_t convert_cta861_eotf_drmat(enum wlr_color_transfer_function tf) {
	switch (tf) {
	case WLR_COLOR_TRANSFER_FUNCTION_SRGB:
		abort(); // unsupported
	case WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ:
		return 2;
	case WLR_COLOR_TRANSFER_FUNCTION_EXT_LINEAR:
		abort(); // unsupported
	case WLR_COLOR_TRANSFER_FUNCTION_GAMMA22:
		abort(); // unsupported
	case WLR_COLOR_TRANSFER_FUNCTION_BT1886:
		abort(); // unsupported
	}
	abort(); // unreachable
}

static uint16_t convert_cta861_color_coord_drmat(double v) {
	if (v < 0) {
		v = 0;
	}
	if (v > 1) {
		v = 1;
	}
	return (uint16_t)round(v * 50000);
}

static bool create_hdr_output_metadata_blob_drmat(struct wlr_drm_backend *drm,
		const struct wyo_output_image_description *img_desc, uint32_t *blob_id) {
	if (img_desc == NULL) {
		*blob_id = 0;
		return true;
	}

	struct hdr_output_metadata metadata = {
		.metadata_type = 0,
		.hdmi_metadata_type1 = {
			.eotf = convert_cta861_eotf_drmat(img_desc->transfer_function),
			.metadata_type = 0,
			.display_primaries = {
				{
					.x = convert_cta861_color_coord_drmat(img_desc->mastering_display_primaries.red.x),
					.y = convert_cta861_color_coord_drmat(img_desc->mastering_display_primaries.red.y),
				},
				{
					.x = convert_cta861_color_coord_drmat(img_desc->mastering_display_primaries.green.x),
					.y = convert_cta861_color_coord_drmat(img_desc->mastering_display_primaries.green.y),
				},
				{
					.x = convert_cta861_color_coord_drmat(img_desc->mastering_display_primaries.blue.x),
					.y = convert_cta861_color_coord_drmat(img_desc->mastering_display_primaries.blue.y),
				},
			},
			.white_point = {
				.x = convert_cta861_color_coord_drmat(img_desc->mastering_display_primaries.white.x),
				.y = convert_cta861_color_coord_drmat(img_desc->mastering_display_primaries.white.y),
			},
			.max_display_mastering_luminance = img_desc->mastering_luminance.max,
			.min_display_mastering_luminance = img_desc->mastering_luminance.min * 0.0001,
			.max_cll = img_desc->max_cll,
			.max_fall = img_desc->max_fall,
		},
	};
	if (drmModeCreatePropertyBlob(drm->fd, &metadata, sizeof(metadata), blob_id) != 0) {
		fprintf(stderr, "Failed to create HDR_OUTPUT_METADATA property");
		return false;
	}
	return true;
}

static uint64_t convert_primaries_to_colorspace_drmat(uint32_t primaries) {
	switch (primaries) {
	case 0:
		return 0; // Default
	case WLR_COLOR_NAMED_PRIMARIES_BT2020:
		return 9; // BT2020_RGB
	}
	abort(); // unreachable
}

static uint64_t max_bpc_for_format_drmat(uint32_t format) {
	switch (format) {
	case DRM_FORMAT_XRGB2101010:
	case DRM_FORMAT_ARGB2101010:
	case DRM_FORMAT_XBGR2101010:
	case DRM_FORMAT_ABGR2101010:
		return 10;
	case DRM_FORMAT_XBGR16161616F:
	case DRM_FORMAT_ABGR16161616F:
	case DRM_FORMAT_XBGR16161616:
	case DRM_FORMAT_ABGR16161616:
		return 16;
	default:
		return 8;
	}
}

static uint64_t pick_max_bpc_drmat(struct wlr_drm_connector *conn, struct wlr_drm_fb *fb) {
	uint32_t format = DRM_FORMAT_INVALID;
	struct wlr_dmabuf_attributes attribs = {0};
	if (wyo_buffer_get_dmabuf(fb->wlr_buf, &attribs)) {
		format = attribs.format;
	}

	uint64_t target_bpc = max_bpc_for_format_drmat(format);
	if (target_bpc < conn->max_bpc_bounds[0]) {
		target_bpc = conn->max_bpc_bounds[0];
	}
	if (target_bpc > conn->max_bpc_bounds[1]) {
		target_bpc = conn->max_bpc_bounds[1];
	}
	return target_bpc;
}

static void destroy_blob_drmat(struct wlr_drm_backend *drm, uint32_t id) {
	if (id == 0) {
		return;
	}
	if (drmModeDestroyPropertyBlob(drm->fd, id) != 0) {
		fprintf(stderr, "Failed to destroy blob");
	}
}

static void commit_blob_drmat(struct wlr_drm_backend *drm,
		uint32_t *current, uint32_t next) {
	if (*current == next) {
		return;
	}
	destroy_blob_drmat(drm, *current);
	*current = next;
}

static void rollback_blob_drmat(struct wlr_drm_backend *drm,
		uint32_t *current, uint32_t next) {
	if (*current == next) {
		return;
	}
	destroy_blob_drmat(drm, next);
}

bool drm_atomic_connector_prepare(struct wlr_drm_connector_state *state, bool modeset) {
	struct wlr_drm_connector *conn = state->connector;
	struct wlr_drm_backend *drm = conn->backend;
	struct wyo_output *output = &conn->output;
	struct wlr_drm_crtc *crtc = conn->crtc;

	uint32_t mode_id = crtc->mode_id;
	if (modeset) {
		if (!create_mode_blob_drmat(conn, state, &mode_id)) {
			return false;
		}
	}

	uint32_t gamma_lut = crtc->gamma_lut;
	if (state->base->committed & WYO_OUTPUT_STATE_COLOR_TRANSFORM) {
		size_t dim = 0;
		uint16_t *lut = NULL;
		if (state->base->color_transform != NULL) {
			struct wlr_color_transform_lut_3x1d *tr =
				color_transform_lut_3x1d_from_base(state->base->color_transform);
			dim = tr->dim;
			lut = tr->lut_3x1d;
		}

		// Fallback to legacy gamma interface when gamma properties are not
		// available (can happen on older Intel GPUs that support gamma but not
		// degamma).
		if (crtc->props.gamma_lut == 0) {
			if (!drm_legacy_crtc_set_gamma(drm, crtc, dim, lut)) {
				return false;
			}
		} else {
			if (!create_gamma_lut_blob_drmat(drm, dim, lut, &gamma_lut)) {
				return false;
			}
		}
	}

	uint32_t fb_damage_clips = 0;
	if ((state->base->committed & WYO_OUTPUT_STATE_DAMAGE) &&
			crtc->primary->props.fb_damage_clips != 0) {
		create_fb_damage_clips_blob(drm, state->primary_fb->wlr_buf->width,
			state->primary_fb->wlr_buf->height, &state->base->damage, &fb_damage_clips);
	}

	int in_fence_fd = -1;
	if (state->wait_timeline != NULL) {
		in_fence_fd = wyo_drm_syncobj_timeline_export_sync_file(state->wait_timeline,
			state->wait_point);
		if (in_fence_fd < 0) {
			return false;
		}
	}

	bool prev_vrr_enabled =
		output->adaptive_sync_status == WYO_OUTPUT_ADAPTIVE_SYNC_ENABLED;
	bool vrr_enabled = prev_vrr_enabled;
	if ((state->base->committed & WYO_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED)) {
		if (state->base->adaptive_sync_enabled && !output->adaptive_sync_supported) {
			return false;
		}
		vrr_enabled = state->base->adaptive_sync_enabled;
	}

	uint32_t colorspace = conn->colorspace;
	if (state->base->committed & WYO_OUTPUT_STATE_IMAGE_DESCRIPTION) {
		colorspace = convert_primaries_to_colorspace_drmat(
			state->base->image_description ? state->base->image_description->primaries : 0);
	}

	uint32_t hdr_output_metadata = conn->hdr_output_metadata;
	if ((state->base->committed & WYO_OUTPUT_STATE_IMAGE_DESCRIPTION) &&
			!create_hdr_output_metadata_blob_drmat(drm, state->base->image_description, &hdr_output_metadata)) {
		return false;
	}

	state->mode_id = mode_id;
	state->gamma_lut = gamma_lut;
	state->fb_damage_clips = fb_damage_clips;
	state->primary_in_fence_fd = in_fence_fd;
	state->vrr_enabled = vrr_enabled;
	state->colorspace = colorspace;
	state->hdr_output_metadata = hdr_output_metadata;
	return true;
}

void drm_atomic_connector_apply_commit(struct wlr_drm_connector_state *state) {
	struct wlr_drm_connector *conn = state->connector;
	struct wlr_drm_crtc *crtc = conn->crtc;
	struct wlr_drm_backend *drm = conn->backend;

	if (!crtc->own_mode_id) {
		crtc->mode_id = 0; // don't try to delete previous master's blobs
	}
	crtc->own_mode_id = true;
	commit_blob_drmat(drm, &crtc->mode_id, state->mode_id);
	commit_blob_drmat(drm, &crtc->gamma_lut, state->gamma_lut);
	commit_blob_drmat(drm, &conn->hdr_output_metadata, state->hdr_output_metadata);

	conn->output.adaptive_sync_status = state->vrr_enabled ?
		WYO_OUTPUT_ADAPTIVE_SYNC_ENABLED : WYO_OUTPUT_ADAPTIVE_SYNC_DISABLED;

	destroy_blob_drmat(drm, state->fb_damage_clips);
	if (state->primary_in_fence_fd >= 0) {
		close(state->primary_in_fence_fd);
	}

	conn->colorspace = state->colorspace;
}

void drm_atomic_connector_rollback_commit(struct wlr_drm_connector_state *state) {
	struct wlr_drm_connector *conn = state->connector;
	struct wlr_drm_crtc *crtc = conn->crtc;
	struct wlr_drm_backend *drm = conn->backend;

	rollback_blob_drmat(drm, &crtc->mode_id, state->mode_id);
	rollback_blob_drmat(drm, &crtc->gamma_lut, state->gamma_lut);
	rollback_blob_drmat(drm, &conn->hdr_output_metadata, state->hdr_output_metadata);

	destroy_blob_drmat(drm, state->fb_damage_clips);
	if (state->primary_in_fence_fd >= 0) {
		close(state->primary_in_fence_fd);
	}
}

static void plane_disable_drmat(struct atomic *atom, struct wlr_drm_plane *plane) {
	uint32_t id = plane->id;
	const struct wlr_drm_plane_props *props = &plane->props;
	atomic_add_drmat(atom, id, props->fb_id, 0);
	atomic_add_drmat(atom, id, props->crtc_id, 0);
}

static void set_plane_props_drmat(struct atomic *atom, struct wlr_drm_backend *drm,
		struct wlr_drm_plane *plane, struct wlr_drm_fb *fb, uint32_t crtc_id,
		const struct wlr_box *dst_box,
		const struct wlr_fbox *src_box) {
	uint32_t id = plane->id;
	const struct wlr_drm_plane_props *props = &plane->props;

	if (fb == NULL) {
		fprintf(stderr, "Failed to acquire FB for plane %"PRIu32, plane->id);
		atom->failed = true;
		return;
	}

	// The src_* properties are in 16.16 fixed point
	atomic_add_drmat(atom, id, props->src_x, src_box->x * (1 << 16));
	atomic_add_drmat(atom, id, props->src_y, src_box->y * (1 << 16));
	atomic_add_drmat(atom, id, props->src_w, src_box->width * (1 << 16));
	atomic_add_drmat(atom, id, props->src_h, src_box->height * (1 << 16));
	atomic_add_drmat(atom, id, props->fb_id, fb->id);
	atomic_add_drmat(atom, id, props->crtc_id, crtc_id);
	atomic_add_drmat(atom, id, props->crtc_x, dst_box->x);
	atomic_add_drmat(atom, id, props->crtc_y, dst_box->y);
	atomic_add_drmat(atom, id, props->crtc_w, dst_box->width);
	atomic_add_drmat(atom, id, props->crtc_h, dst_box->height);
}

static bool supports_cursor_hotspots_drmat(const struct wlr_drm_plane *plane) {
	return plane->props.hotspot_x && plane->props.hotspot_y;
}

static void set_plane_in_fence_fd_drmat(struct atomic *atom,
		struct wlr_drm_plane *plane, int sync_file_fd) {
	if (!plane->props.in_fence_fd) {
		fprintf(stderr, "Plane %"PRIu32 " is missing the IN_FENCE_FD property",
			plane->id);
		atom->failed = true;
		return;
	}

	atomic_add_drmat(atom, plane->id, plane->props.in_fence_fd, sync_file_fd);
}

static void atomic_connector_add_drmat(struct atomic *atom,
		struct wlr_drm_connector_state *state, bool modeset) {
	struct wlr_drm_connector *conn = state->connector;
	struct wlr_drm_backend *drm = conn->backend;
	struct wlr_drm_crtc *crtc = conn->crtc;
	bool active = state->active;

	atomic_add_drmat(atom, conn->id, conn->props.crtc_id, active ? crtc->id : 0);
	if (modeset && active && conn->props.link_status != 0) {
		atomic_add_drmat(atom, conn->id, conn->props.link_status,
			DRM_MODE_LINK_STATUS_GOOD);
	}
	if (active && conn->props.content_type != 0) {
		atomic_add_drmat(atom, conn->id, conn->props.content_type,
			DRM_MODE_CONTENT_TYPE_GRAPHICS);
	}
	if (modeset && active && conn->props.max_bpc != 0 && conn->max_bpc_bounds[1] != 0) {
		atomic_add_drmat(atom, conn->id, conn->props.max_bpc, pick_max_bpc_drmat(conn, state->primary_fb));
	}
	if (conn->props.colorspace != 0) {
		atomic_add_drmat(atom, conn->id, conn->props.colorspace, state->colorspace);
	}
	if (conn->props.hdr_output_metadata != 0) {
		atomic_add_drmat(atom, conn->id, conn->props.hdr_output_metadata, state->hdr_output_metadata);
	}
	atomic_add_drmat(atom, crtc->id, crtc->props.mode_id, state->mode_id);
	atomic_add_drmat(atom, crtc->id, crtc->props.active, active);
	if (active) {
		if (crtc->props.gamma_lut != 0) {
			atomic_add_drmat(atom, crtc->id, crtc->props.gamma_lut, state->gamma_lut);
		}
		if (crtc->props.vrr_enabled != 0) {
			atomic_add_drmat(atom, crtc->id, crtc->props.vrr_enabled, state->vrr_enabled);
		}

		set_plane_props_drmat(atom, drm, crtc->primary, state->primary_fb, crtc->id,
			&state->primary_viewport.dst_box, &state->primary_viewport.src_box);
		if (crtc->primary->props.fb_damage_clips != 0) {
			atomic_add_drmat(atom, crtc->primary->id,
				crtc->primary->props.fb_damage_clips, state->fb_damage_clips);
		}
		if (state->primary_in_fence_fd >= 0) {
			set_plane_in_fence_fd_drmat(atom, crtc->primary, state->primary_in_fence_fd);
		}
		if (crtc->cursor) {
			if (drm_connector_is_cursor_visible(conn)) {
				struct wlr_fbox cursor_src = {
					.width = state->cursor_fb->wlr_buf->width,
					.height = state->cursor_fb->wlr_buf->height,
				};
				struct wlr_box cursor_dst = {
					.x = conn->cursor_x,
					.y = conn->cursor_y,
					.width = state->cursor_fb->wlr_buf->width,
					.height = state->cursor_fb->wlr_buf->height,
				};
				set_plane_props_drmat(atom, drm, crtc->cursor, state->cursor_fb,
					crtc->id, &cursor_dst, &cursor_src);
				if (supports_cursor_hotspots_drmat(crtc->cursor)) {
					atomic_add_drmat(atom, crtc->cursor->id,
						crtc->cursor->props.hotspot_x, conn->cursor_hotspot_x);
					atomic_add_drmat(atom, crtc->cursor->id,
						crtc->cursor->props.hotspot_y, conn->cursor_hotspot_y);
				}
			} else {
				plane_disable_drmat(atom, crtc->cursor);
			}
		}
	} else {
		plane_disable_drmat(atom, crtc->primary);
		if (crtc->cursor) {
			plane_disable_drmat(atom, crtc->cursor);
		}
	}
}

static bool atomic_device_commit_drmat(struct wlr_drm_backend *drm,
		const struct wlr_drm_device_state *state,
		struct wlr_drm_page_flip *page_flip, uint32_t flags, bool test_only) {
	bool ok = false;

	for (size_t i = 0; i < state->connectors_len; i++) {
		if (!drm_atomic_connector_prepare(&state->connectors[i], state->modeset)) {
			goto out;
		}
	}

	struct atomic atom;
	atomic_begin_drmat(&atom);

	for (size_t i = 0; i < state->connectors_len; i++) {
		atomic_connector_add_drmat(&atom, &state->connectors[i], state->modeset);
	}

	if (test_only) {
		flags |= DRM_MODE_ATOMIC_TEST_ONLY;
	}
	if (state->modeset) {
		flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;
	}
	if (state->nonblock) {
		flags |= DRM_MODE_ATOMIC_NONBLOCK;
	}

	ok = atomic_commit_drmat(&atom, drm, state, page_flip, flags);
	atomic_finish_drmat(&atom);

out:
	for (size_t i = 0; i < state->connectors_len; i++) {
		struct wlr_drm_connector_state *conn_state = &state->connectors[i];
		if (ok && !test_only) {
			drm_atomic_connector_apply_commit(conn_state);
		} else {
			drm_atomic_connector_rollback_commit(conn_state);
		}
	}
	return ok;
}

const struct wlr_drm_interface atomic_iface = {
	.commit = atomic_device_commit_drmat,
};

static bool legacy_fb_props_match_drmlg(struct wlr_drm_fb *fb1,
		struct wlr_drm_fb *fb2) {
	struct wlr_dmabuf_attributes dmabuf1 = {0}, dmabuf2 = {0};
	if (!wyo_buffer_get_dmabuf(fb1->wlr_buf, &dmabuf1) ||
			!wyo_buffer_get_dmabuf(fb2->wlr_buf, &dmabuf2)) {
		return false;
	}

	if (dmabuf1.width != dmabuf2.width ||
			dmabuf1.height != dmabuf2.height ||
			dmabuf1.format != dmabuf2.format ||
			dmabuf1.modifier != dmabuf2.modifier ||
			dmabuf1.n_planes != dmabuf2.n_planes) {
		return false;
	}

	for (int i = 0; i < dmabuf1.n_planes; i++) {
		if (dmabuf1.stride[i] != dmabuf2.stride[i] ||
				dmabuf1.offset[i] != dmabuf2.offset[i]) {
			return false;
		}
	}

	return true;
}

static bool legacy_crtc_test_drmlg(const struct wlr_drm_connector_state *state,
		bool modeset) {
	struct wlr_drm_connector *conn = state->connector;
	struct wlr_drm_crtc *crtc = conn->crtc;

	if (state->base->committed & WYO_OUTPUT_STATE_BUFFER) {
		// If the size doesn't match, reject buffer (scaling is not supported)
		int pending_width, pending_height;
		output_pending_resolution(&state->connector->output, state->base,
			&pending_width, &pending_height);
		if (state->base->buffer->width != pending_width ||
				state->base->buffer->height != pending_height) {
			fprintf(stderr, "Primary buffer size mismatch");
			return false;
		}
		// Source crop is also not supported
		struct wlr_fbox src_box;
		output_state_get_buffer_src_box(state->base, &src_box);
		if (src_box.x != 0.0 || src_box.y != 0.0 ||
				src_box.width != (double)state->base->buffer->width ||
				src_box.height != (double)state->base->buffer->height) {
			fprintf(stderr, "Source crop not supported in DRM-legacy output");
			return false;
		}

		if (!modeset) {
			struct wlr_drm_fb *pending_fb = state->primary_fb;

			struct wlr_drm_fb *prev_fb = crtc->primary->queued_fb;
			if (!prev_fb) {
				prev_fb = crtc->primary->current_fb;
			}

			/* Legacy is only guaranteed to be able to display a FB if it's been
			* allocated the same way as the previous one. */
			if (prev_fb != NULL && !legacy_fb_props_match_drmlg(prev_fb, pending_fb)) {
				wlr_drm_conn_log(conn, WLR_DEBUG,
					"Cannot change scan-out buffer parameters with legacy KMS API");
				return false;
			}
		}
	}

	return true;
}

static bool legacy_crtc_commit_drmlg(const struct wlr_drm_connector_state *state,
		struct wlr_drm_page_flip *page_flip, uint32_t flags, bool modeset) {
	struct wlr_drm_connector *conn = state->connector;
	struct wlr_drm_backend *drm = conn->backend;
	struct wyo_output *output = &conn->output;
	struct wlr_drm_crtc *crtc = conn->crtc;
	struct wlr_drm_plane *cursor = crtc->cursor;

	uint32_t fb_id = 0;
	if (state->active) {
		if (state->primary_fb == NULL) {
			fprintf(stderr, "%s: failed to acquire primary FB",
				conn->output.name);
			return false;
		}
		fb_id = state->primary_fb->id;
	}

	if (modeset) {
		uint32_t *conns = NULL;
		size_t conns_len = 0;
		drmModeModeInfo *mode = NULL;
		if (state->active) {
			conns = &conn->id;
			conns_len = 1;
			mode = (drmModeModeInfo *)&state->mode;
		}

		uint32_t dpms = state->active ? DRM_MODE_DPMS_ON : DRM_MODE_DPMS_OFF;
		if (drmModeConnectorSetProperty(drm->fd, conn->id, conn->props.dpms,
				dpms) != 0) {
			wlr_drm_conn_log_errno(conn, WLR_ERROR,
				"Failed to set DPMS property");
			return false;
		}

		if (drmModeSetCrtc(drm->fd, crtc->id, fb_id, 0, 0,
				conns, conns_len, mode)) {
			wlr_drm_conn_log_errno(conn, WLR_ERROR, "Failed to set CRTC");
			return false;
		}
	}

	if (state->base->committed & WYO_OUTPUT_STATE_COLOR_TRANSFORM) {
		size_t dim = 0;
		uint16_t *lut = NULL;
		if (state->base->color_transform != NULL) {
			struct wlr_color_transform_lut_3x1d *tr =
				color_transform_lut_3x1d_from_base(state->base->color_transform);
			dim = tr->dim;
			lut = tr->lut_3x1d;
		}

		if (!drm_legacy_crtc_set_gamma(drm, crtc, dim, lut)) {
			return false;
		}
	}

	if (state->base->committed & WYO_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED) {
		if (state->base->adaptive_sync_enabled && !output->adaptive_sync_supported) {
			return false;
		}
		if (crtc->props.vrr_enabled != 0 &&
				drmModeObjectSetProperty(drm->fd, crtc->id, DRM_MODE_OBJECT_CRTC,
				crtc->props.vrr_enabled,
				state->base->adaptive_sync_enabled) != 0) {
			wlr_drm_conn_log_errno(conn, WLR_ERROR,
				"drmModeObjectSetProperty(VRR_ENABLED) failed");
			return false;
		}
		output->adaptive_sync_status = state->base->adaptive_sync_enabled ?
			WYO_OUTPUT_ADAPTIVE_SYNC_ENABLED :
			WYO_OUTPUT_ADAPTIVE_SYNC_DISABLED;
		wlr_drm_conn_log(conn, WLR_DEBUG, "VRR %s",
			state->base->adaptive_sync_enabled ? "enabled" : "disabled");
	}

	if (cursor != NULL && state->active && drm_connector_is_cursor_visible(conn)) {
		struct wlr_drm_fb *cursor_fb = state->cursor_fb;
		if (cursor_fb == NULL) {
			wlr_drm_conn_log(conn, WLR_DEBUG, "Failed to acquire cursor FB");
			return false;
		}

		drmModeFB *drm_fb = drmModeGetFB(drm->fd, cursor_fb->id);
		if (drm_fb == NULL) {
			wlr_drm_conn_log_errno(conn, WLR_DEBUG, "Failed to get cursor "
				"BO handle: drmModeGetFB failed");
			return false;
		}
		uint32_t cursor_handle = drm_fb->handle;
		uint32_t cursor_width = drm_fb->width;
		uint32_t cursor_height = drm_fb->height;
		drmModeFreeFB(drm_fb);

		int ret = drmModeSetCursor(drm->fd, crtc->id, cursor_handle,
			cursor_width, cursor_height);
		int set_cursor_errno = errno;
		if (drmCloseBufferHandle(drm->fd, cursor_handle) != 0) {
			fprintf(stderr, "drmCloseBufferHandle failed");
		}
		if (ret != 0) {
			wlr_drm_conn_log(conn, WLR_DEBUG, "drmModeSetCursor failed: %s",
				strerror(set_cursor_errno));
			return false;
		}

		if (drmModeMoveCursor(drm->fd,
				crtc->id, conn->cursor_x, conn->cursor_y) != 0) {
			wlr_drm_conn_log_errno(conn, WLR_ERROR, "drmModeMoveCursor failed");
			return false;
		}
	} else {
		if (drmModeSetCursor(drm->fd, crtc->id, 0, 0, 0)) {
			wlr_drm_conn_log_errno(conn, WLR_DEBUG, "drmModeSetCursor failed");
			return false;
		}
	}

	// Legacy uAPI doesn't support requesting page-flip events when
	// turning off a CRTC
	if (state->active && (flags & DRM_MODE_PAGE_FLIP_EVENT)) {
		if (drmModePageFlip(drm->fd, crtc->id, fb_id, flags, page_flip)) {
			wlr_drm_conn_log_errno(conn, WLR_ERROR, "drmModePageFlip failed");
			return false;
		}
	}

	return true;
}

static bool legacy_commit_drmlg(struct wlr_drm_backend *drm,
		const struct wlr_drm_device_state *state,
		struct wlr_drm_page_flip *page_flip, uint32_t flags,
		bool test_only) {
	for (size_t i = 0; i < state->connectors_len; i++) {
		const struct wlr_drm_connector_state *conn_state = &state->connectors[i];
		if (!legacy_crtc_test_drmlg(conn_state, state->modeset)) {
			return false;
		}
	}

	if (test_only) {
		return true;
	}

	for (size_t i = 0; i < state->connectors_len; i++) {
		const struct wlr_drm_connector_state *conn_state = &state->connectors[i];
		if (!legacy_crtc_commit_drmlg(conn_state, page_flip, flags,
				state->modeset)) {
			return false;
		}
	}

	return true;
}

static void fill_empty_gamma_table_drmlg(size_t size,
		uint16_t *r, uint16_t *g, uint16_t *b) {
	assert(0xFFFF < UINT64_MAX / (size - 1));
	for (uint32_t i = 0; i < size; ++i) {
		uint16_t val = (uint64_t)0xFFFF * i / (size - 1);
		r[i] = g[i] = b[i] = val;
	}
}

bool drm_legacy_crtc_set_gamma(struct wlr_drm_backend *drm,
		struct wlr_drm_crtc *crtc, size_t size, uint16_t *lut) {
	uint16_t *linear_lut = NULL;
	if (size == 0) {
		// The legacy interface doesn't offer a way to reset the gamma LUT
		size = drm_crtc_get_gamma_lut_size(drm, crtc);
		if (size == 0) {
			return false;
		}

		linear_lut = malloc(3 * size * sizeof(uint16_t));
		if (linear_lut == NULL) {
			fprintf(stderr, "Allocation failed");
			return false;
		}
		fill_empty_gamma_table_drmlg(size, linear_lut, linear_lut + size,
			linear_lut + 2 * size);

		lut = linear_lut;
	}

	uint16_t *r = lut, *g = lut + size, *b = lut + 2 * size;
	if (drmModeCrtcSetGamma(drm->fd, crtc->id, size, r, g, b) != 0) {
		fprintf(stderr, "Failed to set gamma LUT on CRTC %"PRIu32,
			crtc->id);
		free(linear_lut);
		return false;
	}

	free(linear_lut);
	return true;
}

const struct wlr_drm_interface legacy_iface = {
	.commit = legacy_commit_drmlg,
};

bool init_drm_renderer(struct wlr_drm_backend *drm,
		struct wlr_drm_renderer *renderer) {
	fprintf(stderr, "Creating multi-GPU renderer");
	renderer->wlr_rend = renderer_autocreate_with_drm_fd(drm->fd);
	if (!renderer->wlr_rend) {
		return false;
	}
	if (wyo_renderer_get_texture_formats(renderer->wlr_rend, WLR_BUFFER_CAP_DMABUF) == NULL) {
		fprintf(stderr, "Renderer did not support importing DMA-BUFs");
		wyo_renderer_destroy(renderer->wlr_rend);
		renderer->wlr_rend = NULL;
		return false;
	}

	renderer->allocator = wyo_allocator_autocreate(&drm->backend, renderer->wlr_rend);
	if (renderer->allocator == NULL) {
		wyo_renderer_destroy(renderer->wlr_rend);
		renderer->wlr_rend = NULL;
		return false;
	}

	return true;
}

void finish_drm_renderer(struct wlr_drm_renderer *renderer) {
	if (!renderer) {
		return;
	}

	wyo_allocator_destroy(renderer->allocator);
	wyo_renderer_destroy(renderer->wlr_rend);
}

void finish_drm_surface(struct wlr_drm_surface *surf) {
	if (!surf || !surf->renderer) {
		return;
	}

	wyo_drm_syncobj_timeline_unref(surf->timeline);
	wyo_swapchain_destroy(surf->swapchain);

	*surf = (struct wlr_drm_surface){0};
}

bool init_drm_surface(struct wlr_drm_surface *surf,
		struct wlr_drm_renderer *renderer, int width, int height,
		const struct wlr_drm_format *drm_format) {
	if (surf->swapchain != NULL && surf->swapchain->width == width &&
			surf->swapchain->height == height) {
		return true;
	}

	finish_drm_surface(surf);

	surf->swapchain = wyo_swapchain_create(renderer->allocator, width, height,
			drm_format);
	if (surf->swapchain == NULL) {
		fprintf(stderr, "Failed to create swapchain");
		return false;
	}

	int drm_fd = wyo_renderer_get_drm_fd(renderer->wlr_rend);
	if (renderer->wlr_rend->features.timeline && drm_fd >= 0) {
		surf->timeline = wyo_drm_syncobj_timeline_create(drm_fd);
		if (surf->timeline == NULL) {
			finish_drm_surface(surf);
			fprintf(stderr, "Failed to create DRM syncobj timeline");
			return false;
		}
	}

	surf->renderer = renderer;

	return true;
}

struct wlr_buffer *drm_surface_blit(struct wlr_drm_surface *surf,
		struct wlr_buffer *buffer,
		struct wlr_drm_syncobj_timeline *wait_timeline, uint64_t wait_point) {
	struct wlr_renderer *renderer = surf->renderer->wlr_rend;

	if (surf->swapchain->width != buffer->width ||
			surf->swapchain->height != buffer->height) {
		fprintf(stderr, "Surface size doesn't match buffer size");
		return NULL;
	}

	struct wlr_texture *tex = wyo_texture_from_buffer(renderer, buffer);
	if (tex == NULL) {
		fprintf(stderr, "Failed to import source buffer into multi-GPU renderer");
		return NULL;
	}

	struct wlr_buffer *dst = wyo_swapchain_acquire(surf->swapchain);
	if (!dst) {
		fprintf(stderr, "Failed to acquire multi-GPU swapchain buffer");
		goto error_tex;
	}

	surf->point++;
	const struct wlr_buffer_pass_options pass_options = {
		.signal_timeline = surf->timeline,
		.signal_point = surf->point,
	};
	struct wlr_render_pass *pass = wyo_renderer_begin_buffer_pass(renderer, dst, &pass_options);
	if (pass == NULL) {
		fprintf(stderr, "Failed to begin render pass with multi-GPU destination buffer");
		goto error_dst;
	}

	wyo_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
		.texture = tex,
		.blend_mode = WLR_RENDER_BLEND_MODE_NONE,
		.wait_timeline = wait_timeline,
		.wait_point = wait_point,
	});
	if (!wyo_render_pass_submit(pass)) {
		fprintf(stderr, "Failed to submit multi-GPU render pass");
		goto error_dst;
	}

	wyo_texture_destroy(tex);

	return dst;

error_dst:
	wyo_buffer_unlock(dst);
error_tex:
	wyo_texture_destroy(tex);
	return NULL;
}

bool drm_plane_pick_render_format(struct wlr_drm_plane *plane,
		struct wlr_drm_format *fmt, struct wlr_drm_renderer *renderer) {
	const struct wlr_drm_format_set *render_formats =
		wyo_renderer_get_render_formats(renderer->wlr_rend);
	if (render_formats == NULL) {
		fprintf(stderr, "Failed to get render formats");
		return false;
	}

	const struct wlr_drm_format_set *plane_formats = &plane->formats;

	uint32_t format = DRM_FORMAT_ARGB8888;
	if (!wyo_drm_format_set_get(&plane->formats, format)) {
		const struct wlr_pixel_format_info *format_info =
			drm_get_pixel_format_info(format);
		assert(format_info != NULL &&
			format_info->opaque_substitute != DRM_FORMAT_INVALID);
		format = format_info->opaque_substitute;
	}

	const struct wlr_drm_format *render_format =
		wyo_drm_format_set_get(render_formats, format);
	if (render_format == NULL) {
		fprintf(stderr, "Renderer doesn't support format 0x%"PRIX32, format);
		return false;
	}

	const struct wlr_drm_format *plane_format =
		wyo_drm_format_set_get(plane_formats, format);
	if (plane_format == NULL) {
		fprintf(stderr, "Plane %"PRIu32" doesn't support format 0x%"PRIX32,
			plane->id, format);
		return false;
	}

	if (!wyo_drm_format_intersect(fmt, plane_format, render_format)) {
		fprintf(stderr, "Failed to intersect plane and render "
			"modifiers for format 0x%"PRIX32, format);
		return false;
	}

	if (fmt->len == 0) {
		wyo_drm_format_finish(fmt);
		fprintf(stderr, "Failed to find matching plane and renderer modifiers");
		return false;
	}

	return true;
}

struct wlr_drm_backend *get_drm_backend_from_backend(
		struct wlr_backend *wlr_backend) {
	assert(wyo_backend_is_drm(wlr_backend));
	struct wlr_drm_backend *backend = wl_container_of(wlr_backend, backend, backend);
	return backend;
}

static bool backend_start_drmbe(struct wlr_backend *backend) {
	struct wlr_drm_backend *drm = get_drm_backend_from_backend(backend);
	scan_drm_connectors(drm, NULL);
	return true;
}

static void backend_destroy_drmbe(struct wlr_backend *backend) {
	if (!backend) {
		return;
	}

	struct wlr_drm_backend *drm = get_drm_backend_from_backend(backend);

	struct wlr_drm_connector *conn, *next;
	wl_list_for_each_safe(conn, next, &drm->connectors, link) {
		conn->crtc = NULL; // leave CRTCs on when shutting down
		destroy_drm_connector(conn);
	}

	struct wlr_drm_page_flip *page_flip, *page_flip_tmp;
	wl_list_for_each_safe(page_flip, page_flip_tmp, &drm->page_flips, link) {
		drm_page_flip_destroy(page_flip);
	}

	wyo_backend_finish(backend);

	wl_list_remove(&drm->session_destroy.link);
	wl_list_remove(&drm->session_active.link);
	wl_list_remove(&drm->parent_destroy.link);
	wl_list_remove(&drm->dev_change.link);
	wl_list_remove(&drm->dev_remove.link);

	if (drm->mgpu_renderer.wlr_rend) {
		wyo_drm_format_set_finish(&drm->mgpu_formats);
		finish_drm_renderer(&drm->mgpu_renderer);
	}

	finish_drm_resources(drm);

	struct wlr_drm_fb *fb, *fb_tmp;
	wl_list_for_each_safe(fb, fb_tmp, &drm->fbs, link) {
		drm_fb_destroy(fb);
	}

	free(drm->name);
	wyo_session_close_file(drm->session, drm->dev);
	wl_event_source_remove(drm->drm_event);
	free(drm);
}

static int backend_get_drm_fd_drmbe(struct wlr_backend *backend) {
	struct wlr_drm_backend *drm = get_drm_backend_from_backend(backend);
	return drm->fd;
}

static bool backend_test_drmbe(struct wlr_backend *backend,
		const struct wlr_backend_output_state *states, size_t states_len) {
	struct wlr_drm_backend *drm = get_drm_backend_from_backend(backend);
	return commit_drm_device(drm, states, states_len, true);
}

static bool backend_commit_drmbe(struct wlr_backend *backend,
		const struct wlr_backend_output_state *states, size_t states_len) {
	struct wlr_drm_backend *drm = get_drm_backend_from_backend(backend);
	return commit_drm_device(drm, states, states_len, false);
}

static const struct wlr_backend_impl backend_impl_drmbe = {
	.start = backend_start_drmbe,
	.destroy = backend_destroy_drmbe,
	.get_drm_fd = backend_get_drm_fd_drmbe,
	.test = backend_test_drmbe,
	.commit = backend_commit_drmbe,
};

bool wyo_backend_is_drm(struct wlr_backend *b) {
	return b->impl == &backend_impl_drmbe;
}

struct wlr_backend *wyo_drm_backend_get_parent(struct wlr_backend *backend) {
	struct wlr_drm_backend *drm = get_drm_backend_from_backend(backend);
	return drm->parent ? &drm->parent->backend : NULL;
}

static void handle_session_active_drmbe(struct wl_listener *listener, void *data) {
	struct wlr_drm_backend *drm =
		wl_container_of(listener, drm, session_active);
	struct wlr_session *session = drm->session;

	fprintf(stderr, "DRM FD %s", session->active ? "resumed" : "paused");

	if (!session->active) {
		// Disconnect any active connectors so that the client will modeset and
		// rerender when the session is activated again.
		struct wlr_drm_connector *conn;
		wl_list_for_each(conn, &drm->connectors, link) {
			if (conn->status == DRM_MODE_CONNECTED) {
				wyo_output_destroy(&conn->output);
			}
		}
		return;
	}

	scan_drm_connectors(drm, NULL);
}

static void handle_dev_change_drmbe(struct wl_listener *listener, void *data) {
	struct wlr_drm_backend *drm = wl_container_of(listener, drm, dev_change);
	struct wlr_device_change_event *change = data;

	if (!drm->session->active) {
		return;
	}

	switch (change->type) {
	case WLR_DEVICE_HOTPLUG:
		fprintf(stderr, "Received hotplug event for %s", drm->name);
		scan_drm_connectors(drm, &change->hotplug);
		break;
	case WLR_DEVICE_LEASE:
		fprintf(stderr, "Received lease event for %s", drm->name);
		scan_drm_leases(drm);
		break;
	default:
		fprintf(stderr, "Received unknown change event for %s", drm->name);
	}
}

static void handle_dev_remove_drmbe(struct wl_listener *listener, void *data) {
	struct wlr_drm_backend *drm = wl_container_of(listener, drm, dev_remove);

	fprintf(stderr, "Destroying DRM backend for %s", drm->name);
	backend_destroy_drmbe(&drm->backend);
}

static void handle_session_destroy_drmbe(struct wl_listener *listener, void *data) {
	struct wlr_drm_backend *drm =
		wl_container_of(listener, drm, session_destroy);
	backend_destroy_drmbe(&drm->backend);
}

static void handle_parent_destroy_drmbe(struct wl_listener *listener, void *data) {
	struct wlr_drm_backend *drm =
		wl_container_of(listener, drm, parent_destroy);
	backend_destroy_drmbe(&drm->backend);
}

static void sanitize_mgpu_modifiers_drmbe(struct wlr_drm_format_set *set) {
	for (size_t idx = 0; idx < set->len; idx++) {
		// Implicit modifiers are not well-defined across devices, so strip
		// them from all formats in multi-gpu scenarios.
		struct wlr_drm_format *fmt = &set->formats[idx];
		wyo_drm_format_set_remove(set, fmt->format, DRM_FORMAT_MOD_INVALID);
	}
}

static bool init_mgpu_renderer_drmbe(struct wlr_drm_backend *drm) {
	if (!init_drm_renderer(drm, &drm->mgpu_renderer)) {
		fprintf(stderr, "Failed to initialize mgpu blit renderer"
			", falling back to scanning out from primary GPU");

		for (uint32_t plane_idx = 0; plane_idx < drm->num_planes; plane_idx++) {
			struct wlr_drm_plane *plane = &drm->planes[plane_idx];
			sanitize_mgpu_modifiers_drmbe(&plane->formats);
		}
		return true;
	}

	// We'll perform a multi-GPU copy for all submitted buffers, we need
	// to be able to texture from them
	struct wlr_renderer *renderer = drm->mgpu_renderer.wlr_rend;
	const struct wlr_drm_format_set *texture_formats =
		wyo_renderer_get_texture_formats(renderer, WLR_BUFFER_CAP_DMABUF);
	if (texture_formats == NULL) {
		fprintf(stderr, "Failed to query renderer texture formats");
		return false;
	}

	wyo_drm_format_set_copy(&drm->mgpu_formats, texture_formats);
	sanitize_mgpu_modifiers_drmbe(&drm->mgpu_formats);
	drm->backend.features.timeline = drm->backend.features.timeline &&
		drm->mgpu_renderer.wlr_rend->features.timeline;
	return true;
}

struct wlr_backend *wyo_drm_backend_create(struct wlr_session *session,
		struct wlr_device *dev, struct wlr_backend *parent) {
	assert(session && dev);
	assert(!parent || wyo_backend_is_drm(parent));

	char *name = drmGetDeviceNameFromFd2(dev->fd);
	if (name == NULL) {
		fprintf(stderr, "drmGetDeviceNameFromFd2() failed");
		return NULL;
	}

	drmVersion *version = drmGetVersion(dev->fd);
	if (version == NULL) {
		fprintf(stderr, "drmGetVersion() failed");
		free(name);
		return NULL;
	}
	fprintf(stderr, "Initializing DRM backend for %s (%s)", name, version->name);
	drmFreeVersion(version);

	struct wlr_drm_backend *drm = calloc(1, sizeof(*drm));
	if (!drm) {
		fprintf(stderr, "Allocation failed");
		return NULL;
	}
	wyo_backend_init(&drm->backend, &backend_impl_drmbe);

	drm->backend.buffer_caps = WLR_BUFFER_CAP_DMABUF;

	drm->session = session;
	wl_list_init(&drm->fbs);
	wl_list_init(&drm->connectors);
	wl_list_init(&drm->page_flips);

	drm->dev = dev;
	drm->fd = dev->fd;
	drm->name = name;

	if (parent != NULL) {
		drm->parent = get_drm_backend_from_backend(parent);

		drm->parent_destroy.notify = handle_parent_destroy_drmbe;
		wl_signal_add(&parent->events.destroy, &drm->parent_destroy);
	} else {
		wl_list_init(&drm->parent_destroy.link);
	}

	drm->dev_change.notify = handle_dev_change_drmbe;
	wl_signal_add(&dev->events.change, &drm->dev_change);

	drm->dev_remove.notify = handle_dev_remove_drmbe;
	wl_signal_add(&dev->events.remove, &drm->dev_remove);

	drm->drm_event = wl_event_loop_add_fd(session->event_loop, drm->fd,
		WL_EVENT_READABLE, handle_drm_event, drm);
	if (!drm->drm_event) {
		fprintf(stderr, "Failed to create DRM event source");
		goto error_fd;
	}

	drm->session_active.notify = handle_session_active_drmbe;
	wl_signal_add(&session->events.active, &drm->session_active);

	if (!check_drm_features(drm)) {
		goto error_event;
	}

	if (!init_drm_resources(drm)) {
		goto error_event;
	}

	if (drm->parent && !init_mgpu_renderer_drmbe(drm)) {
		goto error_mgpu_renderer;
	}

	drm->session_destroy.notify = handle_session_destroy_drmbe;
	wl_signal_add(&session->events.destroy, &drm->session_destroy);

	return &drm->backend;

error_mgpu_renderer:
	finish_drm_renderer(&drm->mgpu_renderer);
	finish_drm_resources(drm);
error_event:
	wl_list_remove(&drm->session_active.link);
	wl_event_source_remove(drm->drm_event);
error_fd:
	wl_list_remove(&drm->dev_remove.link);
	wl_list_remove(&drm->dev_change.link);
	wl_list_remove(&drm->parent_destroy.link);
	wyo_session_close_file(drm->session, dev);
	free(drm->name);
	free(drm);
	return NULL;
}

static void drm_backend_monitor_destroy_drmmon(struct wyo_drm_backend_monitor* monitor) {
	wl_list_remove(&monitor->session_add_drm_card.link);
	wl_list_remove(&monitor->session_destroy.link);
	wl_list_remove(&monitor->primary_drm_destroy.link);
	wl_list_remove(&monitor->multi_destroy.link);
	free(monitor);
}

static void handle_add_drm_card_drmmon(struct wl_listener *listener, void *data) {
	struct wlr_session_add_event *event = data;
	struct wyo_drm_backend_monitor *backend_monitor =
		wl_container_of(listener, backend_monitor, session_add_drm_card);

	struct wlr_device *dev =
		session_open_if_kms(backend_monitor->session, event->path);
	if (!dev) {
		fprintf(stderr, "Unable to open %s as DRM device", event->path);
		return;
	}

	fprintf(stderr, "Creating DRM backend for %s after hotplug", event->path);
	struct wlr_backend *child_drm = wyo_drm_backend_create(backend_monitor->session,
		dev, backend_monitor->primary_drm);
	if (!child_drm) {
		fprintf(stderr, "Failed to create DRM backend after hotplug");
		return;
	}

	if (!wyo_multi_backend_add(backend_monitor->multi, child_drm)) {
		fprintf(stderr, "Failed to add new drm backend to multi backend");
		wlr_backend_destroy(child_drm);
		return;
	}

	if (!wyo_backend_start(child_drm)) {
		fprintf(stderr, "Failed to start new child DRM backend");
		wlr_backend_destroy(child_drm);
	}
}

static void handle_session_destroy_drmmon(struct wl_listener *listener, void *data) {
	struct wyo_drm_backend_monitor *backend_monitor =
		wl_container_of(listener, backend_monitor, session_destroy);
	drm_backend_monitor_destroy_drmmon(backend_monitor);
}

static void handle_primary_drm_destroy_drmmon(struct wl_listener *listener, void *data) {
	struct wyo_drm_backend_monitor *backend_monitor =
		wl_container_of(listener, backend_monitor, primary_drm_destroy);
	drm_backend_monitor_destroy_drmmon(backend_monitor);
}

static void handle_multi_destroy_drmmon(struct wl_listener *listener, void *data) {
	struct wyo_drm_backend_monitor *backend_monitor =
		wl_container_of(listener, backend_monitor, multi_destroy);
	drm_backend_monitor_destroy_drmmon(backend_monitor);
}

struct wyo_drm_backend_monitor *drm_backend_monitor_create(
		struct wlr_backend *multi, struct wlr_backend *primary_drm,
		struct wlr_session *session) {
	struct wyo_drm_backend_monitor *monitor = calloc(1, sizeof(*monitor));
	if (!monitor) {
		fprintf(stderr, "Allocation failed");
		return NULL;
	}

	monitor->multi = multi;
	monitor->primary_drm = primary_drm;
	monitor->session = session;

	monitor->session_add_drm_card.notify = handle_add_drm_card_drmmon;
	wl_signal_add(&session->events.add_drm_card, &monitor->session_add_drm_card);

	monitor->session_destroy.notify = handle_session_destroy_drmmon;
	wl_signal_add(&session->events.destroy, &monitor->session_destroy);

	monitor->primary_drm_destroy.notify = handle_primary_drm_destroy_drmmon;
	wl_signal_add(&primary_drm->events.destroy, &monitor->primary_drm_destroy);

	monitor->multi_destroy.notify = handle_multi_destroy_drmmon;
	wl_signal_add(&multi->events.destroy, &monitor->multi_destroy);

	return monitor;
}

#pragma GCC diagnostic pop

/* PNP manufacturer table, generated from /usr/share/hwdata/pnp.ids (same scheme as wlroots gen_pnpids.sh). */
#define PNP_ID(a, b, c) ((a & 0x1f) << 10) | ((b & 0x1f) << 5) | (c & 0x1f)
const char *get_pnp_manufacturer(const char code[static 3]) {
	switch (PNP_ID(code[0], code[1], code[2])) {
	case PNP_ID('A', 'A', 'A'): return "Avolites Ltd";
	case PNP_ID('A', 'A', 'E'): return "Anatek Electronics Inc.";
	case PNP_ID('A', 'A', 'M'): return "Aava Mobile Oy";
	case PNP_ID('A', 'A', 'N'): return "AAEON Technology Inc.";
	case PNP_ID('A', 'A', 'T'): return "Ann Arbor Technologies";
	case PNP_ID('A', 'B', 'A'): return "ABBAHOME INC.";
	case PNP_ID('A', 'B', 'C'): return "AboCom System Inc.";
	case PNP_ID('A', 'B', 'D'): return "Allen Bradley Company";
	case PNP_ID('A', 'B', 'E'): return "Alcatel Bell";
	case PNP_ID('A', 'B', 'O'): return "D-Link Systems Inc";
	case PNP_ID('A', 'B', 'S'): return "Abaco Systems, Inc.";
	case PNP_ID('A', 'B', 'T'): return "Anchor Bay Technologies, Inc.";
	case PNP_ID('A', 'B', 'V'): return "Advanced Research Technology";
	case PNP_ID('A', 'C', 'A'): return "Ariel Corporation";
	case PNP_ID('A', 'C', 'B'): return "Aculab Ltd";
	case PNP_ID('A', 'C', 'C'): return "Accton Technology Corporation";
	case PNP_ID('A', 'C', 'D'): return "AWETA BV";
	case PNP_ID('A', 'C', 'E'): return "Actek Engineering Pty Ltd";
	case PNP_ID('A', 'C', 'G'): return "A&R Cambridge Ltd.";
	case PNP_ID('A', 'C', 'H'): return "Archtek Telecom Corporation";
	case PNP_ID('A', 'C', 'I'): return "Ancor Communications Inc";
	case PNP_ID('A', 'C', 'K'): return "Acksys";
	case PNP_ID('A', 'C', 'L'): return "Apricot Computers";
	case PNP_ID('A', 'C', 'M'): return "Acroloop Motion Control Systems Inc";
	case PNP_ID('A', 'C', 'O'): return "Allion Computer Inc.";
	case PNP_ID('A', 'C', 'P'): return "Aspen Tech Inc";
	case PNP_ID('A', 'C', 'R'): return "Acer Technologies";
	case PNP_ID('A', 'C', 'S'): return "Altos Computer Systems";
	case PNP_ID('A', 'C', 'T'): return "Applied Creative Technology";
	case PNP_ID('A', 'C', 'U'): return "Acculogic";
	case PNP_ID('A', 'C', 'V'): return "ActivCard S.A";
	case PNP_ID('A', 'D', 'A'): return "Addi-Data GmbH";
	case PNP_ID('A', 'D', 'B'): return "Aldebbaron";
	case PNP_ID('A', 'D', 'C'): return "Acnhor Datacomm";
	case PNP_ID('A', 'D', 'D'): return "Advanced Peripheral Devices Inc";
	case PNP_ID('A', 'D', 'E'): return "Arithmos, Inc.";
	case PNP_ID('A', 'D', 'G'): return "Airdrop Gaming LLC";
	case PNP_ID('A', 'D', 'H'): return "Aerodata Holdings Ltd";
	case PNP_ID('A', 'D', 'I'): return "ADI Systems Inc";
	case PNP_ID('A', 'D', 'K'): return "Adtek System Science Company Ltd";
	case PNP_ID('A', 'D', 'L'): return "ASTRA Security Products Ltd";
	case PNP_ID('A', 'D', 'M'): return "Ad Lib MultiMedia Inc";
	case PNP_ID('A', 'D', 'N'): return "Analog & Digital Devices Tel. Inc";
	case PNP_ID('A', 'D', 'P'): return "Adaptec Inc";
	case PNP_ID('A', 'D', 'R'): return "Nasa Ames Research Center";
	case PNP_ID('A', 'D', 'S'): return "Analog Devices Inc";
	case PNP_ID('A', 'D', 'T'): return "Adtek";
	case PNP_ID('A', 'D', 'V'): return "Advanced Micro Devices Inc";
	case PNP_ID('A', 'D', 'X'): return "Adax Inc";
	case PNP_ID('A', 'D', 'Z'): return "ADDER TECHNOLOGY LTD";
	case PNP_ID('A', 'E', 'C'): return "Antex Electronics Corporation";
	case PNP_ID('A', 'E', 'D'): return "Advanced Electronic Designs, Inc.";
	case PNP_ID('A', 'E', 'I'): return "Actiontec Electric Inc";
	case PNP_ID('A', 'E', 'J'): return "Alpha Electronics Company";
	case PNP_ID('A', 'E', 'M'): return "ASEM S.p.A.";
	case PNP_ID('A', 'E', 'N'): return "Avencall";
	case PNP_ID('A', 'E', 'P'): return "Aetas Peripheral International";
	case PNP_ID('A', 'E', 'T'): return "Aethra Telecomunicazioni S.r.l.";
	case PNP_ID('A', 'F', 'A'): return "Alfa Inc";
	case PNP_ID('A', 'G', 'C'): return "Beijing Aerospace Golden Card Electronic Engineering Co.,Ltd.";
	case PNP_ID('A', 'G', 'I'): return "Artish Graphics Inc";
	case PNP_ID('A', 'G', 'L'): return "Argolis";
	case PNP_ID('A', 'G', 'M'): return "Advan Int'l Corporation";
	case PNP_ID('A', 'G', 'O'): return "AlgolTek, Inc.";
	case PNP_ID('A', 'G', 'T'): return "Agilent Technologies";
	case PNP_ID('A', 'H', 'C'): return "Advantech Co., Ltd.";
	case PNP_ID('A', 'H', 'Q'): return "Astro HQ LLC";
	case PNP_ID('A', 'H', 'S'): return "Beijing AnHeng SecoTech Information Technology Co., Ltd.";
	case PNP_ID('A', 'I', 'C'): return "Arnos Insturments & Computer Systems";
	case PNP_ID('A', 'I', 'E'): return "Altmann Industrieelektronik";
	case PNP_ID('A', 'I', 'I'): return "Amptron International Inc.";
	case PNP_ID('A', 'I', 'K'): return "Dongguan Alllike Electronics Co., Ltd.";
	case PNP_ID('A', 'I', 'L'): return "Altos India Ltd";
	case PNP_ID('A', 'I', 'M'): return "AIMS Lab Inc";
	case PNP_ID('A', 'I', 'R'): return "Advanced Integ. Research Inc";
	case PNP_ID('A', 'I', 'S'): return "Alien Internet Services";
	case PNP_ID('A', 'I', 'W'): return "Aiwa Company Ltd";
	case PNP_ID('A', 'I', 'X'): return "ALTINEX, INC.";
	case PNP_ID('A', 'J', 'A'): return "AJA Video Systems, Inc.";
	case PNP_ID('A', 'K', 'B'): return "Akebia Ltd";
	case PNP_ID('A', 'K', 'E'): return "AKAMI Electric Co.,Ltd";
	case PNP_ID('A', 'K', 'I'): return "AKIA Corporation";
	case PNP_ID('A', 'K', 'L'): return "AMiT Ltd";
	case PNP_ID('A', 'K', 'M'): return "Asahi Kasei Microsystems Company Ltd";
	case PNP_ID('A', 'K', 'P'): return "Atom Komplex Prylad";
	case PNP_ID('A', 'K', 'R'): return "Anker Innovations Limited";
	case PNP_ID('A', 'K', 'Y'): return "Askey Computer Corporation";
	case PNP_ID('A', 'L', 'A'): return "Alacron Inc";
	case PNP_ID('A', 'L', 'C'): return "Altec Corporation";
	case PNP_ID('A', 'L', 'D'): return "In4S Inc";
	case PNP_ID('A', 'L', 'E'): return "Alenco BV";
	case PNP_ID('A', 'L', 'G'): return "Realtek Semiconductor Corp.";
	case PNP_ID('A', 'L', 'H'): return "AL Systems";
	case PNP_ID('A', 'L', 'I'): return "Acer Labs";
	case PNP_ID('A', 'L', 'J'): return "Altec Lansing";
	case PNP_ID('A', 'L', 'K'): return "Acrolink Inc";
	case PNP_ID('A', 'L', 'L'): return "Alliance Semiconductor Corporation";
	case PNP_ID('A', 'L', 'M'): return "Acutec Ltd.";
	case PNP_ID('A', 'L', 'N'): return "Alana Technologies";
	case PNP_ID('A', 'L', 'O'): return "Algolith Inc.";
	case PNP_ID('A', 'L', 'P'): return "ALPS ALPINE CO., LTD.";
	case PNP_ID('A', 'L', 'R'): return "Advanced Logic";
	case PNP_ID('A', 'L', 'S'): return "Avance Logic Inc";
	case PNP_ID('A', 'L', 'T'): return "Altra";
	case PNP_ID('A', 'L', 'V'): return "AlphaView LCD";
	case PNP_ID('A', 'L', 'X'): return "ALEXON Co.,Ltd.";
	case PNP_ID('A', 'M', 'A'): return "Asia Microelectronic Development Inc";
	case PNP_ID('A', 'M', 'B'): return "Ambient Technologies, Inc.";
	case PNP_ID('A', 'M', 'C'): return "Attachmate Corporation";
	case PNP_ID('A', 'M', 'D'): return "Amdek Corporation";
	case PNP_ID('A', 'M', 'I'): return "American Megatrends Inc";
	case PNP_ID('A', 'M', 'L'): return "Anderson Multimedia Communications (HK) Limited";
	case PNP_ID('A', 'M', 'N'): return "Amimon LTD.";
	case PNP_ID('A', 'M', 'O'): return "Amino Technologies PLC and Amino Communications Limited";
	case PNP_ID('A', 'M', 'P'): return "AMP Inc";
	case PNP_ID('A', 'M', 'R'): return "AmTRAN Technology Co., Ltd.";
	case PNP_ID('A', 'M', 'S'): return "ARMSTEL, Inc.";
	case PNP_ID('A', 'M', 'T'): return "AMT International Industry";
	case PNP_ID('A', 'M', 'X'): return "AMX LLC";
	case PNP_ID('A', 'N', 'A'): return "Anakron";
	case PNP_ID('A', 'N', 'C'): return "Ancot";
	case PNP_ID('A', 'N', 'D'): return "Adtran Inc";
	case PNP_ID('A', 'N', 'I'): return "Anigma Inc";
	case PNP_ID('A', 'N', 'K'): return "Anko Electronic Company Ltd";
	case PNP_ID('A', 'N', 'L'): return "Analogix Semiconductor, Inc";
	case PNP_ID('A', 'N', 'O'): return "Anorad Corporation";
	case PNP_ID('A', 'N', 'P'): return "Andrew Network Production";
	case PNP_ID('A', 'N', 'R'): return "ANR Ltd";
	case PNP_ID('A', 'N', 'S'): return "Ansel Communication Company";
	case PNP_ID('A', 'N', 'T'): return "Ace CAD Enterprise Company Ltd";
	case PNP_ID('A', 'N', 'V'): return "Beijing ANTVR Technology Co., Ltd.";
	case PNP_ID('A', 'N', 'W'): return "Analog Way SAS";
	case PNP_ID('A', 'N', 'X'): return "Acer Netxus Inc";
	case PNP_ID('A', 'O', 'A'): return "AOpen Inc.";
	case PNP_ID('A', 'O', 'E'): return "Advanced Optics Electronics, Inc.";
	case PNP_ID('A', 'O', 'L'): return "America OnLine";
	case PNP_ID('A', 'O', 'T'): return "Alcatel";
	case PNP_ID('A', 'P', 'C'): return "American Power Conversion";
	case PNP_ID('A', 'P', 'D'): return "AppliAdata";
	case PNP_ID('A', 'P', 'E'): return "ALPS ALPINE CO., LTD.";
	case PNP_ID('A', 'P', 'G'): return "Horner Electric Inc";
	case PNP_ID('A', 'P', 'I'): return "A Plus Info Corporation";
	case PNP_ID('A', 'P', 'L'): return "Aplicom Oy";
	case PNP_ID('A', 'P', 'M'): return "Applied Memory Tech";
	case PNP_ID('A', 'P', 'N'): return "Appian Tech Inc";
	case PNP_ID('A', 'P', 'P'): return "Apple Computer Inc";
	case PNP_ID('A', 'P', 'R'): return "Aprilia s.p.a.";
	case PNP_ID('A', 'P', 'S'): return "Autologic Inc";
	case PNP_ID('A', 'P', 'T'): return "Audio Processing Technology  Ltd";
	case PNP_ID('A', 'P', 'V'): return "A+V Link";
	case PNP_ID('A', 'P', 'X'): return "AP Designs Ltd";
	case PNP_ID('A', 'R', 'C'): return "Alta Research Corporation";
	case PNP_ID('A', 'R', 'D'): return "AREC Inc.";
	case PNP_ID('A', 'R', 'E'): return "ICET S.p.A.";
	case PNP_ID('A', 'R', 'G'): return "Argus Electronics Co., LTD";
	case PNP_ID('A', 'R', 'I'): return "Argosy Research Inc";
	case PNP_ID('A', 'R', 'K'): return "Ark Logic Inc";
	case PNP_ID('A', 'R', 'L'): return "Arlotto Comnet Inc";
	case PNP_ID('A', 'R', 'M'): return "Arima";
	case PNP_ID('A', 'R', 'O'): return "Poso International B.V.";
	case PNP_ID('A', 'R', 'R'): return "ARRIS Group, Inc.";
	case PNP_ID('A', 'R', 'S'): return "Arescom Inc";
	case PNP_ID('A', 'R', 'T'): return "Corion Industrial Corporation";
	case PNP_ID('A', 'S', 'C'): return "Ascom Strategic Technology Unit";
	case PNP_ID('A', 'S', 'D'): return "USC Information Sciences Institute";
	case PNP_ID('A', 'S', 'E'): return "AseV Display Labs";
	case PNP_ID('A', 'S', 'H'): return "Ashton Bentley Concepts";
	case PNP_ID('A', 'S', 'I'): return "Ahead Systems";
	case PNP_ID('A', 'S', 'K'): return "Ask A/S";
	case PNP_ID('A', 'S', 'L'): return "AccuScene Corporation Ltd";
	case PNP_ID('A', 'S', 'M'): return "ASEM S.p.A.";
	case PNP_ID('A', 'S', 'N'): return "Asante Tech Inc";
	case PNP_ID('A', 'S', 'P'): return "ASP Microelectronics Ltd";
	case PNP_ID('A', 'S', 'T'): return "AST Research Inc";
	case PNP_ID('A', 'S', 'U'): return "Asuscom Network Inc";
	case PNP_ID('A', 'S', 'X'): return "AudioScience";
	case PNP_ID('A', 'S', 'Y'): return "Rockwell Collins / Airshow Systems";
	case PNP_ID('A', 'T', 'A'): return "Allied Telesyn International (Asia) Pte Ltd";
	case PNP_ID('A', 'T', 'C'): return "Ably-Tech Corporation";
	case PNP_ID('A', 'T', 'D'): return "Alpha Telecom Inc";
	case PNP_ID('A', 'T', 'E'): return "Innovate Ltd";
	case PNP_ID('A', 'T', 'H'): return "Athena Informatica S.R.L.";
	case PNP_ID('A', 'T', 'I'): return "Allied Telesis KK";
	case PNP_ID('A', 'T', 'J'): return "ArchiTek Corporation";
	case PNP_ID('A', 'T', 'K'): return "Allied Telesyn Int'l";
	case PNP_ID('A', 'T', 'L'): return "Arcus Technology Ltd";
	case PNP_ID('A', 'T', 'M'): return "ATM Ltd";
	case PNP_ID('A', 'T', 'N'): return "Athena Smartcard Solutions Ltd.";
	case PNP_ID('A', 'T', 'O'): return "ASTRO DESIGN, INC.";
	case PNP_ID('A', 'T', 'P'): return "Alpha-Top Corporation";
	case PNP_ID('A', 'T', 'T'): return "AT&T";
	case PNP_ID('A', 'T', 'U'): return "Avocor Technologies USA, Inc";
	case PNP_ID('A', 'T', 'V'): return "Office Depot, Inc.";
	case PNP_ID('A', 'T', 'X'): return "Athenix Corporation";
	case PNP_ID('A', 'U', 'D'): return "AudioControl";
	case PNP_ID('A', 'U', 'G'): return "August Home, Inc.";
	case PNP_ID('A', 'U', 'I'): return "ALPS ALPINE CO., LTD.";
	case PNP_ID('A', 'U', 'O'): return "AU Optronics";
	case PNP_ID('A', 'U', 'R'): return "Aureal Semiconductor";
	case PNP_ID('A', 'U', 'S'): return "ASUSTek COMPUTER INC";
	case PNP_ID('A', 'U', 'T'): return "Autotime Corporation";
	case PNP_ID('A', 'U', 'V'): return "Auvidea GmbH";
	case PNP_ID('A', 'V', 'A'): return "Avaya Communication";
	case PNP_ID('A', 'V', 'C'): return "Auravision Corporation";
	case PNP_ID('A', 'V', 'D'): return "Avid Electronics Corporation";
	case PNP_ID('A', 'V', 'E'): return "Add Value Enterpises (Asia) Pte Ltd";
	case PNP_ID('A', 'V', 'G'): return "Avegant Corporation";
	case PNP_ID('A', 'V', 'I'): return "Nippon Avionics Co.,Ltd";
	case PNP_ID('A', 'V', 'J'): return "Atelier Vision Corporation";
	case PNP_ID('A', 'V', 'L'): return "Avalue Technology Inc.";
	case PNP_ID('A', 'V', 'M'): return "AVM GmbH";
	case PNP_ID('A', 'V', 'N'): return "Advance Computer Corporation";
	case PNP_ID('A', 'V', 'O'): return "Avocent Corporation";
	case PNP_ID('A', 'V', 'R'): return "AVer Information Inc.";
	case PNP_ID('A', 'V', 'S'): return "Avatron Software Inc.";
	case PNP_ID('A', 'V', 'T'): return "Avtek (Electronics) Pty Ltd";
	case PNP_ID('A', 'V', 'V'): return "SBS Technologies (Canada), Inc. (was Avvida Systems, Inc.)";
	case PNP_ID('A', 'V', 'X'): return "A/Vaux Electronics";
	case PNP_ID('A', 'W', 'C'): return "Access Works Comm Inc";
	case PNP_ID('A', 'W', 'L'): return "Aironet Wireless Communications, Inc";
	case PNP_ID('A', 'W', 'S'): return "Wave Systems";
	case PNP_ID('A', 'X', 'B'): return "Adrienne Electronics Corporation";
	case PNP_ID('A', 'X', 'C'): return "AXIOMTEK CO., LTD.";
	case PNP_ID('A', 'X', 'E'): return "Axell Corporation";
	case PNP_ID('A', 'X', 'I'): return "American Magnetics";
	case PNP_ID('A', 'X', 'L'): return "Axel";
	case PNP_ID('A', 'X', 'O'): return "Axonic Labs LLC";
	case PNP_ID('A', 'X', 'P'): return "American Express";
	case PNP_ID('A', 'X', 'T'): return "Axtend Technologies Inc";
	case PNP_ID('A', 'X', 'X'): return "Axxon Computer Corporation";
	case PNP_ID('A', 'X', 'Y'): return "AXYZ Automation Services, Inc";
	case PNP_ID('A', 'Y', 'D'): return "Aydin Displays";
	case PNP_ID('A', 'Y', 'R'): return "Airlib, Inc";
	case PNP_ID('A', 'Z', 'H'): return "Shenzhen three Connaught Information Technology Co., Ltd. (3nod Group)";
	case PNP_ID('A', 'Z', 'M'): return "AZ Middelheim - Radiotherapy";
	case PNP_ID('A', 'Z', 'T'): return "Aztech Systems Ltd";
	case PNP_ID('B', 'A', 'C'): return "Biometric Access Corporation";
	case PNP_ID('B', 'A', 'N'): return "Banyan";
	case PNP_ID('B', 'B', 'B'): return "an-najah university";
	case PNP_ID('B', 'B', 'H'): return "B&Bh";
	case PNP_ID('B', 'B', 'L'): return "Brain Boxes Limited";
	case PNP_ID('B', 'B', 'V'): return "BlueBox Video Limited";
	case PNP_ID('B', 'B', 'X'): return "Black Box Corporation";
	case PNP_ID('B', 'C', 'C'): return "Beaver Computer Corporaton";
	case PNP_ID('B', 'C', 'D'): return "Barco GmbH";
	case PNP_ID('B', 'C', 'I'): return "Broadata Communications Inc.";
	case PNP_ID('B', 'C', 'K'): return "Beck GmbH & Co. Elektronik Bauelemente KG";
	case PNP_ID('B', 'C', 'M'): return "Broadcom";
	case PNP_ID('B', 'C', 'Q'): return "Deutsche Telekom Berkom GmbH";
	case PNP_ID('B', 'C', 'S'): return "Booria CAD/CAM systems";
	case PNP_ID('B', 'D', 'O'): return "Brahler ICS";
	case PNP_ID('B', 'D', 'R'): return "Blonder Tongue Labs, Inc.";
	case PNP_ID('B', 'D', 'S'): return "Barco Display Systems";
	case PNP_ID('B', 'E', 'C'): return "Beckhoff Automation";
	case PNP_ID('B', 'E', 'I'): return "Beckworth Enterprises Inc";
	case PNP_ID('B', 'E', 'K'): return "Beko Elektronik A.S.";
	case PNP_ID('B', 'E', 'L'): return "Beltronic Industrieelektronik GmbH";
	case PNP_ID('B', 'E', 'O'): return "Baug & Olufsen";
	case PNP_ID('B', 'F', 'E'): return "B.F. Engineering Corporation";
	case PNP_ID('B', 'F', 'T'): return "Barnfind Technologies";
	case PNP_ID('B', 'G', 'B'): return "Barco Graphics N.V";
	case PNP_ID('B', 'G', 'T'): return "Budzetron Inc";
	case PNP_ID('B', 'H', 'Z'): return "BitHeadz, Inc.";
	case PNP_ID('B', 'I', 'A'): return "Biamp Systems Corporation";
	case PNP_ID('B', 'I', 'C'): return "Big Island Communications";
	case PNP_ID('B', 'I', 'G'): return "Bigscreen, Inc.";
	case PNP_ID('B', 'I', 'I'): return "Boeckeler Instruments Inc";
	case PNP_ID('B', 'I', 'L'): return "Billion Electric Company Ltd";
	case PNP_ID('B', 'I', 'O'): return "BioLink Technologies International, Inc.";
	case PNP_ID('B', 'I', 'T'): return "Bit 3 Computer";
	case PNP_ID('B', 'L', 'D'): return "BILD INNOVATIVE TECHNOLOGY LLC";
	case PNP_ID('B', 'L', 'I'): return "Busicom";
	case PNP_ID('B', 'L', 'N'): return "BioLink Technologies";
	case PNP_ID('B', 'L', 'P'): return "Bloomberg L.P.";
	case PNP_ID('B', 'M', 'D'): return "Blackmagic Design";
	case PNP_ID('B', 'M', 'I'): return "Benson Medical Instruments Company";
	case PNP_ID('B', 'M', 'L'): return "BIOMED Lab";
	case PNP_ID('B', 'M', 'S'): return "BIOMEDISYS";
	case PNP_ID('B', 'N', 'E'): return "Bull AB";
	case PNP_ID('B', 'N', 'K'): return "Banksia Tech Pty Ltd";
	case PNP_ID('B', 'N', 'O'): return "Bang & Olufsen";
	case PNP_ID('B', 'N', 'S'): return "Boulder Nonlinear Systems";
	case PNP_ID('B', 'O', 'B'): return "Rainy Orchard";
	case PNP_ID('B', 'O', 'E'): return "BOE";
	case PNP_ID('B', 'O', 'I'): return "NINGBO BOIGLE DIGITAL TECHNOLOGY CO.,LTD";
	case PNP_ID('B', 'O', 'S'): return "BOS";
	case PNP_ID('B', 'P', 'D'): return "Micro Solutions, Inc.";
	case PNP_ID('B', 'P', 'S'): return "Barco, N.V.";
	case PNP_ID('B', 'P', 'U'): return "Best Power";
	case PNP_ID('B', 'R', 'A'): return "Braemac Pty Ltd";
	case PNP_ID('B', 'R', 'C'): return "BARC";
	case PNP_ID('B', 'R', 'G'): return "Bridge Information Co., Ltd";
	case PNP_ID('B', 'R', 'I'): return "Boca Research Inc";
	case PNP_ID('B', 'R', 'L'): return "Brainlab AG";
	case PNP_ID('B', 'R', 'M'): return "Braemar Inc";
	case PNP_ID('B', 'R', 'O'): return "BROTHER INDUSTRIES,LTD.";
	case PNP_ID('B', 'S', 'E'): return "Bose Corporation";
	case PNP_ID('B', 'S', 'G'): return "Robert Bosch GmbH";
	case PNP_ID('B', 'S', 'L'): return "Biomedical Systems Laboratory";
	case PNP_ID('B', 'S', 'N'): return "BRIGHTSIGN, LLC";
	case PNP_ID('B', 'S', 'T'): return "BodySound Technologies, Inc.";
	case PNP_ID('B', 'T', 'C'): return "Bit 3 Computer";
	case PNP_ID('B', 'T', 'E'): return "Brilliant Technology";
	case PNP_ID('B', 'T', 'F'): return "Bitfield Oy";
	case PNP_ID('B', 'T', 'I'): return "BusTech Inc";
	case PNP_ID('B', 'T', 'O'): return "BioTao Ltd";
	case PNP_ID('B', 'U', 'F'): return "Yasuhiko Shirai Melco Inc";
	case PNP_ID('B', 'U', 'G'): return "B.U.G., Inc.";
	case PNP_ID('B', 'U', 'J'): return "ATI Tech Inc";
	case PNP_ID('B', 'U', 'L'): return "Bull";
	case PNP_ID('B', 'U', 'R'): return "B&R Industrial Automation GmbH";
	case PNP_ID('B', 'U', 'S'): return "BusTek";
	case PNP_ID('B', 'U', 'T'): return "21ST CENTURY ENTERTAINMENT";
	case PNP_ID('B', 'W', 'K'): return "Bitworks Inc.";
	case PNP_ID('B', 'X', 'E'): return "Buxco Electronics";
	case PNP_ID('B', 'Y', 'D'): return "byd:sign corporation";
	case PNP_ID('C', 'A', 'A'): return "Castles Automation Co., Ltd";
	case PNP_ID('C', 'A', 'C'): return "CA & F Elettronica";
	case PNP_ID('C', 'A', 'G'): return "CalComp";
	case PNP_ID('C', 'A', 'I'): return "Canon Inc.";
	case PNP_ID('C', 'A', 'L'): return "Acon";
	case PNP_ID('C', 'A', 'M'): return "Cambridge Audio";
	case PNP_ID('C', 'A', 'N'): return "Canopus Company Ltd";
	case PNP_ID('C', 'A', 'R'): return "Cardinal Company Ltd";
	case PNP_ID('C', 'A', 'S'): return "CASIO COMPUTER CO.,LTD";
	case PNP_ID('C', 'A', 'T'): return "Consultancy in Advanced Technology";
	case PNP_ID('C', 'A', 'V'): return "Cavium Networks, Inc";
	case PNP_ID('C', 'B', 'I'): return "ComputerBoards Inc";
	case PNP_ID('C', 'B', 'R'): return "Cebra Tech A/S";
	case PNP_ID('C', 'B', 'T'): return "Cabletime Ltd";
	case PNP_ID('C', 'B', 'X'): return "Cybex Computer Products Corporation";
	case PNP_ID('C', 'C', 'C'): return "C-Cube Microsystems";
	case PNP_ID('C', 'C', 'I'): return "Cache";
	case PNP_ID('C', 'C', 'J'): return "CONTEC CO.,LTD.";
	case PNP_ID('C', 'C', 'L'): return "CCL/ITRI";
	case PNP_ID('C', 'C', 'P'): return "Capetronic USA Inc";
	case PNP_ID('C', 'D', 'C'): return "Core Dynamics Corporation";
	case PNP_ID('C', 'D', 'D'): return "Convergent Data Devices";
	case PNP_ID('C', 'D', 'E'): return "Colin.de";
	case PNP_ID('C', 'D', 'G'): return "Christie Digital Systems Inc";
	case PNP_ID('C', 'D', 'I'): return "Concept Development Inc";
	case PNP_ID('C', 'D', 'K'): return "Cray Communications";
	case PNP_ID('C', 'D', 'N'): return "Codenoll Technical Corporation";
	case PNP_ID('C', 'D', 'P'): return "CalComp";
	case PNP_ID('C', 'D', 'S'): return "Computer Diagnostic Systems";
	case PNP_ID('C', 'D', 'T'): return "IBM Corporation";
	case PNP_ID('C', 'D', 'V'): return "Convergent Design Inc.";
	case PNP_ID('C', 'E', 'A'): return "Consumer Electronics Association";
	case PNP_ID('C', 'E', 'C'): return "Chicony Electronics Company Ltd";
	case PNP_ID('C', 'E', 'D'): return "Cambridge Electronic Design Ltd";
	case PNP_ID('C', 'E', 'F'): return "Cefar Digital Vision";
	case PNP_ID('C', 'E', 'I'): return "Crestron Electronics, Inc.";
	case PNP_ID('C', 'E', 'M'): return "MEC Electronics GmbH";
	case PNP_ID('C', 'E', 'N'): return "Centurion Technologies P/L";
	case PNP_ID('C', 'E', 'P'): return "C-DAC";
	case PNP_ID('C', 'E', 'R'): return "Ceronix";
	case PNP_ID('C', 'E', 'T'): return "TEC CORPORATION";
	case PNP_ID('C', 'F', 'G'): return "Atlantis";
	case PNP_ID('C', 'F', 'R'): return "Meta View, Inc.";
	case PNP_ID('C', 'G', 'A'): return "Chunghwa Picture Tubes, LTD";
	case PNP_ID('C', 'G', 'S'): return "Chyron Corp";
	case PNP_ID('C', 'G', 'T'): return "congatec AG";
	case PNP_ID('C', 'H', 'A'): return "Chase Research PLC";
	case PNP_ID('C', 'H', 'D'): return "ChangHong Electric Co.,Ltd";
	case PNP_ID('C', 'H', 'E'): return "Acer Inc";
	case PNP_ID('C', 'H', 'G'): return "Sichuan Changhong Electric CO, LTD.";
	case PNP_ID('C', 'H', 'I'): return "Chrontel Inc";
	case PNP_ID('C', 'H', 'L'): return "Chloride-R&D";
	case PNP_ID('C', 'H', 'M'): return "CHIC TECHNOLOGY CORP.";
	case PNP_ID('C', 'H', 'O'): return "Sichuang Changhong Corporation";
	case PNP_ID('C', 'H', 'P'): return "CH Products";
	case PNP_ID('C', 'H', 'R'): return "christmann informationstechnik + medien GmbH & Co. KG";
	case PNP_ID('C', 'H', 'S'): return "Agentur Chairos";
	case PNP_ID('C', 'H', 'T'): return "Chunghwa Picture Tubes,LTD.";
	case PNP_ID('C', 'H', 'Y'): return "Cherry GmbH";
	case PNP_ID('C', 'I', 'C'): return "Comm. Intelligence Corporation";
	case PNP_ID('C', 'I', 'D'): return "Indicates an identity defined by CTS/DID Standards other than EDID";
	case PNP_ID('C', 'I', 'E'): return "Convergent Engineering, Inc.";
	case PNP_ID('C', 'I', 'I'): return "Cromack Industries Inc";
	case PNP_ID('C', 'I', 'L'): return "Citicom Infotech Private Limited";
	case PNP_ID('C', 'I', 'N'): return "Citron GmbH";
	case PNP_ID('C', 'I', 'P'): return "Ciprico Inc";
	case PNP_ID('C', 'I', 'R'): return "Cirrus Logic Inc";
	case PNP_ID('C', 'I', 'S'): return "Cisco Systems Inc";
	case PNP_ID('C', 'I', 'T'): return "Citifax Limited";
	case PNP_ID('C', 'K', 'C'): return "The Concept Keyboard Company Ltd";
	case PNP_ID('C', 'K', 'J'): return "Carina System Co., Ltd.";
	case PNP_ID('C', 'L', 'A'): return "Clarion Company Ltd";
	case PNP_ID('C', 'L', 'D'): return "COMMAT L.t.d.";
	case PNP_ID('C', 'L', 'E'): return "Classe Audio";
	case PNP_ID('C', 'L', 'G'): return "CoreLogic";
	case PNP_ID('C', 'L', 'I'): return "Cirrus Logic Inc";
	case PNP_ID('C', 'L', 'M'): return "CrystaLake Multimedia";
	case PNP_ID('C', 'L', 'O'): return "Clone Computers";
	case PNP_ID('C', 'L', 'R'): return "Clover Electronics";
	case PNP_ID('C', 'L', 'T'): return "automated computer control systems";
	case PNP_ID('C', 'L', 'V'): return "Clevo Company";
	case PNP_ID('C', 'L', 'X'): return "CardLogix";
	case PNP_ID('C', 'M', 'C'): return "CMC Ltd";
	case PNP_ID('C', 'M', 'D'): return "Colorado MicroDisplay, Inc.";
	case PNP_ID('C', 'M', 'G'): return "Chenming Mold Ind. Corp.";
	case PNP_ID('C', 'M', 'I'): return "C-Media Electronics";
	case PNP_ID('C', 'M', 'K'): return "Comark LLC";
	case PNP_ID('C', 'M', 'M'): return "Comtime GmbH";
	case PNP_ID('C', 'M', 'N'): return "Chimei Innolux Corporation";
	case PNP_ID('C', 'M', 'O'): return "Chi Mei Optoelectronics corp.";
	case PNP_ID('C', 'M', 'R'): return "Cambridge Research Systems Ltd";
	case PNP_ID('C', 'M', 'S'): return "CompuMaster Srl";
	case PNP_ID('C', 'M', 'X'): return "Comex Electronics AB";
	case PNP_ID('C', 'N', 'B'): return "American Power Conversion";
	case PNP_ID('C', 'N', 'C'): return "Alvedon Computers Ltd";
	case PNP_ID('C', 'N', 'D'): return "Micro-Star Int'l Co., Ltd.";
	case PNP_ID('C', 'N', 'E'): return "Cine-tal";
	case PNP_ID('C', 'N', 'I'): return "Connect Int'l A/S";
	case PNP_ID('C', 'N', 'N'): return "Canon Inc";
	case PNP_ID('C', 'N', 'T'): return "COINT Multimedia Systems";
	case PNP_ID('C', 'O', 'B'): return "COBY Electronics Co., Ltd";
	case PNP_ID('C', 'O', 'D'): return "CODAN Pty. Ltd.";
	case PNP_ID('C', 'O', 'I'): return "Codec Inc.";
	case PNP_ID('C', 'O', 'L'): return "Rockwell Collins, Inc.";
	case PNP_ID('C', 'O', 'M'): return "Comtrol Corporation";
	case PNP_ID('C', 'O', 'N'): return "Contec Company Ltd";
	case PNP_ID('C', 'O', 'O'): return "coolux GmbH";
	case PNP_ID('C', 'O', 'R'): return "Corollary Inc";
	case PNP_ID('C', 'O', 'S'): return "CoStar Corporation";
	case PNP_ID('C', 'O', 'T'): return "Core Technology Inc";
	case PNP_ID('C', 'O', 'W'): return "Polycow Productions";
	case PNP_ID('C', 'O', 'X'): return "Comrex";
	case PNP_ID('C', 'P', 'C'): return "Ciprico Inc";
	case PNP_ID('C', 'P', 'D'): return "CompuAdd";
	case PNP_ID('C', 'P', 'I'): return "Computer Peripherals Inc";
	case PNP_ID('C', 'P', 'L'): return "Compal Electronics Inc";
	case PNP_ID('C', 'P', 'M'): return "Capella Microsystems Inc.";
	case PNP_ID('C', 'P', 'P'): return "Compound Photonics";
	case PNP_ID('C', 'P', 'Q'): return "Compaq Computer Company";
	case PNP_ID('C', 'P', 'T'): return "cPATH";
	case PNP_ID('C', 'P', 'X'): return "Powermatic Data Systems";
	case PNP_ID('C', 'R', 'A'): return "CRALTECH ELECTRONICA, S.L.";
	case PNP_ID('C', 'R', 'C'): return "CONRAC GmbH";
	case PNP_ID('C', 'R', 'D'): return "Cardinal Technical Inc";
	case PNP_ID('C', 'R', 'E'): return "Creative Labs Inc";
	case PNP_ID('C', 'R', 'H'): return "Contemporary Research Corp.";
	case PNP_ID('C', 'R', 'I'): return "Crio Inc.";
	case PNP_ID('C', 'R', 'L'): return "Creative Logic";
	case PNP_ID('C', 'R', 'M'): return "CORSAIR MEMORY Inc.";
	case PNP_ID('C', 'R', 'N'): return "Cornerstone Imaging";
	case PNP_ID('C', 'R', 'O'): return "Extraordinary Technologies PTY Limited";
	case PNP_ID('C', 'R', 'Q'): return "Cirque Corporation";
	case PNP_ID('C', 'R', 'S'): return "Crescendo Communication Inc";
	case PNP_ID('C', 'R', 'V'): return "Cerevo Inc.";
	case PNP_ID('C', 'R', 'W'): return "Cammegh Limited";
	case PNP_ID('C', 'R', 'X'): return "Cyrix Corporation";
	case PNP_ID('C', 'S', 'B'): return "Transtex SA";
	case PNP_ID('C', 'S', 'C'): return "Crystal Semiconductor";
	case PNP_ID('C', 'S', 'D'): return "Cresta Systems Inc";
	case PNP_ID('C', 'S', 'E'): return "Concept Solutions & Engineering";
	case PNP_ID('C', 'S', 'I'): return "Cabletron System Inc";
	case PNP_ID('C', 'S', 'L'): return "Cloudium Systems Ltd.";
	case PNP_ID('C', 'S', 'M'): return "Cosmic Engineering Inc.";
	case PNP_ID('C', 'S', 'O'): return "California Institute of Technology";
	case PNP_ID('C', 'S', 'S'): return "CSS Laboratories";
	case PNP_ID('C', 'S', 'T'): return "CSTI Inc";
	case PNP_ID('C', 'S', 'W'): return "China Star Optoelectronics Technology Co., Ltd";
	case PNP_ID('C', 'T', 'A'): return "CoSystems Inc";
	case PNP_ID('C', 'T', 'C'): return "CTC Communication Development Company Ltd";
	case PNP_ID('C', 'T', 'E'): return "Chunghwa Telecom Co., Ltd.";
	case PNP_ID('C', 'T', 'L'): return "Creative Technology Ltd";
	case PNP_ID('C', 'T', 'M'): return "Computerm Corporation";
	case PNP_ID('C', 'T', 'N'): return "Computone Products";
	case PNP_ID('C', 'T', 'P'): return "Computer Technology Corporation";
	case PNP_ID('C', 'T', 'R'): return "Control4 Corporation";
	case PNP_ID('C', 'T', 'S'): return "Comtec Systems Co., Ltd.";
	case PNP_ID('C', 'T', 'X'): return "Creatix Polymedia GmbH";
	case PNP_ID('C', 'U', 'B'): return "Cubix Corporation";
	case PNP_ID('C', 'U', 'K'): return "Calibre UK Ltd";
	case PNP_ID('C', 'V', 'A'): return "Covia Inc.";
	case PNP_ID('C', 'V', 'I'): return "Colorado Video, Inc.";
	case PNP_ID('C', 'V', 'P'): return "Chromatec Video Products Ltd";
	case PNP_ID('C', 'V', 'S'): return "Clarity Visual Systems";
	case PNP_ID('C', 'W', 'C'): return "Curtiss-Wright Controls, Inc.";
	case PNP_ID('C', 'W', 'R'): return "Connectware Inc";
	case PNP_ID('C', 'X', 'T'): return "Conexant Systems";
	case PNP_ID('C', 'Y', 'B'): return "CyberVision";
	case PNP_ID('C', 'Y', 'C'): return "Cylink Corporation";
	case PNP_ID('C', 'Y', 'D'): return "Cyclades Corporation";
	case PNP_ID('C', 'Y', 'L'): return "Cyberlabs";
	case PNP_ID('C', 'Y', 'P'): return "CYPRESS SEMICONDUCTOR CORPORATION";
	case PNP_ID('C', 'Y', 'T'): return "Cytechinfo Inc";
	case PNP_ID('C', 'Y', 'V'): return "Cyviz AS";
	case PNP_ID('C', 'Y', 'W'): return "Cyberware";
	case PNP_ID('C', 'Y', 'X'): return "Cyrix Corporation";
	case PNP_ID('C', 'Z', 'C'): return "Shenzhen ChuangZhiCheng Technology Co., Ltd.";
	case PNP_ID('C', 'Z', 'E'): return "Carl Zeiss AG";
	case PNP_ID('D', 'A', 'C'): return "Digital Acoustics Corporation";
	case PNP_ID('D', 'A', 'E'): return "Digatron Industrie Elektronik GmbH";
	case PNP_ID('D', 'A', 'I'): return "DAIS SET Ltd.";
	case PNP_ID('D', 'A', 'K'): return "Daktronics";
	case PNP_ID('D', 'A', 'L'): return "Digital Audio Labs Inc";
	case PNP_ID('D', 'A', 'N'): return "Danelec Marine A/S";
	case PNP_ID('D', 'A', 'S'): return "DAVIS AS";
	case PNP_ID('D', 'A', 'T'): return "Datel Inc";
	case PNP_ID('D', 'A', 'U'): return "Daou Tech Inc";
	case PNP_ID('D', 'A', 'V'): return "Davicom Semiconductor Inc";
	case PNP_ID('D', 'A', 'W'): return "DA2 Technologies Inc";
	case PNP_ID('D', 'A', 'X'): return "Data Apex Ltd";
	case PNP_ID('D', 'B', 'D'): return "Diebold Inc.";
	case PNP_ID('D', 'B', 'I'): return "DigiBoard Inc";
	case PNP_ID('D', 'B', 'K'): return "Databook Inc";
	case PNP_ID('D', 'B', 'L'): return "Doble Engineering Company";
	case PNP_ID('D', 'B', 'N'): return "DB Networks Inc";
	case PNP_ID('D', 'C', 'A'): return "Digital Communications Association";
	case PNP_ID('D', 'C', 'C'): return "Dale Computer Corporation";
	case PNP_ID('D', 'C', 'D'): return "Datacast LLC";
	case PNP_ID('D', 'C', 'E'): return "dSPACE GmbH";
	case PNP_ID('D', 'C', 'I'): return "Concepts Inc";
	case PNP_ID('D', 'C', 'L'): return "Dynamic Controls Ltd";
	case PNP_ID('D', 'C', 'M'): return "DCM Data Products";
	case PNP_ID('D', 'C', 'O'): return "Dialogue Technology Corporation";
	case PNP_ID('D', 'C', 'R'): return "Decros Ltd";
	case PNP_ID('D', 'C', 'S'): return "Diamond Computer Systems Inc";
	case PNP_ID('D', 'C', 'T'): return "Dancall Telecom A/S";
	case PNP_ID('D', 'C', 'V'): return "Datatronics Technology Inc";
	case PNP_ID('D', 'D', 'A'): return "DA2 Technologies Corporation";
	case PNP_ID('D', 'D', 'D'): return "Danka Data Devices";
	case PNP_ID('D', 'D', 'E'): return "Datasat Digital Entertainment";
	case PNP_ID('D', 'D', 'I'): return "Data Display AG";
	case PNP_ID('D', 'D', 'S'): return "Barco, N.V.";
	case PNP_ID('D', 'D', 'T'): return "Datadesk Technologies Inc";
	case PNP_ID('D', 'D', 'V'): return "Delta Information Systems, Inc";
	case PNP_ID('D', 'E', 'C'): return "Digital Equipment Corporation";
	case PNP_ID('D', 'E', 'F'): return "DEIF A/S";
	case PNP_ID('D', 'E', 'I'): return "Deico Electronics";
	case PNP_ID('D', 'E', 'L'): return "Dell Inc.";
	case PNP_ID('D', 'E', 'M'): return "DemoPad Software Ltd";
	case PNP_ID('D', 'E', 'N'): return "Densitron Computers Ltd";
	case PNP_ID('D', 'E', 'X'): return "idex displays";
	case PNP_ID('D', 'F', 'I'): return "DFI";
	case PNP_ID('D', 'F', 'K'): return "SharkTec A/S";
	case PNP_ID('D', 'F', 'T'): return "DEI Holdings dba Definitive Technology";
	case PNP_ID('D', 'G', 'A'): return "Digiital Arts Inc";
	case PNP_ID('D', 'G', 'C'): return "Data General Corporation";
	case PNP_ID('D', 'G', 'I'): return "DIGI International";
	case PNP_ID('D', 'G', 'K'): return "DugoTech Co., LTD";
	case PNP_ID('D', 'G', 'P'): return "Digicorp European sales S.A.";
	case PNP_ID('D', 'G', 'S'): return "Diagsoft Inc";
	case PNP_ID('D', 'G', 'T'): return "Dearborn Group Technology";
	case PNP_ID('D', 'H', 'D'): return "Dension Audio Systems";
	case PNP_ID('D', 'H', 'P'): return "DH Print";
	case PNP_ID('D', 'H', 'Q'): return "Quadram";
	case PNP_ID('D', 'H', 'T'): return "Projectavision Inc";
	case PNP_ID('D', 'I', 'A'): return "Diadem";
	case PNP_ID('D', 'I', 'G'): return "Digicom S.p.A.";
	case PNP_ID('D', 'I', 'I'): return "Dataq Instruments Inc";
	case PNP_ID('D', 'I', 'M'): return "dPict Imaging, Inc.";
	case PNP_ID('D', 'I', 'N'): return "Daintelecom Co., Ltd";
	case PNP_ID('D', 'I', 'S'): return "Diseda S.A.";
	case PNP_ID('D', 'I', 'T'): return "Dragon Information Technology";
	case PNP_ID('D', 'J', 'E'): return "Capstone Visual Product Development";
	case PNP_ID('D', 'J', 'P'): return "Maygay Machines, Ltd";
	case PNP_ID('D', 'K', 'Y'): return "Datakey Inc";
	case PNP_ID('D', 'L', 'B'): return "Dolby Laboratories Inc.";
	case PNP_ID('D', 'L', 'C'): return "Diamond Lane Comm. Corporation";
	case PNP_ID('D', 'L', 'D'): return "Delem";
	case PNP_ID('D', 'L', 'G'): return "Digital-Logic GmbH";
	case PNP_ID('D', 'L', 'K'): return "D-Link Systems Inc";
	case PNP_ID('D', 'L', 'L'): return "Dell Inc";
	case PNP_ID('D', 'L', 'M'): return "DLOGIC Ltd.";
	case PNP_ID('D', 'L', 'O'): return "Shenzhen Dlodlo Technologies Co., Ltd.";
	case PNP_ID('D', 'L', 'T'): return "Digitelec Informatique Park Cadera";
	case PNP_ID('D', 'M', 'B'): return "Digicom Systems Inc";
	case PNP_ID('D', 'M', 'C'): return "Dune Microsystems Corporation";
	case PNP_ID('D', 'M', 'G'): return "Monoprice.Inc";
	case PNP_ID('D', 'M', 'M'): return "Dimond Multimedia Systems Inc";
	case PNP_ID('D', 'M', 'N'): return "Dimension Engineering LLC";
	case PNP_ID('D', 'M', 'O'): return "Data Modul AG";
	case PNP_ID('D', 'M', 'P'): return "D&M Holdings Inc, Professional Business Company";
	case PNP_ID('D', 'M', 'S'): return "DOME imaging systems";
	case PNP_ID('D', 'M', 'T'): return "Distributed Management Task Force, Inc. (DMTF)";
	case PNP_ID('D', 'M', 'V'): return "NDS Ltd";
	case PNP_ID('D', 'N', 'A'): return "DNA Enterprises, Inc.";
	case PNP_ID('D', 'N', 'G'): return "Apache Micro Peripherals Inc";
	case PNP_ID('D', 'N', 'I'): return "Deterministic Networks Inc.";
	case PNP_ID('D', 'N', 'T'): return "Dr. Neuhous Telekommunikation GmbH";
	case PNP_ID('D', 'N', 'V'): return "DiCon";
	case PNP_ID('D', 'O', 'L'): return "Dolman Technologies Group Inc";
	case PNP_ID('D', 'O', 'M'): return "Dome Imaging Systems";
	case PNP_ID('D', 'O', 'N'): return "DENON, Ltd.";
	case PNP_ID('D', 'O', 'T'): return "Dotronic Mikroelektronik GmbH";
	case PNP_ID('D', 'P', 'A'): return "DigiTalk Pro AV";
	case PNP_ID('D', 'P', 'C'): return "Delta Electronics Inc";
	case PNP_ID('D', 'P', 'H'): return "Delphi Automotive LLP";
	case PNP_ID('D', 'P', 'I'): return "DocuPoint";
	case PNP_ID('D', 'P', 'L'): return "Digital Projection Limited";
	case PNP_ID('D', 'P', 'M'): return "ADPM Synthesis sas";
	case PNP_ID('D', 'P', 'N'): return "Shanghai Lexiang Technology Limited";
	case PNP_ID('D', 'P', 'S'): return "Digital Processing Systems";
	case PNP_ID('D', 'P', 'T'): return "DPT";
	case PNP_ID('D', 'P', 'X'): return "DpiX, Inc.";
	case PNP_ID('D', 'Q', 'B'): return "Datacube Inc";
	case PNP_ID('D', 'R', 'B'): return "Dr. Bott KG";
	case PNP_ID('D', 'R', 'C'): return "Data Ray Corp.";
	case PNP_ID('D', 'R', 'D'): return "DIGITAL REFLECTION INC.";
	case PNP_ID('D', 'R', 'I'): return "Data Race Inc";
	case PNP_ID('D', 'R', 'S'): return "DRS Defense Solutions, LLC";
	case PNP_ID('D', 'S', 'A'): return "Display Solution AG";
	case PNP_ID('D', 'S', 'D'): return "DS Multimedia Pte Ltd";
	case PNP_ID('D', 'S', 'G'): return "Disguise Technologies";
	case PNP_ID('D', 'S', 'I'): return "Digitan Systems Inc";
	case PNP_ID('D', 'S', 'J'): return "VR Technology Holdings Limited";
	case PNP_ID('D', 'S', 'M'): return "DSM Digital Services GmbH";
	case PNP_ID('D', 'S', 'P'): return "Domain Technology Inc";
	case PNP_ID('D', 'T', 'A'): return "DELTATEC";
	case PNP_ID('D', 'T', 'C'): return "DTC Tech Corporation";
	case PNP_ID('D', 'T', 'E'): return "Dimension Technologies, Inc.";
	case PNP_ID('D', 'T', 'I'): return "Diversified Technology, Inc.";
	case PNP_ID('D', 'T', 'K'): return "Dynax Electronics (HK) Ltd";
	case PNP_ID('D', 'T', 'L'): return "e-Net Inc";
	case PNP_ID('D', 'T', 'M'): return "Daten Tecnologia";
	case PNP_ID('D', 'T', 'N'): return "Datang  Telephone Co";
	case PNP_ID('D', 'T', 'O'): return "Deutsche Thomson OHG";
	case PNP_ID('D', 'T', 'T'): return "Design & Test Technology, Inc.";
	case PNP_ID('D', 'T', 'X'): return "Data Translation";
	case PNP_ID('D', 'U', 'A'): return "Dosch & Amand GmbH & Company KG";
	case PNP_ID('D', 'U', 'N'): return "NCR Corporation";
	case PNP_ID('D', 'V', 'D'): return "Dictaphone Corporation";
	case PNP_ID('D', 'V', 'L'): return "Devolo AG";
	case PNP_ID('D', 'V', 'S'): return "Digital Video System";
	case PNP_ID('D', 'V', 'T'): return "Data Video";
	case PNP_ID('D', 'W', 'E'): return "Daewoo Electronics Company Ltd";
	case PNP_ID('D', 'X', 'C'): return "Digipronix Control Systems";
	case PNP_ID('D', 'X', 'D'): return "DECIMATOR DESIGN PTY LTD";
	case PNP_ID('D', 'X', 'L'): return "Dextera Labs Inc";
	case PNP_ID('D', 'X', 'N'): return "Dixon Technologies (India) Limited";
	case PNP_ID('D', 'X', 'P'): return "Data Expert Corporation";
	case PNP_ID('D', 'X', 'S'): return "Signet";
	case PNP_ID('D', 'Y', 'C'): return "Dycam Inc";
	case PNP_ID('D', 'Y', 'M'): return "Dymo-CoStar Corporation";
	case PNP_ID('D', 'Y', 'N'): return "Askey Computer Corporation";
	case PNP_ID('D', 'Y', 'X'): return "Dynax Electronics (HK) Ltd";
	case PNP_ID('E', 'A', 'C'): return "Emotiva Audio Corp.";
	case PNP_ID('E', 'A', 'G'): return "ELTEC Elektronik AG";
	case PNP_ID('E', 'A', 'S'): return "Evans and Sutherland Computer";
	case PNP_ID('E', 'B', 'H'): return "Data Price Informatica";
	case PNP_ID('E', 'B', 'S'): return "EBS Euchner Büro- und Schulsysteme GmbH";
	case PNP_ID('E', 'B', 'T'): return "HUALONG TECHNOLOGY CO., LTD";
	case PNP_ID('E', 'C', 'A'): return "Electro Cam Corp.";
	case PNP_ID('E', 'C', 'C'): return "ESSential Comm. Corporation";
	case PNP_ID('E', 'C', 'H'): return "EchoStar Corporation";
	case PNP_ID('E', 'C', 'I'): return "Enciris Technologies";
	case PNP_ID('E', 'C', 'K'): return "Eugene Chukhlomin Sole Proprietorship, d.b.a.";
	case PNP_ID('E', 'C', 'L'): return "Excel Company Ltd";
	case PNP_ID('E', 'C', 'M'): return "E-Cmos Tech Corporation";
	case PNP_ID('E', 'C', 'O'): return "Echo Speech Corporation";
	case PNP_ID('E', 'C', 'P'): return "Elecom Company Ltd";
	case PNP_ID('E', 'C', 'S'): return "Elitegroup Computer Systems Company Ltd";
	case PNP_ID('E', 'C', 'T'): return "Enciris Technologies";
	case PNP_ID('E', 'D', 'C'): return "e.Digital Corporation";
	case PNP_ID('E', 'D', 'G'): return "Electronic-Design GmbH";
	case PNP_ID('E', 'D', 'I'): return "Edimax Tech. Company Ltd";
	case PNP_ID('E', 'D', 'M'): return "EDMI";
	case PNP_ID('E', 'D', 'T'): return "Emerging Display Technologies Corp";
	case PNP_ID('E', 'E', 'E'): return "ET&T Technology Company Ltd";
	case PNP_ID('E', 'E', 'H'): return "EEH Datalink GmbH";
	case PNP_ID('E', 'E', 'I'): return "ELARABY COMPANY FOR ENGINEERING INDUSTRIES";
	case PNP_ID('E', 'E', 'P'): return "E.E.P.D. GmbH";
	case PNP_ID('E', 'E', 'S'): return "EE Solutions, Inc.";
	case PNP_ID('E', 'G', 'A'): return "Elgato Systems LLC";
	case PNP_ID('E', 'G', 'D'): return "EIZO GmbH Display Technologies";
	case PNP_ID('E', 'G', 'L'): return "Eagle Technology";
	case PNP_ID('E', 'G', 'N'): return "Egenera, Inc.";
	case PNP_ID('E', 'G', 'O'): return "Ergo Electronics";
	case PNP_ID('E', 'H', 'J'): return "Epson Research";
	case PNP_ID('E', 'H', 'N'): return "Enhansoft";
	case PNP_ID('E', 'I', 'C'): return "Eicon Technology Corporation";
	case PNP_ID('E', 'I', 'N'): return "Elegant Invention";
	case PNP_ID('E', 'K', 'A'): return "MagTek Inc.";
	case PNP_ID('E', 'K', 'C'): return "Eastman Kodak Company";
	case PNP_ID('E', 'K', 'S'): return "EKSEN YAZILIM";
	case PNP_ID('E', 'L', 'A'): return "ELAD srl";
	case PNP_ID('E', 'L', 'C'): return "Electro Scientific Ind";
	case PNP_ID('E', 'L', 'D'): return "Express Luck, Inc.";
	case PNP_ID('E', 'L', 'E'): return "Elecom Company Ltd";
	case PNP_ID('E', 'L', 'G'): return "Elmeg GmbH Kommunikationstechnik";
	case PNP_ID('E', 'L', 'I'): return "Edsun Laboratories";
	case PNP_ID('E', 'L', 'L'): return "Electrosonic Ltd";
	case PNP_ID('E', 'L', 'M'): return "Elmic Systems Inc";
	case PNP_ID('E', 'L', 'O'): return "Elo TouchSystems Inc";
	case PNP_ID('E', 'L', 'S'): return "ELSA GmbH";
	case PNP_ID('E', 'L', 'T'): return "Element Labs, Inc.";
	case PNP_ID('E', 'L', 'U'): return "Express Industrial, Ltd.";
	case PNP_ID('E', 'L', 'X'): return "Elonex PLC";
	case PNP_ID('E', 'M', 'B'): return "Embedded computing inc ltd";
	case PNP_ID('E', 'M', 'C'): return "eMicro Corporation";
	case PNP_ID('E', 'M', 'D'): return "Embrionix Design Inc.";
	case PNP_ID('E', 'M', 'E'): return "EMiNE TECHNOLOGY COMPANY, LTD.";
	case PNP_ID('E', 'M', 'G'): return "EMG Consultants Inc";
	case PNP_ID('E', 'M', 'I'): return "Ex Machina Inc";
	case PNP_ID('E', 'M', 'K'): return "Emcore Corporation";
	case PNP_ID('E', 'M', 'O'): return "ELMO COMPANY, LIMITED";
	case PNP_ID('E', 'M', 'R'): return "ICC Intelligent Platforms GmbH";
	case PNP_ID('E', 'M', 'U'): return "Emulex Corporation";
	case PNP_ID('E', 'N', 'C'): return "Eizo Nanao Corporation";
	case PNP_ID('E', 'N', 'D'): return "ENIDAN Technologies Ltd";
	case PNP_ID('E', 'N', 'E'): return "ENE Technology Inc.";
	case PNP_ID('E', 'N', 'I'): return "Efficient Networks";
	case PNP_ID('E', 'N', 'S'): return "Ensoniq Corporation";
	case PNP_ID('E', 'N', 'T'): return "Enterprise Comm. & Computing Inc";
	case PNP_ID('E', 'O', 'N'): return "Eon Instrumentation, Inc.";
	case PNP_ID('E', 'P', 'C'): return "Empac";
	case PNP_ID('E', 'P', 'H'): return "Epiphan Systems Inc.";
	case PNP_ID('E', 'P', 'I'): return "Envision Peripherals, Inc";
	case PNP_ID('E', 'P', 'N'): return "EPiCON Inc.";
	case PNP_ID('E', 'P', 'S'): return "KEPS";
	case PNP_ID('E', 'Q', 'P'): return "Equipe Electronics Ltd.";
	case PNP_ID('E', 'Q', 'X'): return "Equinox Systems Inc";
	case PNP_ID('E', 'R', 'G'): return "Ergo System";
	case PNP_ID('E', 'R', 'I'): return "Ericsson Mobile Communications AB";
	case PNP_ID('E', 'R', 'N'): return "Ericsson, Inc.";
	case PNP_ID('E', 'R', 'P'): return "Euraplan GmbH";
	case PNP_ID('E', 'R', 'S'): return "Eizo Rugged Solutions";
	case PNP_ID('E', 'R', 'T'): return "Escort Insturments Corporation";
	case PNP_ID('E', 'S', 'A'): return "Elbit Systems of America";
	case PNP_ID('E', 'S', 'B'): return "ScioTeq";
	case PNP_ID('E', 'S', 'C'): return "Eden Sistemas de Computacao S/A";
	case PNP_ID('E', 'S', 'D'): return "Ensemble Designs, Inc";
	case PNP_ID('E', 'S', 'G'): return "ELCON Systemtechnik GmbH";
	case PNP_ID('E', 'S', 'I'): return "Extended Systems, Inc.";
	case PNP_ID('E', 'S', 'K'): return "ES&S";
	case PNP_ID('E', 'S', 'L'): return "Esterline Technologies";
	case PNP_ID('E', 'S', 'N'): return "eSATURNUS";
	case PNP_ID('E', 'S', 'S'): return "ESS Technology Inc";
	case PNP_ID('E', 'S', 'T'): return "Embedded Solution Technology";
	case PNP_ID('E', 'S', 'Y'): return "E-Systems Inc";
	case PNP_ID('E', 'T', 'C'): return "Everton Technology Company Ltd";
	case PNP_ID('E', 'T', 'D'): return "ELAN MICROELECTRONICS CORPORATION";
	case PNP_ID('E', 'T', 'G'): return "Eizo Technologies GmbH";
	case PNP_ID('E', 'T', 'H'): return "Etherboot Project";
	case PNP_ID('E', 'T', 'I'): return "Eclipse Tech Inc";
	case PNP_ID('E', 'T', 'K'): return "eTEK Labs Inc.";
	case PNP_ID('E', 'T', 'L'): return "Evertz Microsystems Ltd.";
	case PNP_ID('E', 'T', 'S'): return "Electronic Trade Solutions Ltd";
	case PNP_ID('E', 'T', 'T'): return "E-Tech Inc";
	case PNP_ID('E', 'U', 'T'): return "Ericsson Mobile Networks B.V.";
	case PNP_ID('E', 'V', 'E'): return "Advanced Micro Peripherals Ltd";
	case PNP_ID('E', 'V', 'I'): return "eviateg GmbH";
	case PNP_ID('E', 'V', 'P'): return "EverPro Technologies Company Limited";
	case PNP_ID('E', 'V', 'X'): return "Everex";
	case PNP_ID('E', 'X', 'A'): return "Exabyte";
	case PNP_ID('E', 'X', 'C'): return "Excession Audio";
	case PNP_ID('E', 'X', 'I'): return "Exide Electronics";
	case PNP_ID('E', 'X', 'N'): return "RGB Systems, Inc. dba Extron Electronics";
	case PNP_ID('E', 'X', 'P'): return "Data Export Corporation";
	case PNP_ID('E', 'X', 'R'): return "Explorer Inc.";
	case PNP_ID('E', 'X', 'T'): return "Exatech Computadores & Servicos Ltda";
	case PNP_ID('E', 'X', 'X'): return "Exxact GmbH";
	case PNP_ID('E', 'X', 'Y'): return "Exterity Ltd";
	case PNP_ID('E', 'Y', 'E'): return "eyevis GmbH";
	case PNP_ID('E', 'Y', 'F'): return "eyefactive Gmbh";
	case PNP_ID('E', 'Z', 'E'): return "EzE Technologies";
	case PNP_ID('E', 'Z', 'P'): return "Storm Technology";
	case PNP_ID('F', 'A', 'N'): return "Fantalooks Co., Ltd.";
	case PNP_ID('F', 'A', 'R'): return "Farallon Computing";
	case PNP_ID('F', 'B', 'I'): return "Interface Corporation";
	case PNP_ID('F', 'C', 'B'): return "Furukawa Electric Company Ltd";
	case PNP_ID('F', 'C', 'G'): return "First International Computer Ltd";
	case PNP_ID('F', 'C', 'S'): return "Focus Enhancements, Inc.";
	case PNP_ID('F', 'D', 'C'): return "Future Domain";
	case PNP_ID('F', 'D', 'D'): return "Forth Dimension Displays Ltd";
	case PNP_ID('F', 'D', 'I'): return "Future Designs, Inc.";
	case PNP_ID('F', 'D', 'T'): return "Fujitsu Display Technologies Corp.";
	case PNP_ID('F', 'D', 'X'): return "Findex, Inc.";
	case PNP_ID('F', 'E', 'C'): return "FURUNO ELECTRIC CO., LTD.";
	case PNP_ID('F', 'E', 'L'): return "Fellowes & Questec";
	case PNP_ID('F', 'E', 'N'): return "Fen Systems Ltd.";
	case PNP_ID('F', 'E', 'R'): return "Ferranti Int'L";
	case PNP_ID('F', 'F', 'C'): return "FUJIFILM Corporation";
	case PNP_ID('F', 'F', 'I'): return "Fairfield Industries";
	case PNP_ID('F', 'G', 'D'): return "Lisa Draexlmaier GmbH";
	case PNP_ID('F', 'G', 'L'): return "Fujitsu General Limited.";
	case PNP_ID('F', 'H', 'L'): return "FHLP";
	case PNP_ID('F', 'I', 'C'): return "Formosa Industrial Computing Inc";
	case PNP_ID('F', 'I', 'L'): return "Forefront Int'l Ltd";
	case PNP_ID('F', 'I', 'N'): return "Finecom Co., Ltd.";
	case PNP_ID('F', 'I', 'R'): return "Chaplet Systems Inc";
	case PNP_ID('F', 'I', 'S'): return "FLY-IT Simulators";
	case PNP_ID('F', 'I', 'T'): return "Feature Integration Technology Inc.";
	case PNP_ID('F', 'J', 'C'): return "FCL COMPONENTS LIMITED";
	case PNP_ID('F', 'J', 'S'): return "Fujitsu Spain";
	case PNP_ID('F', 'J', 'T'): return "F.J. Tieman BV";
	case PNP_ID('F', 'L', 'E'): return "ADTI Media, Inc";
	case PNP_ID('F', 'L', 'I'): return "Faroudja Laboratories";
	case PNP_ID('F', 'L', 'Y'): return "Butterfly Communications";
	case PNP_ID('F', 'M', 'A'): return "Fast Multimedia AG";
	case PNP_ID('F', 'M', 'C'): return "Ford Microelectronics Inc";
	case PNP_ID('F', 'M', 'I'): return "Fellowes, Inc.";
	case PNP_ID('F', 'M', 'L'): return "Fujitsu Microelect Ltd";
	case PNP_ID('F', 'M', 'Z'): return "Formoza-Altair";
	case PNP_ID('F', 'N', 'C'): return "Fanuc LTD";
	case PNP_ID('F', 'N', 'I'): return "Funai Electric Co., Ltd.";
	case PNP_ID('F', 'O', 'A'): return "FOR-A Company Limited";
	case PNP_ID('F', 'O', 'K'): return "Fokus Technologies GmbH";
	case PNP_ID('F', 'O', 'S'): return "Foss Tecator";
	case PNP_ID('F', 'O', 'V'): return "FOVE INC";
	case PNP_ID('F', 'O', 'X'): return "HON HAI PRECISION IND.CO.,LTD.";
	case PNP_ID('F', 'P', 'C'): return "Fingerprint Cards AB";
	case PNP_ID('F', 'P', 'E'): return "Fujitsu Peripherals Ltd";
	case PNP_ID('F', 'P', 'S'): return "Deltec Corporation";
	case PNP_ID('F', 'P', 'X'): return "Cirel Systemes";
	case PNP_ID('F', 'R', 'C'): return "Force Computers";
	case PNP_ID('F', 'R', 'D'): return "Freedom Scientific BLV";
	case PNP_ID('F', 'R', 'E'): return "Forvus Research Inc";
	case PNP_ID('F', 'R', 'I'): return "Fibernet Research Inc";
	case PNP_ID('F', 'R', 'O'): return "FARO Technologies";
	case PNP_ID('F', 'R', 'S'): return "South Mountain Technologies, LTD";
	case PNP_ID('F', 'S', 'C'): return "Future Systems Consulting KK";
	case PNP_ID('F', 'S', 'I'): return "Fore Systems Inc";
	case PNP_ID('F', 'S', 'T'): return "Modesto PC Inc";
	case PNP_ID('F', 'T', 'C'): return "Futuretouch Corporation";
	case PNP_ID('F', 'T', 'E'): return "Frontline Test Equipment Inc.";
	case PNP_ID('F', 'T', 'G'): return "FTG Data Systems";
	case PNP_ID('F', 'T', 'I'): return "FastPoint Technologies, Inc.";
	case PNP_ID('F', 'T', 'L'): return "FUJITSU TEN LIMITED";
	case PNP_ID('F', 'T', 'N'): return "Fountain Technologies Inc";
	case PNP_ID('F', 'T', 'R'): return "Mediasonic";
	case PNP_ID('F', 'T', 'S'): return "FocalTech Systems Co., Ltd.";
	case PNP_ID('F', 'T', 'W'): return "MindTribe Product Engineering, Inc.";
	case PNP_ID('F', 'U', 'J'): return "Fujitsu Ltd";
	case PNP_ID('F', 'U', 'L'): return "Fun Technology Innovation INC.";
	case PNP_ID('F', 'U', 'N'): return "sisel muhendislik";
	case PNP_ID('F', 'U', 'S'): return "Fujitsu Siemens Computers GmbH";
	case PNP_ID('F', 'V', 'C'): return "First Virtual Corporation";
	case PNP_ID('F', 'V', 'X'): return "C-C-C Group Plc";
	case PNP_ID('F', 'W', 'A'): return "Attero Tech, LLC";
	case PNP_ID('F', 'W', 'R'): return "Flat Connections Inc";
	case PNP_ID('F', 'X', 'X'): return "Fuji Xerox";
	case PNP_ID('F', 'Z', 'C'): return "Founder Group Shenzhen Co.";
	case PNP_ID('F', 'Z', 'I'): return "FZI Forschungszentrum Informatik";
	case PNP_ID('G', 'A', 'C'): return "GreenArrays, Inc.";
	case PNP_ID('G', 'A', 'G'): return "Gage Applied Sciences Inc";
	case PNP_ID('G', 'A', 'L'): return "Galil Motion Control";
	case PNP_ID('G', 'A', 'U'): return "Gaudi Co., Ltd.";
	case PNP_ID('G', 'B', 'T'): return "GIGA-BYTE TECHNOLOGY CO., LTD.";
	case PNP_ID('G', 'C', 'C'): return "GCC Technologies Inc";
	case PNP_ID('G', 'C', 'I'): return "Gateway Comm. Inc";
	case PNP_ID('G', 'C', 'S'): return "Grey Cell Systems Ltd";
	case PNP_ID('G', 'D', 'C'): return "General Datacom";
	case PNP_ID('G', 'D', 'I'): return "G. Diehl ISDN GmbH";
	case PNP_ID('G', 'D', 'S'): return "GDS";
	case PNP_ID('G', 'D', 'T'): return "Vortex Computersysteme GmbH";
	case PNP_ID('G', 'E', 'C'): return "Gechic Corporation";
	case PNP_ID('G', 'E', 'D'): return "General Dynamics C4 Systems";
	case PNP_ID('G', 'E', 'F'): return "GE Fanuc Embedded Systems";
	case PNP_ID('G', 'E', 'H'): return "Abaco Systems, Inc.";
	case PNP_ID('G', 'E', 'M'): return "Gem Plus";
	case PNP_ID('G', 'E', 'N'): return "Genesys ATE Inc";
	case PNP_ID('G', 'E', 'O'): return "GEO Sense";
	case PNP_ID('G', 'E', 'R'): return "GERMANEERS GmbH";
	case PNP_ID('G', 'E', 'S'): return "GES Singapore Pte Ltd";
	case PNP_ID('G', 'E', 'T'): return "Getac Technology Corporation";
	case PNP_ID('G', 'F', 'M'): return "GFMesstechnik GmbH";
	case PNP_ID('G', 'F', 'N'): return "Gefen Inc.";
	case PNP_ID('G', 'G', 'L'): return "Google Inc.";
	case PNP_ID('G', 'G', 'T'): return "G2TOUCH KOREA";
	case PNP_ID('G', 'I', 'C'): return "General Inst. Corporation";
	case PNP_ID('G', 'I', 'M'): return "Guillemont International";
	case PNP_ID('G', 'I', 'P'): return "GI Provision Ltd";
	case PNP_ID('G', 'I', 'S'): return "AT&T Global Info Solutions";
	case PNP_ID('G', 'J', 'N'): return "Grand Junction Networks";
	case PNP_ID('G', 'L', 'D'): return "Goldmund - Digital Audio SA";
	case PNP_ID('G', 'L', 'E'): return "AD electronics";
	case PNP_ID('G', 'L', 'M'): return "Genesys Logic";
	case PNP_ID('G', 'L', 'S'): return "Gadget Labs LLC";
	case PNP_ID('G', 'M', 'K'): return "GMK Electronic Design GmbH";
	case PNP_ID('G', 'M', 'L'): return "General Information Systems";
	case PNP_ID('G', 'M', 'M'): return "GMM Research Inc";
	case PNP_ID('G', 'M', 'N'): return "GEMINI 2000 Ltd";
	case PNP_ID('G', 'M', 'X'): return "GMX Inc";
	case PNP_ID('G', 'N', 'D'): return "Gennum Corporation";
	case PNP_ID('G', 'N', 'N'): return "GN Nettest Inc";
	case PNP_ID('G', 'N', 'Z'): return "Gunze Ltd";
	case PNP_ID('G', 'O', 'E'): return "GOEPEL electronic GmbH";
	case PNP_ID('G', 'P', 'R'): return "GoPro, Inc.";
	case PNP_ID('G', 'R', 'A'): return "Graphica Computer";
	case PNP_ID('G', 'R', 'E'): return "GOLD RAIN ENTERPRISES CORP.";
	case PNP_ID('G', 'R', 'H'): return "Granch Ltd";
	case PNP_ID('G', 'R', 'M'): return "Garmin International";
	case PNP_ID('G', 'R', 'V'): return "Advanced Gravis";
	case PNP_ID('G', 'R', 'Y'): return "Robert Gray Company";
	case PNP_ID('G', 'S', 'B'): return "NIPPONDENCHI CO,.LTD";
	case PNP_ID('G', 'S', 'C'): return "General Standards Corporation";
	case PNP_ID('G', 'S', 'M'): return "LG Electronics";
	case PNP_ID('G', 'S', 'N'): return "Grandstream Networks, Inc.";
	case PNP_ID('G', 'S', 'T'): return "Graphic SystemTechnology";
	case PNP_ID('G', 'S', 'Y'): return "Grossenbacher Systeme AG";
	case PNP_ID('G', 'T', 'C'): return "Graphtec Corporation";
	case PNP_ID('G', 'T', 'I'): return "Goldtouch";
	case PNP_ID('G', 'T', 'K'): return "G-Tech Corporation";
	case PNP_ID('G', 'T', 'M'): return "Garnet System Company Ltd";
	case PNP_ID('G', 'T', 'S'): return "Geotest Marvin Test Systems Inc";
	case PNP_ID('G', 'T', 'T'): return "General Touch Technology Co., Ltd.";
	case PNP_ID('G', 'U', 'D'): return "Guntermann & Drunck GmbH";
	case PNP_ID('G', 'U', 'P'): return "GoUp Co.,Ltd";
	case PNP_ID('G', 'U', 'Z'): return "Guzik Technical Enterprises";
	case PNP_ID('G', 'V', 'C'): return "GVC Corporation";
	case PNP_ID('G', 'V', 'L'): return "Global Village Communication";
	case PNP_ID('G', 'V', 'S'): return "G.VISION";
	case PNP_ID('G', 'W', 'I'): return "GW Instruments";
	case PNP_ID('G', 'W', 'K'): return "Gateworks Corporation";
	case PNP_ID('G', 'W', 'Y'): return "Gateway 2000";
	case PNP_ID('G', 'X', 'L'): return "Galaxy Microsystems Ltd.";
	case PNP_ID('G', 'Z', 'E'): return "GUNZE Limited";
	case PNP_ID('H', 'A', 'E'): return "Haider electronics";
	case PNP_ID('H', 'A', 'I'): return "Haivision Systems Inc.";
	case PNP_ID('H', 'A', 'L'): return "Halberthal";
	case PNP_ID('H', 'A', 'N'): return "Hanchang System Corporation";
	case PNP_ID('H', 'A', 'R'): return "Harris Corporation";
	case PNP_ID('H', 'A', 'Y'): return "Hayes Microcomputer Products Inc";
	case PNP_ID('H', 'C', 'A'): return "DAT";
	case PNP_ID('H', 'C', 'E'): return "Hitachi Consumer Electronics Co., Ltd";
	case PNP_ID('H', 'C', 'L'): return "HCL America Inc";
	case PNP_ID('H', 'C', 'M'): return "HCL Peripherals";
	case PNP_ID('H', 'C', 'P'): return "Hitachi Computer Products Inc";
	case PNP_ID('H', 'C', 'W'): return "Hauppauge Computer Works Inc";
	case PNP_ID('H', 'D', 'C'): return "HardCom Elektronik & Datateknik";
	case PNP_ID('H', 'D', 'I'): return "HD-INFO d.o.o.";
	case PNP_ID('H', 'D', 'V'): return "Holografika kft.";
	case PNP_ID('H', 'E', 'C'): return "Hisense Electric Co., Ltd.";
	case PNP_ID('H', 'E', 'L'): return "Hitachi Micro Systems Europe Ltd";
	case PNP_ID('H', 'E', 'R'): return "Ascom Business Systems";
	case PNP_ID('H', 'E', 'T'): return "HETEC Datensysteme GmbH";
	case PNP_ID('H', 'H', 'C'): return "HIRAKAWA HEWTECH CORP.";
	case PNP_ID('H', 'H', 'I'): return "Fraunhofer Heinrich-Hertz-Institute";
	case PNP_ID('H', 'H', 'T'): return "Hitevision Group";
	case PNP_ID('H', 'I', 'B'): return "Hibino Corporation";
	case PNP_ID('H', 'I', 'C'): return "Hitachi Information Technology Co., Ltd.";
	case PNP_ID('H', 'I', 'I'): return "Harman International Industries, Inc";
	case PNP_ID('H', 'I', 'K'): return "Hikom Co., Ltd.";
	case PNP_ID('H', 'I', 'L'): return "Hilevel Technology";
	case PNP_ID('H', 'I', 'Q'): return "Kaohsiung Opto Electronics Americas, Inc.";
	case PNP_ID('H', 'I', 'S'): return "Hope Industrial Systems, Inc.";
	case PNP_ID('H', 'I', 'T'): return "Hitachi America Ltd";
	case PNP_ID('H', 'J', 'I'): return "Harris & Jeffries Inc";
	case PNP_ID('H', 'K', 'A'): return "HONKO MFG. CO., LTD.";
	case PNP_ID('H', 'K', 'C'): return "HKC OVERSEAS LIMITED";
	case PNP_ID('H', 'K', 'G'): return "Josef Heim KG";
	case PNP_ID('H', 'L', 'G'): return "China Hualu Group Co., Ltd.";
	case PNP_ID('H', 'M', 'C'): return "Hualon Microelectric Corporation";
	case PNP_ID('H', 'M', 'K'): return "hmk Daten-System-Technik BmbH";
	case PNP_ID('H', 'M', 'X'): return "HUMAX Co., Ltd.";
	case PNP_ID('H', 'N', 'M'): return "HONOR Device Co., Ltd.";
	case PNP_ID('H', 'N', 'S'): return "Hughes Network Systems";
	case PNP_ID('H', 'O', 'B'): return "HOB Electronic GmbH";
	case PNP_ID('H', 'O', 'E'): return "Hosiden Corporation";
	case PNP_ID('H', 'O', 'L'): return "Holoeye Photonics AG";
	case PNP_ID('H', 'O', 'N'): return "Sonitronix";
	case PNP_ID('H', 'P', 'A'): return "Zytor Communications";
	case PNP_ID('H', 'P', 'C'): return "Hewlett-Packard Co.";
	case PNP_ID('H', 'P', 'D'): return "Hewlett Packard";
	case PNP_ID('H', 'P', 'E'): return "Hewlett Packard Enterprise";
	case PNP_ID('H', 'P', 'I'): return "Headplay, Inc.";
	case PNP_ID('H', 'P', 'K'): return "HAMAMATSU PHOTONICS K.K.";
	case PNP_ID('H', 'P', 'N'): return "HP Inc.";
	case PNP_ID('H', 'P', 'Q'): return "Hewlett-Packard Co.";
	case PNP_ID('H', 'P', 'R'): return "H.P.R. Electronics GmbH";
	case PNP_ID('H', 'R', 'C'): return "Hercules";
	case PNP_ID('H', 'R', 'E'): return "Qingdao Haier Electronics Co., Ltd.";
	case PNP_ID('H', 'R', 'I'): return "Hall Research";
	case PNP_ID('H', 'R', 'L'): return "Herolab GmbH";
	case PNP_ID('H', 'R', 'S'): return "Harris Semiconductor";
	case PNP_ID('H', 'R', 'T'): return "HERCULES";
	case PNP_ID('H', 'S', 'C'): return "Hagiwara Sys-Com Company Ltd";
	case PNP_ID('H', 'S', 'D'): return "HannStar Display Corp";
	case PNP_ID('H', 'S', 'M'): return "AT&T Microelectronics";
	case PNP_ID('H', 'S', 'N'): return "Hansung Co., Ltd";
	case PNP_ID('H', 'S', 'P'): return "HannStar Display Corp";
	case PNP_ID('H', 'S', 'T'): return "Horsent Technology Co., Ltd.";
	case PNP_ID('H', 'T', 'C'): return "Hitachi Ltd";
	case PNP_ID('H', 'T', 'I'): return "Hampshire Company, Inc.";
	case PNP_ID('H', 'T', 'K'): return "Holtek Microelectronics Inc";
	case PNP_ID('H', 'T', 'L'): return "HTBLuVA Mödling";
	case PNP_ID('H', 'T', 'R'): return "Shenzhen ZhuoYi HengTong Computer Technology Limited";
	case PNP_ID('H', 'T', 'X'): return "Hitex Systementwicklung GmbH";
	case PNP_ID('H', 'U', 'B'): return "GAI-Tronics, A Hubbell Company";
	case PNP_ID('H', 'U', 'K'): return "Hoffmann + Krippner GmbH";
	case PNP_ID('H', 'U', 'M'): return "IMP Electronics Ltd.";
	case PNP_ID('H', 'V', 'R'): return "HTC Corportation";
	case PNP_ID('H', 'W', 'A'): return "Harris Canada Inc";
	case PNP_ID('H', 'W', 'C'): return "DBA Hans Wedemeyer";
	case PNP_ID('H', 'W', 'D'): return "Highwater Designs Ltd";
	case PNP_ID('H', 'W', 'P'): return "Hewlett Packard";
	case PNP_ID('H', 'W', 'V'): return "Huawei Technologies Co., Inc.";
	case PNP_ID('H', 'X', 'M'): return "Hexium Ltd.";
	case PNP_ID('H', 'Y', 'C'): return "Hypercope Gmbh Aachen";
	case PNP_ID('H', 'Y', 'D'): return "Hydis Technologies.Co.,LTD";
	case PNP_ID('H', 'Y', 'L'): return "Shanghai Chai Ming Huang Info&Tech Co, Ltd";
	case PNP_ID('H', 'Y', 'O'): return "HYC CO., LTD.";
	case PNP_ID('H', 'Y', 'P'): return "Hyphen Ltd";
	case PNP_ID('H', 'Y', 'R'): return "Hypertec Pty Ltd";
	case PNP_ID('H', 'Y', 'T'): return "Heng Yu Technology (HK) Limited";
	case PNP_ID('H', 'Y', 'V'): return "Hynix Semiconductor";
	case PNP_ID('I', 'A', 'D'): return "IAdea Corporation";
	case PNP_ID('I', 'A', 'F'): return "Institut f r angewandte Funksystemtechnik GmbH";
	case PNP_ID('I', 'A', 'I'): return "Integration Associates, Inc.";
	case PNP_ID('I', 'A', 'T'): return "IAT Germany GmbH";
	case PNP_ID('I', 'B', 'C'): return "Integrated Business Systems";
	case PNP_ID('I', 'B', 'I'): return "INBINE.CO.LTD";
	case PNP_ID('I', 'B', 'M'): return "IBM Brasil";
	case PNP_ID('I', 'B', 'P'): return "IBP Instruments GmbH";
	case PNP_ID('I', 'B', 'R'): return "IBR GmbH";
	case PNP_ID('I', 'C', 'A'): return "ICA Inc";
	case PNP_ID('I', 'C', 'C'): return "BICC Data Networks Ltd";
	case PNP_ID('I', 'C', 'D'): return "ICD Inc";
	case PNP_ID('I', 'C', 'E'): return "IC Ensemble";
	case PNP_ID('I', 'C', 'I'): return "Infotek Communication Inc";
	case PNP_ID('I', 'C', 'M'): return "Intracom SA";
	case PNP_ID('I', 'C', 'N'): return "Sanyo Icon";
	case PNP_ID('I', 'C', 'O'): return "Intel Corp";
	case PNP_ID('I', 'C', 'P'): return "ICP Electronics, Inc./iEi Technology Corp.";
	case PNP_ID('I', 'C', 'R'): return "Icron";
	case PNP_ID('I', 'C', 'S'): return "Integrated Circuit Systems";
	case PNP_ID('I', 'C', 'V'): return "Inside Contactless";
	case PNP_ID('I', 'C', 'X'): return "ICCC A/S";
	case PNP_ID('I', 'D', 'C'): return "International Datacasting Corporation";
	case PNP_ID('I', 'D', 'E'): return "IDE Associates";
	case PNP_ID('I', 'D', 'K'): return "IDK Corporation";
	case PNP_ID('I', 'D', 'N'): return "Idneo Technologies";
	case PNP_ID('I', 'D', 'O'): return "IDEO Product Development";
	case PNP_ID('I', 'D', 'P'): return "Integrated Device Technology, Inc.";
	case PNP_ID('I', 'D', 'S'): return "Interdigital Sistemas de Informacao";
	case PNP_ID('I', 'D', 'T'): return "International Display Technology";
	case PNP_ID('I', 'D', 'X'): return "IDEXX Labs";
	case PNP_ID('I', 'E', 'C'): return "Interlace Engineering Corporation";
	case PNP_ID('I', 'E', 'E'): return "IEE";
	case PNP_ID('I', 'E', 'I'): return "Interlink Electronics";
	case PNP_ID('I', 'F', 'S'): return "In Focus Systems Inc";
	case PNP_ID('I', 'F', 'T'): return "Informtech";
	case PNP_ID('I', 'F', 'X'): return "Infineon Technologies AG";
	case PNP_ID('I', 'F', 'Z'): return "Infinite Z";
	case PNP_ID('I', 'G', 'C'): return "Intergate Pty Ltd";
	case PNP_ID('I', 'G', 'M'): return "IGM Communi";
	case PNP_ID('I', 'H', 'E'): return "InHand Electronics";
	case PNP_ID('I', 'I', 'C'): return "ISIC Innoscan Industrial Computers A/S";
	case PNP_ID('I', 'I', 'I'): return "Intelligent Instrumentation";
	case PNP_ID('I', 'I', 'N'): return "IINFRA Co., Ltd";
	case PNP_ID('I', 'I', 'T'): return "Informatik Information Technologies";
	case PNP_ID('I', 'K', 'E'): return "Ikegami Tsushinki Co. Ltd.";
	case PNP_ID('I', 'K', 'S'): return "Ikos Systems Inc";
	case PNP_ID('I', 'L', 'C'): return "Image Logic Corporation";
	case PNP_ID('I', 'L', 'S'): return "Innotech Corporation";
	case PNP_ID('I', 'M', 'A'): return "Imagraph";
	case PNP_ID('I', 'M', 'B'): return "ART s.r.l.";
	case PNP_ID('I', 'M', 'C'): return "IMC Networks";
	case PNP_ID('I', 'M', 'D'): return "ImasDe Canarias S.A.";
	case PNP_ID('I', 'M', 'E'): return "Imagraph";
	case PNP_ID('I', 'M', 'F'): return "Immersive Audio Technologies France";
	case PNP_ID('I', 'M', 'G'): return "IMAGENICS Co., Ltd.";
	case PNP_ID('I', 'M', 'I'): return "International Microsystems Inc";
	case PNP_ID('I', 'M', 'M'): return "Immersion Corporation";
	case PNP_ID('I', 'M', 'N'): return "Impossible Production";
	case PNP_ID('I', 'M', 'P'): return "Impinj";
	case PNP_ID('I', 'M', 'T'): return "Inmax Technology Corporation";
	case PNP_ID('I', 'M', 'X'): return "arpara Technology Co., Ltd.";
	case PNP_ID('I', 'N', 'A'): return "Inventec Corporation";
	case PNP_ID('I', 'N', 'C'): return "Home Row Inc";
	case PNP_ID('I', 'N', 'D'): return "ILC";
	case PNP_ID('I', 'N', 'E'): return "Inventec Electronics (M) Sdn. Bhd.";
	case PNP_ID('I', 'N', 'F'): return "Inframetrics Inc";
	case PNP_ID('I', 'N', 'G'): return "Integraph Corporation";
	case PNP_ID('I', 'N', 'I'): return "Initio Corporation";
	case PNP_ID('I', 'N', 'K'): return "Indtek Co., Ltd.";
	case PNP_ID('I', 'N', 'L'): return "InnoLux Display Corporation";
	case PNP_ID('I', 'N', 'M'): return "InnoMedia Inc";
	case PNP_ID('I', 'N', 'N'): return "Innovent Systems, Inc.";
	case PNP_ID('I', 'N', 'O'): return "Innolab Pte Ltd";
	case PNP_ID('I', 'N', 'P'): return "Interphase Corporation";
	case PNP_ID('I', 'N', 'S'): return "Ines GmbH";
	case PNP_ID('I', 'N', 'T'): return "Interphase Corporation";
	case PNP_ID('i', 'n', 'u'): return "Inovatec S.p.A.";
	case PNP_ID('I', 'N', 'V'): return "Inviso, Inc.";
	case PNP_ID('I', 'N', 'X'): return "Communications Supply Corporation (A division of WESCO)";
	case PNP_ID('I', 'N', 'Z'): return "Best Buy";
	case PNP_ID('I', 'O', 'A'): return "CRE Technology Corporation";
	case PNP_ID('I', 'O', 'C'): return "Guangxi Century Innovation Display Electronics Co., Ltd";
	case PNP_ID('I', 'O', 'D'): return "I-O Data Device Inc";
	case PNP_ID('I', 'O', 'M'): return "Iomega";
	case PNP_ID('I', 'O', 'N'): return "Inside Out Networks";
	case PNP_ID('I', 'O', 'S'): return "i-O Display System";
	case PNP_ID('I', 'O', 'T'): return "I/OTech Inc";
	case PNP_ID('I', 'P', 'C'): return "IPC Corporation";
	case PNP_ID('I', 'P', 'D'): return "Industrial Products Design, Inc.";
	case PNP_ID('I', 'P', 'I'): return "Intelligent Platform Management Interface (IPMI) forum (Intel, HP, NEC, Dell)";
	case PNP_ID('I', 'P', 'M'): return "IPM Industria Politecnica Meridionale SpA";
	case PNP_ID('I', 'P', 'N'): return "Performance Technologies";
	case PNP_ID('I', 'P', 'P'): return "IP Power Technologies GmbH";
	case PNP_ID('I', 'P', 'Q'): return "IP3 Technology Ltd.";
	case PNP_ID('I', 'P', 'R'): return "Ithaca Peripherals";
	case PNP_ID('I', 'P', 'S'): return "IPS, Inc. (Intellectual Property Solutions, Inc.)";
	case PNP_ID('I', 'P', 'T'): return "International Power Technologies";
	case PNP_ID('I', 'P', 'W'): return "IPWireless, Inc";
	case PNP_ID('I', 'Q', 'I'): return "IneoQuest Technologies, Inc";
	case PNP_ID('I', 'Q', 'T'): return "IMAGEQUEST Co., Ltd";
	case PNP_ID('I', 'R', 'D'): return "Irdata";
	case PNP_ID('I', 'S', 'A'): return "Symbol Technologies";
	case PNP_ID('I', 'S', 'C'): return "Id3 Semiconductors";
	case PNP_ID('I', 'S', 'G'): return "Insignia Solutions Inc";
	case PNP_ID('I', 'S', 'I'): return "Interface Solutions";
	case PNP_ID('I', 'S', 'L'): return "Isolation Systems";
	case PNP_ID('I', 'S', 'M'): return "Image Stream Medical";
	case PNP_ID('I', 'S', 'P'): return "IntreSource Systems Pte Ltd";
	case PNP_ID('I', 'S', 'R'): return "INSIS Co., LTD.";
	case PNP_ID('I', 'S', 'S'): return "ISS Inc";
	case PNP_ID('I', 'S', 'T'): return "Intersolve Technologies";
	case PNP_ID('I', 'S', 'Y'): return "International Integrated Systems,Inc.(IISI)";
	case PNP_ID('I', 'T', 'A'): return "Itausa Export North America";
	case PNP_ID('I', 'T', 'C'): return "Intercom Inc";
	case PNP_ID('I', 'T', 'D'): return "Internet Technology Corporation";
	case PNP_ID('I', 'T', 'E'): return "Integrated Tech Express Inc";
	case PNP_ID('I', 'T', 'I'): return "VanErum Group";
	case PNP_ID('I', 'T', 'K'): return "ITK Telekommunikation AG";
	case PNP_ID('I', 'T', 'L'): return "Inter-Tel";
	case PNP_ID('I', 'T', 'M'): return "ITM inc.";
	case PNP_ID('I', 'T', 'N'): return "The NTI Group";
	case PNP_ID('I', 'T', 'P'): return "IT-PRO Consulting und Systemhaus GmbH";
	case PNP_ID('I', 'T', 'R'): return "Infotronic America, Inc.";
	case PNP_ID('I', 'T', 'S'): return "IDTECH";
	case PNP_ID('I', 'T', 'T'): return "I&T Telecom.";
	case PNP_ID('I', 'T', 'X'): return "integrated Technology Express Inc";
	case PNP_ID('I', 'U', 'C'): return "ICSL";
	case PNP_ID('I', 'V', 'I'): return "Intervoice Inc";
	case PNP_ID('I', 'V', 'M'): return "Iiyama North America";
	case PNP_ID('I', 'V', 'O'): return "InfoVision Optoelectronics (Kunshan) Co.,Ltd China";
	case PNP_ID('I', 'V', 'R'): return "Inlife-Handnet Co., Ltd.";
	case PNP_ID('I', 'V', 'S'): return "Intevac Photonics Inc.";
	case PNP_ID('I', 'W', 'R'): return "Icuiti Corporation";
	case PNP_ID('I', 'W', 'X'): return "Intelliworxx, Inc.";
	case PNP_ID('I', 'X', 'D'): return "Intertex Data AB";
	case PNP_ID('I', 'X', 'N'): return "Shenzhen Inet Mobile Internet Technology Co., LTD";
	case PNP_ID('J', 'A', 'C'): return "Astec Inc";
	case PNP_ID('J', 'A', 'E'): return "Japan Aviation Electronics Industry, Limited";
	case PNP_ID('J', 'A', 'S'): return "Janz Automationssysteme AG";
	case PNP_ID('J', 'A', 'T'): return "Jaton Corporation";
	case PNP_ID('J', 'A', 'Z'): return "Carrera Computer Inc";
	case PNP_ID('J', 'C', 'E'): return "Jace Tech Inc";
	case PNP_ID('J', 'D', 'I'): return "Japan Display Inc.";
	case PNP_ID('J', 'D', 'L'): return "Japan Digital Laboratory Co.,Ltd.";
	case PNP_ID('J', 'E', 'M'): return "Japan E.M.Solutions Co., Ltd.";
	case PNP_ID('J', 'E', 'N'): return "N-Vision";
	case PNP_ID('J', 'E', 'T'): return "JET POWER TECHNOLOGY CO., LTD.";
	case PNP_ID('J', 'F', 'X'): return "Jones Futurex Inc";
	case PNP_ID('J', 'G', 'D'): return "University College";
	case PNP_ID('J', 'I', 'C'): return "Jaeik Information & Communication Co., Ltd.";
	case PNP_ID('J', 'K', 'C'): return "JVC KENWOOD Corporation";
	case PNP_ID('J', 'L', 'K'): return "UNIONMAN TECHNOLOGY CO., LTD";
	case PNP_ID('J', 'M', 'T'): return "Micro Technical Company Ltd";
	case PNP_ID('J', 'P', 'C'): return "JPC Technology Limited";
	case PNP_ID('J', 'P', 'W'): return "Wallis Hamilton Industries";
	case PNP_ID('J', 'Q', 'E'): return "CNet Technical Inc";
	case PNP_ID('J', 'S', 'D'): return "JS DigiTech, Inc";
	case PNP_ID('J', 'S', 'I'): return "Jupiter Systems, Inc.";
	case PNP_ID('J', 'S', 'K'): return "SANKEN ELECTRIC CO., LTD";
	case PNP_ID('J', 'T', 'S'): return "JS Motorsports";
	case PNP_ID('J', 'T', 'Y'): return "jetway security micro,inc";
	case PNP_ID('J', 'U', 'K'): return "Janich & Klass Computertechnik GmbH";
	case PNP_ID('J', 'U', 'P'): return "Jupiter Systems";
	case PNP_ID('J', 'V', 'C'): return "JVC";
	case PNP_ID('J', 'W', 'D'): return "Video International Inc.";
	case PNP_ID('J', 'W', 'L'): return "Jewell Instruments, LLC";
	case PNP_ID('J', 'W', 'S'): return "JWSpencer & Co.";
	case PNP_ID('J', 'W', 'Y'): return "Jetway Information Co., Ltd";
	case PNP_ID('K', 'A', 'R'): return "Karna";
	case PNP_ID('K', 'B', 'I'): return "Kidboard Inc";
	case PNP_ID('K', 'B', 'L'): return "Kobil Systems GmbH";
	case PNP_ID('K', 'C', 'D'): return "Chunichi Denshi Co.,LTD.";
	case PNP_ID('K', 'C', 'L'): return "Keycorp Ltd";
	case PNP_ID('K', 'D', 'E'): return "KDE";
	case PNP_ID('K', 'D', 'K'): return "Kodiak Tech";
	case PNP_ID('K', 'D', 'M'): return "Korea Data Systems Co., Ltd.";
	case PNP_ID('K', 'D', 'S'): return "KDS USA";
	case PNP_ID('K', 'D', 'T'): return "KDDI Technology Corporation";
	case PNP_ID('K', 'E', 'C'): return "Kyushu Electronics Systems Inc";
	case PNP_ID('K', 'E', 'M'): return "Kontron Embedded Modules GmbH";
	case PNP_ID('K', 'E', 'S'): return "Kesa Corporation";
	case PNP_ID('K', 'E', 'U'): return "Kontron Europe GmbH";
	case PNP_ID('K', 'E', 'Y'): return "Key Tech Inc";
	case PNP_ID('K', 'F', 'C'): return "SCD Tech";
	case PNP_ID('K', 'F', 'E'): return "Komatsu Forest";
	case PNP_ID('K', 'F', 'X'): return "Kofax Image Products";
	case PNP_ID('K', 'G', 'I'): return "Klipsch Group, Inc";
	case PNP_ID('K', 'G', 'L'): return "KEISOKU GIKEN Co.,Ltd.";
	case PNP_ID('K', 'G', 'N'): return "KOGAN AUSTRALIA PTY LTD";
	case PNP_ID('K', 'I', 'O'): return "Kionix, Inc.";
	case PNP_ID('K', 'I', 'S'): return "KiSS Technology A/S";
	case PNP_ID('K', 'L', 'T'): return "Colorlight";
	case PNP_ID('K', 'M', 'C'): return "Mitsumi Company Ltd";
	case PNP_ID('K', 'M', 'E'): return "KIMIN Electronics Co., Ltd.";
	case PNP_ID('K', 'M', 'L'): return "Kensington Microware Ltd";
	case PNP_ID('K', 'M', 'R'): return "Kramer Electronics Ltd. International";
	case PNP_ID('K', 'N', 'C'): return "Konica corporation";
	case PNP_ID('K', 'N', 'X'): return "Nutech Marketing PTL";
	case PNP_ID('K', 'O', 'B'): return "Kobil Systems GmbH";
	case PNP_ID('K', 'O', 'D'): return "Eastman Kodak Company";
	case PNP_ID('K', 'O', 'E'): return "KOLTER ELECTRONIC";
	case PNP_ID('K', 'O', 'L'): return "Kollmorgen Motion Technologies Group";
	case PNP_ID('K', 'O', 'M'): return "Kontron GmbH";
	case PNP_ID('K', 'O', 'P'): return "Kopin Corporation";
	case PNP_ID('K', 'O', 'U'): return "KOUZIRO Co.,Ltd.";
	case PNP_ID('K', 'O', 'W'): return "KOWA Company,LTD.";
	case PNP_ID('K', 'P', 'C'): return "King Phoenix Company";
	case PNP_ID('K', 'P', 'T'): return "TPK Holding Co., Ltd";
	case PNP_ID('K', 'R', 'L'): return "Krell Industries Inc.";
	case PNP_ID('K', 'R', 'M'): return "Kroma Telecom";
	case PNP_ID('K', 'R', 'Y'): return "Kroy LLC";
	case PNP_ID('K', 'S', 'C'): return "Kinetic Systems Corporation";
	case PNP_ID('K', 'S', 'G'): return "KUPA China Shenzhen Micro Technology Co., Ltd. Gold Institute";
	case PNP_ID('K', 'S', 'L'): return "Karn Solutions Ltd.";
	case PNP_ID('K', 'S', 'X'): return "King Tester Corporation";
	case PNP_ID('K', 'T', 'C'): return "Kingston Tech Corporation";
	case PNP_ID('K', 'T', 'D'): return "Takahata Electronics Co.,Ltd.";
	case PNP_ID('K', 'T', 'E'): return "K-Tech";
	case PNP_ID('K', 'T', 'G'): return "Kayser-Threde GmbH";
	case PNP_ID('K', 'T', 'I'): return "Konica Technical Inc";
	case PNP_ID('K', 'T', 'K'): return "Key Tronic Corporation";
	case PNP_ID('K', 'T', 'N'): return "Katron Tech Inc";
	case PNP_ID('K', 'T', 'S'): return "Kyokko Communication System Co., Ltd.";
	case PNP_ID('K', 'U', 'R'): return "Kurta Corporation";
	case PNP_ID('K', 'V', 'A'): return "Kvaser AB";
	case PNP_ID('K', 'V', 'X'): return "KeyView";
	case PNP_ID('K', 'W', 'D'): return "Kenwood Corporation";
	case PNP_ID('K', 'Y', 'C'): return "Kyocera Corporation";
	case PNP_ID('K', 'Y', 'E'): return "KYE Syst Corporation";
	case PNP_ID('K', 'Y', 'K'): return "Samsung Electronics America Inc";
	case PNP_ID('K', 'Y', 'N'): return "KEYENCE CORPORATION";
	case PNP_ID('K', 'Z', 'I'): return "K-Zone International co. Ltd.";
	case PNP_ID('K', 'Z', 'N'): return "K-Zone International";
	case PNP_ID('L', 'A', 'B'): return "ACT Labs Ltd";
	case PNP_ID('L', 'A', 'C'): return "LaCie";
	case PNP_ID('L', 'A', 'F'): return "Microline";
	case PNP_ID('L', 'A', 'G'): return "Laguna Systems";
	case PNP_ID('L', 'A', 'N'): return "Sodeman Lancom Inc";
	case PNP_ID('L', 'A', 'S'): return "LASAT Comm. A/S";
	case PNP_ID('L', 'A', 'V'): return "Lava Computer MFG Inc";
	case PNP_ID('L', 'B', 'C'): return "LABAU Technology Corp.";
	case PNP_ID('L', 'B', 'O'): return "Lubosoft";
	case PNP_ID('L', 'C', 'C'): return "LCI";
	case PNP_ID('L', 'C', 'D'): return "Toshiba Matsushita Display Technology Co., Ltd";
	case PNP_ID('L', 'C', 'E'): return "La Commande Electronique";
	case PNP_ID('L', 'C', 'I'): return "Lite-On Communication Inc";
	case PNP_ID('L', 'C', 'M'): return "Latitude Comm.";
	case PNP_ID('L', 'C', 'N'): return "LEXICON";
	case PNP_ID('L', 'C', 'P'): return "Silent Power Electronics GmbH";
	case PNP_ID('L', 'C', 'S'): return "Longshine Electronics Company";
	case PNP_ID('L', 'C', 'T'): return "Labcal Technologies";
	case PNP_ID('L', 'D', 'N'): return "Laserdyne Technologies";
	case PNP_ID('L', 'D', 'T'): return "LogiDataTech Electronic GmbH";
	case PNP_ID('L', 'E', 'C'): return "Lectron Company Ltd";
	case PNP_ID('L', 'E', 'D'): return "Long Engineering Design Inc";
	case PNP_ID('L', 'E', 'G'): return "Legerity, Inc";
	case PNP_ID('L', 'E', 'N'): return "Lenovo Group Limited";
	case PNP_ID('L', 'E', 'O'): return "First International Computer Inc";
	case PNP_ID('L', 'E', 'X'): return "Lexical Ltd";
	case PNP_ID('L', 'G', 'C'): return "Logic Ltd";
	case PNP_ID('L', 'G', 'D'): return "LG Display";
	case PNP_ID('L', 'G', 'I'): return "Logitech Inc";
	case PNP_ID('L', 'G', 'S'): return "LG Semicom Company Ltd";
	case PNP_ID('L', 'G', 'X'): return "Lasergraphics, Inc.";
	case PNP_ID('L', 'H', 'A'): return "Lars Haagh ApS";
	case PNP_ID('L', 'H', 'C'): return "Beihai Century Joint Innovation Technology Co.,Ltd";
	case PNP_ID('L', 'H', 'E'): return "Lung Hwa Electronics Company Ltd";
	case PNP_ID('L', 'H', 'T'): return "Lighthouse Technologies Limited";
	case PNP_ID('L', 'I', 'N'): return "Lenovo Beijing Co. Ltd.";
	case PNP_ID('L', 'I', 'P'): return "Linked IP GmbH";
	case PNP_ID('L', 'I', 'S'): return "Life is Style Inc.";
	case PNP_ID('L', 'I', 'T'): return "Lithics Silicon Technology";
	case PNP_ID('L', 'J', 'X'): return "Datalogic Corporation";
	case PNP_ID('L', 'K', 'M'): return "Likom Technology Sdn. Bhd.";
	case PNP_ID('L', 'L', 'L'): return "L-3 Communications";
	case PNP_ID('L', 'L', 'T'): return "LUMINO Licht Elektronik GmbH";
	case PNP_ID('L', 'M', 'G'): return "Lucent Technologies";
	case PNP_ID('L', 'M', 'I'): return "Lexmark Int'l Inc";
	case PNP_ID('L', 'M', 'P'): return "Leda Media Products";
	case PNP_ID('L', 'M', 'S'): return "Lumens Digital Optics Inc.";
	case PNP_ID('L', 'M', 'T'): return "Laser Master";
	case PNP_ID('L', 'N', 'C'): return "Lincoln Technology Solutions";
	case PNP_ID('L', 'N', 'D'): return "Land Computer Company Ltd";
	case PNP_ID('L', 'N', 'K'): return "Link Tech Inc";
	case PNP_ID('L', 'N', 'R'): return "Linear Systems Ltd.";
	case PNP_ID('L', 'N', 'T'): return "LANETCO International";
	case PNP_ID('L', 'N', 'V'): return "Lenovo";
	case PNP_ID('L', 'N', 'X'): return "The Linux Foundation";
	case PNP_ID('L', 'O', 'C'): return "Locamation B.V.";
	case PNP_ID('L', 'O', 'E'): return "Loewe Opta GmbH";
	case PNP_ID('L', 'O', 'G'): return "Logicode Technology Inc";
	case PNP_ID('L', 'O', 'L'): return "Litelogic Operations Ltd";
	case PNP_ID('L', 'P', 'E'): return "El-PUSK Co., Ltd.";
	case PNP_ID('L', 'P', 'I'): return "Design Technology";
	case PNP_ID('L', 'P', 'L'): return "LG Philips";
	case PNP_ID('L', 'S', 'C'): return "LifeSize Communications";
	case PNP_ID('L', 'S', 'D'): return "Intersil Corporation";
	case PNP_ID('L', 'S', 'I'): return "Loughborough Sound Images";
	case PNP_ID('L', 'S', 'J'): return "LSI Japan Company Ltd";
	case PNP_ID('L', 'S', 'L'): return "Logical Solutions";
	case PNP_ID('L', 'S', 'P'): return "Lightspace Technologies";
	case PNP_ID('L', 'S', 'Y'): return "LSI Systems Inc";
	case PNP_ID('L', 'T', 'C'): return "Labtec Inc";
	case PNP_ID('L', 'T', 'I'): return "Jongshine Tech Inc";
	case PNP_ID('L', 'T', 'K'): return "Lucidity Technology Company Ltd";
	case PNP_ID('L', 'T', 'N'): return "Litronic Inc";
	case PNP_ID('L', 'T', 'S'): return "LTS Scale LLC";
	case PNP_ID('L', 'T', 'V'): return "Leitch Technology International Inc.";
	case PNP_ID('L', 'T', 'W'): return "Lightware, Inc";
	case PNP_ID('L', 'U', 'C'): return "Lucent Technologies";
	case PNP_ID('L', 'U', 'M'): return "Lumagen, Inc.";
	case PNP_ID('L', 'U', 'X'): return "Luxxell Research Inc";
	case PNP_ID('L', 'V', 'I'): return "LVI Low Vision International AB";
	case PNP_ID('L', 'W', 'C'): return "Labway Corporation";
	case PNP_ID('L', 'W', 'R'): return "Lightware Visual Engineering";
	case PNP_ID('L', 'W', 'W'): return "Lanier Worldwide";
	case PNP_ID('L', 'X', 'C'): return "LXCO Technologies AG";
	case PNP_ID('L', 'X', 'N'): return "Luxeon";
	case PNP_ID('L', 'X', 'S'): return "ELEA CardWare";
	case PNP_ID('L', 'Z', 'X'): return "Lightwell Company Ltd";
	case PNP_ID('M', 'A', 'C'): return "MAC System Company Ltd";
	case PNP_ID('M', 'A', 'D'): return "Xedia Corporation";
	case PNP_ID('M', 'A', 'E'): return "Maestro Pty Ltd";
	case PNP_ID('M', 'A', 'G'): return "MAG InnoVision";
	case PNP_ID('M', 'A', 'I'): return "Mutoh America Inc";
	case PNP_ID('M', 'A', 'L'): return "Meridian Audio Ltd";
	case PNP_ID('M', 'A', 'N'): return "LGIC";
	case PNP_ID('M', 'A', 'S'): return "Mass Inc.";
	case PNP_ID('M', 'A', 'T'): return "Panasonic Connect Co.,Ltd.";
	case PNP_ID('M', 'A', 'X'): return "Rogen Tech Distribution Inc";
	case PNP_ID('M', 'A', 'Y'): return "Maynard Electronics";
	case PNP_ID('M', 'A', 'Z'): return "MAZeT GmbH";
	case PNP_ID('M', 'B', 'C'): return "MBC";
	case PNP_ID('M', 'B', 'D'): return "Microbus PLC";
	case PNP_ID('M', 'B', 'M'): return "Marshall Electronics";
	case PNP_ID('M', 'B', 'V'): return "Moreton Bay";
	case PNP_ID('M', 'C', 'A'): return "American Nuclear Systems Inc";
	case PNP_ID('M', 'C', 'C'): return "Micro Industries";
	case PNP_ID('M', 'C', 'D'): return "McDATA Corporation";
	case PNP_ID('M', 'C', 'E'): return "Metz-Werke GmbH & Co KG";
	case PNP_ID('M', 'C', 'G'): return "Motorola Computer Group";
	case PNP_ID('M', 'C', 'I'): return "Micronics Computers";
	case PNP_ID('M', 'C', 'J'): return "Medicaroid Corporation";
	case PNP_ID('M', 'C', 'L'): return "Motorola Communications Israel";
	case PNP_ID('M', 'C', 'M'): return "Metricom Inc";
	case PNP_ID('M', 'C', 'N'): return "Micron Electronics Inc";
	case PNP_ID('M', 'C', 'O'): return "Motion Computing Inc.";
	case PNP_ID('M', 'C', 'P'): return "Magni Systems Inc";
	case PNP_ID('M', 'C', 'Q'): return "Mat's Computers";
	case PNP_ID('M', 'C', 'R'): return "Marina Communicaitons";
	case PNP_ID('M', 'C', 'S'): return "Micro Computer Systems";
	case PNP_ID('M', 'C', 'T'): return "Microtec";
	case PNP_ID('M', 'C', 'X'): return "Millson Custom Solutions Inc.";
	case PNP_ID('M', 'D', 'A'): return "Media4 Inc";
	case PNP_ID('M', 'D', 'C'): return "Midori Electronics";
	case PNP_ID('M', 'D', 'D'): return "MODIS";
	case PNP_ID('M', 'D', 'F'): return "MILDEF AB";
	case PNP_ID('M', 'D', 'G'): return "Madge Networks";
	case PNP_ID('M', 'D', 'I'): return "Micro Design Inc";
	case PNP_ID('M', 'D', 'K'): return "Mediatek Corporation";
	case PNP_ID('M', 'D', 'O'): return "Panasonic";
	case PNP_ID('M', 'D', 'R'): return "Medar Inc";
	case PNP_ID('M', 'D', 'S'): return "Micro Display Systems Inc";
	case PNP_ID('M', 'D', 'T'): return "Magus Data Tech";
	case PNP_ID('M', 'D', 'V'): return "MET Development Inc";
	case PNP_ID('M', 'D', 'X'): return "MicroDatec GmbH";
	case PNP_ID('M', 'D', 'Y'): return "Microdyne Inc";
	case PNP_ID('M', 'E', 'C'): return "Mega System Technologies Inc";
	case PNP_ID('M', 'E', 'D'): return "Messeltronik Dresden GmbH";
	case PNP_ID('M', 'E', 'E'): return "Mitsubishi Electric Engineering Co., Ltd.";
	case PNP_ID('M', 'E', 'G'): return "Abeam Tech Ltd.";
	case PNP_ID('M', 'E', 'I'): return "Panasonic Industry Company";
	case PNP_ID('M', 'E', 'J'): return "Mac-Eight Co., LTD.";
	case PNP_ID('M', 'E', 'K'): return "Mediaedge Corporation";
	case PNP_ID('M', 'E', 'L'): return "Mitsubishi Electric Corporation";
	case PNP_ID('M', 'E', 'N'): return "MEN Mikroelectronik Nueruberg GmbH";
	case PNP_ID('M', 'E', 'P'): return "Meld Technology";
	case PNP_ID('M', 'E', 'Q'): return "Matelect Ltd.";
	case PNP_ID('M', 'E', 'T'): return "Metheus Corporation";
	case PNP_ID('M', 'E', 'U'): return "MPL AG, Elektronik-Unternehmen";
	case PNP_ID('M', 'E', 'X'): return "MSC Vertriebs GmbH";
	case PNP_ID('M', 'F', 'G'): return "MicroField Graphics Inc";
	case PNP_ID('M', 'F', 'I'): return "Micro Firmware";
	case PNP_ID('M', 'F', 'R'): return "MediaFire Corp.";
	case PNP_ID('M', 'G', 'A'): return "Mega System Technologies, Inc.";
	case PNP_ID('M', 'G', 'C'): return "Mentor Graphics Corporation";
	case PNP_ID('M', 'G', 'E'): return "Schneider Electric S.A.";
	case PNP_ID('M', 'G', 'L'): return "M-G Technology Ltd";
	case PNP_ID('M', 'G', 'T'): return "Megatech R & D Company";
	case PNP_ID('M', 'H', 'Q'): return "Moxa Inc.";
	case PNP_ID('M', 'I', 'C'): return "Micom Communications Inc";
	case PNP_ID('M', 'I', 'D'): return "miro Displays";
	case PNP_ID('M', 'I', 'I'): return "Mitec Inc";
	case PNP_ID('M', 'I', 'L'): return "Marconi Instruments Ltd";
	case PNP_ID('M', 'I', 'M'): return "Mimio – A Newell Rubbermaid Company";
	case PNP_ID('M', 'I', 'N'): return "Minicom Digital Signage";
	case PNP_ID('M', 'I', 'P'): return "micronpc.com";
	case PNP_ID('M', 'I', 'R'): return "Miro Computer Prod.";
	case PNP_ID('M', 'I', 'S'): return "Modular Industrial Solutions Inc";
	case PNP_ID('M', 'I', 'T'): return "MCM Industrial Technology GmbH";
	case PNP_ID('M', 'I', 'V'): return "MicroImage Video Systems";
	case PNP_ID('M', 'J', 'I'): return "MARANTZ JAPAN, INC.";
	case PNP_ID('M', 'J', 'S'): return "MJS Designs";
	case PNP_ID('M', 'K', 'C'): return "Media Tek Inc.";
	case PNP_ID('M', 'K', 'S'): return "MK Seiko Co., Ltd.";
	case PNP_ID('M', 'K', 'T'): return "MICROTEK Inc.";
	case PNP_ID('M', 'K', 'V'): return "Trtheim Technology";
	case PNP_ID('M', 'L', 'C'): return "MILCOTS";
	case PNP_ID('M', 'L', 'D'): return "Deep Video Imaging Ltd";
	case PNP_ID('M', 'L', 'G'): return "Micrologica AG";
	case PNP_ID('M', 'L', 'I'): return "McIntosh Laboratory Inc.";
	case PNP_ID('M', 'L', 'L'): return "Millogic Ltd.";
	case PNP_ID('M', 'L', 'M'): return "Millennium Engineering Inc";
	case PNP_ID('M', 'L', 'N'): return "Mark Levinson";
	case PNP_ID('M', 'L', 'P'): return "Magic Leap";
	case PNP_ID('M', 'L', 'S'): return "Milestone EPE";
	case PNP_ID('M', 'L', 'T'): return "Wanlida Group Co., Ltd.";
	case PNP_ID('M', 'L', 'X'): return "Mylex Corporation";
	case PNP_ID('M', 'M', 'A'): return "Micromedia AG";
	case PNP_ID('M', 'M', 'D'): return "Micromed Biotecnologia Ltd";
	case PNP_ID('M', 'M', 'F'): return "Minnesota Mining and Manufacturing";
	case PNP_ID('M', 'M', 'I'): return "Multimax";
	case PNP_ID('M', 'M', 'M'): return "Electronic Measurements";
	case PNP_ID('M', 'M', 'N'): return "MiniMan Inc";
	case PNP_ID('M', 'M', 'S'): return "MMS Electronics";
	case PNP_ID('M', 'M', 'T'): return "MIMO Monitors";
	case PNP_ID('M', 'N', 'C'): return "Mini Micro Methods Ltd";
	case PNP_ID('M', 'N', 'I'): return "Marseille, Inc.";
	case PNP_ID('M', 'N', 'L'): return "Monorail Inc";
	case PNP_ID('M', 'N', 'P'): return "Microcom";
	case PNP_ID('M', 'N', 'S'): return "Maxnerva Technology Services Limited";
	case PNP_ID('M', 'O', 'C'): return "Matrix Orbital Corporation";
	case PNP_ID('M', 'O', 'D'): return "Modular Technology";
	case PNP_ID('M', 'O', 'K'): return "Moka International limited";
	case PNP_ID('M', 'O', 'M'): return "Momentum Data Systems";
	case PNP_ID('M', 'O', 'S'): return "Moses Corporation";
	case PNP_ID('M', 'O', 'T'): return "Motorola UDS";
	case PNP_ID('M', 'P', 'C'): return "M-Pact Inc";
	case PNP_ID('M', 'P', 'I'): return "Mediatrix Peripherals Inc";
	case PNP_ID('M', 'P', 'J'): return "Microlab";
	case PNP_ID('M', 'P', 'L'): return "Maple Research Inst. Company Ltd";
	case PNP_ID('M', 'P', 'N'): return "Mainpine Limited";
	case PNP_ID('M', 'P', 'S'): return "mps Software GmbH";
	case PNP_ID('M', 'P', 'V'): return "Megapixel Visual Realty";
	case PNP_ID('M', 'P', 'X'): return "Micropix Technologies, Ltd.";
	case PNP_ID('M', 'Q', 'P'): return "MultiQ Products AB";
	case PNP_ID('M', 'R', 'A'): return "Miranda Technologies Inc";
	case PNP_ID('M', 'R', 'C'): return "Marconi Simulation & Ty-Coch Way Training";
	case PNP_ID('M', 'R', 'D'): return "MicroDisplay Corporation";
	case PNP_ID('M', 'R', 'G'): return "Nreal";
	case PNP_ID('M', 'R', 'K'): return "Maruko & Company Ltd";
	case PNP_ID('M', 'R', 'L'): return "Miratel";
	case PNP_ID('M', 'R', 'O'): return "Medikro Oy";
	case PNP_ID('M', 'R', 'T'): return "Merging Technologies";
	case PNP_ID('M', 'S', 'A'): return "Micro Systemation AB";
	case PNP_ID('M', 'S', 'C'): return "Mouse Systems Corporation";
	case PNP_ID('M', 'S', 'D'): return "Datenerfassungs- und Informationssysteme";
	case PNP_ID('M', 'S', 'F'): return "M-Systems Flash Disk Pioneers";
	case PNP_ID('M', 'S', 'G'): return "MSI GmbH";
	case PNP_ID('M', 'S', 'H'): return "Microsoft";
	case PNP_ID('M', 'S', 'I'): return "Microstep";
	case PNP_ID('M', 'S', 'K'): return "Megasoft Inc";
	case PNP_ID('M', 'S', 'L'): return "MicroSlate Inc.";
	case PNP_ID('M', 'S', 'M'): return "Advanced Digital Systems";
	case PNP_ID('M', 'S', 'P'): return "Mistral Solutions [P] Ltd.";
	case PNP_ID('M', 'S', 'R'): return "MASPRO DENKOH Corp.";
	case PNP_ID('M', 'S', 'T'): return "MS Telematica";
	case PNP_ID('M', 'S', 'U'): return "motorola";
	case PNP_ID('M', 'S', 'V'): return "Mosgi Corporation";
	case PNP_ID('M', 'S', 'X'): return "Micomsoft Co., Ltd.";
	case PNP_ID('M', 'S', 'Y'): return "MicroTouch Systems Inc";
	case PNP_ID('M', 'T', 'A'): return "Meta Watch Ltd";
	case PNP_ID('M', 'T', 'B'): return "Media Technologies Ltd.";
	case PNP_ID('M', 'T', 'C'): return "Mars-Tech Corporation";
	case PNP_ID('M', 'T', 'D'): return "MindTech Display Co. Ltd";
	case PNP_ID('M', 'T', 'E'): return "MediaTec GmbH";
	case PNP_ID('M', 'T', 'H'): return "Micro-Tech Hearing Instruments";
	case PNP_ID('M', 'T', 'I'): return "MaxCom Technical Inc";
	case PNP_ID('M', 'T', 'J'): return "MicroTechnica Co.,Ltd.";
	case PNP_ID('M', 'T', 'K'): return "Microtek International Inc.";
	case PNP_ID('M', 'T', 'L'): return "Mitel Corporation";
	case PNP_ID('M', 'T', 'M'): return "Motium";
	case PNP_ID('M', 'T', 'N'): return "Mtron Storage Technology Co., Ltd.";
	case PNP_ID('M', 'T', 'R'): return "Mitron computer Inc";
	case PNP_ID('M', 'T', 'S'): return "Multi-Tech Systems";
	case PNP_ID('M', 'T', 'T'): return "Moore Threads Virtual Display";
	case PNP_ID('M', 'T', 'U'): return "Mark of the Unicorn Inc";
	case PNP_ID('M', 'T', 'X'): return "Matrox";
	case PNP_ID('M', 'U', 'D'): return "Multi-Dimension Institute";
	case PNP_ID('M', 'U', 'K'): return "Mainpine Limited";
	case PNP_ID('M', 'V', 'D'): return "Microvitec PLC";
	case PNP_ID('M', 'V', 'I'): return "Media Vision Inc";
	case PNP_ID('M', 'V', 'M'): return "SOBO VISION";
	case PNP_ID('M', 'V', 'N'): return "Meta Company";
	case PNP_ID('M', 'V', 'R'): return "MediCapture, Inc.";
	case PNP_ID('M', 'V', 'S'): return "Microvision";
	case PNP_ID('M', 'V', 'X'): return "COM 1";
	case PNP_ID('M', 'W', 'I'): return "Multiwave Innovation Pte Ltd";
	case PNP_ID('M', 'W', 'R'): return "mware";
	case PNP_ID('M', 'W', 'Y'): return "Microway Inc";
	case PNP_ID('M', 'X', 'D'): return "MaxData Computer GmbH & Co.KG";
	case PNP_ID('M', 'X', 'I'): return "Macronix Inc";
	case PNP_ID('M', 'X', 'L'): return "Hitachi Maxell, Ltd.";
	case PNP_ID('M', 'X', 'M'): return "C&T Solution Inc.";
	case PNP_ID('M', 'X', 'P'): return "Maxpeed Corporation";
	case PNP_ID('M', 'X', 'T'): return "Maxtech Corporation";
	case PNP_ID('M', 'X', 'V'): return "MaxVision Corporation";
	case PNP_ID('M', 'Y', 'A'): return "Monydata";
	case PNP_ID('M', 'Y', 'R'): return "Myriad Solutions Ltd";
	case PNP_ID('M', 'Y', 'X'): return "Micronyx Inc";
	case PNP_ID('N', 'A', 'C'): return "Ncast Corporation";
	case PNP_ID('N', 'A', 'D'): return "NAD Electronics";
	case PNP_ID('N', 'A', 'F'): return "NAFASAE INDIA Pvt. Ltd";
	case PNP_ID('N', 'A', 'K'): return "Nakano Engineering Co.,Ltd.";
	case PNP_ID('N', 'A', 'L'): return "Network Alchemy";
	case PNP_ID('N', 'A', 'T'): return "NaturalPoint Inc.";
	case PNP_ID('N', 'A', 'V'): return "Navigation Corporation";
	case PNP_ID('N', 'A', 'X'): return "Naxos Tecnologia";
	case PNP_ID('N', 'B', 'L'): return "N*Able Technologies Inc";
	case PNP_ID('N', 'B', 'S'): return "National Key Lab. on ISN";
	case PNP_ID('N', 'B', 'T'): return "NingBo Bestwinning Technology CO., Ltd";
	case PNP_ID('N', 'C', 'A'): return "Nixdorf Company";
	case PNP_ID('N', 'C', 'C'): return "NCR Corporation";
	case PNP_ID('N', 'C', 'E'): return "Norcent Technology, Inc.";
	case PNP_ID('N', 'C', 'I'): return "NewCom Inc";
	case PNP_ID('N', 'C', 'L'): return "NetComm Ltd";
	case PNP_ID('N', 'C', 'P'): return "Najing CEC Panda FPD Technology CO. ltd";
	case PNP_ID('N', 'C', 'R'): return "NCR Electronics";
	case PNP_ID('N', 'C', 'S'): return "Northgate Computer Systems";
	case PNP_ID('N', 'C', 'T'): return "NEC CustomTechnica, Ltd.";
	case PNP_ID('N', 'C', 'V'): return "NewCoSemi (Beijing) Technology CO.,Ltd.";
	case PNP_ID('N', 'D', 'C'): return "National DataComm Corporaiton";
	case PNP_ID('N', 'D', 'F'): return "NDF Special Light Products B.V.";
	case PNP_ID('N', 'D', 'I'): return "National Display Systems";
	case PNP_ID('N', 'D', 'K'): return "Naitoh Densei CO., LTD.";
	case PNP_ID('N', 'D', 'L'): return "Network Designers";
	case PNP_ID('N', 'D', 'S'): return "Nokia Data";
	case PNP_ID('N', 'E', 'C'): return "NEC Corporation";
	case PNP_ID('N', 'E', 'O'): return "NEO TELECOM CO.,LTD.";
	case PNP_ID('N', 'E', 'S'): return "INNES";
	case PNP_ID('N', 'E', 'T'): return "Mettler Toledo";
	case PNP_ID('N', 'E', 'U'): return "NEUROTEC - EMPRESA DE PESQUISA E DESENVOLVIMENTO EM BIOMEDICINA";
	case PNP_ID('N', 'E', 'X'): return "Nexgen Mediatech Inc.,";
	case PNP_ID('N', 'F', 'C'): return "BTC Korea Co., Ltd";
	case PNP_ID('N', 'F', 'S'): return "Number Five Software";
	case PNP_ID('N', 'G', 'C'): return "Network General";
	case PNP_ID('N', 'G', 'S'): return "A D S Exports";
	case PNP_ID('N', 'H', 'C'): return "New H3C Technology Co., Ltd.";
	case PNP_ID('N', 'H', 'T'): return "Vinci Labs";
	case PNP_ID('N', 'I', 'C'): return "National Instruments Corporation";
	case PNP_ID('N', 'I', 'S'): return "Nissei Electric Company";
	case PNP_ID('N', 'I', 'T'): return "Network Info Technology";
	case PNP_ID('N', 'I', 'X'): return "Seanix Technology Inc";
	case PNP_ID('N', 'L', 'C'): return "Next Level Communications";
	case PNP_ID('N', 'M', 'E'): return "Navico, Inc.";
	case PNP_ID('N', 'M', 'P'): return "Nokia Mobile Phones";
	case PNP_ID('N', 'M', 'S'): return "Natural Micro System";
	case PNP_ID('N', 'M', 'V'): return "NEC-Mitsubishi Electric Visual Systems Corporation";
	case PNP_ID('N', 'M', 'X'): return "Neomagic";
	case PNP_ID('N', 'N', 'C'): return "NNC";
	case PNP_ID('N', 'O', 'D'): return "3NOD Digital Technology Co. Ltd.";
	case PNP_ID('N', 'O', 'E'): return "NordicEye AB";
	case PNP_ID('N', 'O', 'I'): return "North Invent A/S";
	case PNP_ID('N', 'O', 'K'): return "Nokia Display Products";
	case PNP_ID('N', 'O', 'R'): return "Norand Corporation";
	case PNP_ID('N', 'O', 'T'): return "Not Limited Inc";
	case PNP_ID('N', 'P', 'A'): return "Arvanics";
	case PNP_ID('N', 'P', 'I'): return "Network Peripherals Inc";
	case PNP_ID('N', 'R', 'I'): return "Noritake Itron Corporation";
	case PNP_ID('N', 'R', 'L'): return "U.S. Naval Research Lab";
	case PNP_ID('N', 'R', 'T'): return "Beijing Northern Radiantelecom Co.";
	case PNP_ID('N', 'R', 'V'): return "Taugagreining hf";
	case PNP_ID('N', 'S', 'A'): return "NeuroSky, Inc.";
	case PNP_ID('N', 'S', 'C'): return "National Semiconductor Corporation";
	case PNP_ID('N', 'S', 'I'): return "NISSEI ELECTRIC CO.,LTD";
	case PNP_ID('N', 'S', 'P'): return "Nspire System Inc.";
	case PNP_ID('N', 'S', 'S'): return "Newport Systems Solutions";
	case PNP_ID('N', 'S', 'T'): return "Network Security Technology Co";
	case PNP_ID('N', 'T', 'C'): return "NeoTech S.R.L";
	case PNP_ID('N', 'T', 'I'): return "New Tech Int'l Company";
	case PNP_ID('N', 'T', 'K'): return "NewTek";
	case PNP_ID('N', 'T', 'L'): return "National Transcomm. Ltd";
	case PNP_ID('N', 'T', 'N'): return "Nuvoton Technology Corporation";
	case PNP_ID('N', 'T', 'R'): return "N-trig Innovative Technologies, Inc.";
	case PNP_ID('N', 'T', 'S'): return "Nits Technology Inc.";
	case PNP_ID('N', 'T', 'T'): return "NTT Advanced Technology Corporation";
	case PNP_ID('N', 'T', 'W'): return "Networth Inc";
	case PNP_ID('N', 'T', 'X'): return "Netaccess Inc";
	case PNP_ID('N', 'U', 'G'): return "NU Technology, Inc.";
	case PNP_ID('N', 'U', 'I'): return "NU Inc.";
	case PNP_ID('N', 'V', 'C'): return "NetVision Corporation";
	case PNP_ID('N', 'V', 'D'): return "Nvidia";
	case PNP_ID('N', 'V', 'I'): return "NuVision US, Inc.";
	case PNP_ID('N', 'V', 'L'): return "Novell Inc";
	case PNP_ID('N', 'V', 'O'): return "Netvio Ltd.";
	case PNP_ID('N', 'V', 'R'): return "NOLO CO., LTD.";
	case PNP_ID('N', 'V', 'T'): return "Navatek Engineering Corporation";
	case PNP_ID('N', 'W', 'C'): return "NW Computer Engineering";
	case PNP_ID('N', 'W', 'L'): return "Newline Interactive Inc.";
	case PNP_ID('N', 'W', 'P'): return "NovaWeb Technologies Inc";
	case PNP_ID('N', 'W', 'S'): return "Newisys, Inc.";
	case PNP_ID('N', 'X', 'C'): return "NextCom K.K.";
	case PNP_ID('N', 'X', 'E'): return "Norxe AS";
	case PNP_ID('N', 'X', 'G'): return "Nexgen";
	case PNP_ID('N', 'X', 'P'): return "NXP Semiconductors bv.";
	case PNP_ID('N', 'X', 'Q'): return "Nexiq Technologies, Inc.";
	case PNP_ID('N', 'X', 'R'): return "Nextorage Corporation";
	case PNP_ID('N', 'X', 'S'): return "Technology Nexus Secure Open Systems AB";
	case PNP_ID('N', 'X', 'T'): return "NZXT (PNP same EDID)_";
	case PNP_ID('N', 'Y', 'C'): return "Nakayo Relecommunications, Inc.";
	case PNP_ID('O', 'A', 'K'): return "Oak Tech Inc";
	case PNP_ID('O', 'A', 'S'): return "Oasys Technology Company";
	case PNP_ID('O', 'B', 'S'): return "Optibase Technologies";
	case PNP_ID('O', 'C', 'D'): return "Macraigor Systems Inc";
	case PNP_ID('O', 'C', 'N'): return "Olfan";
	case PNP_ID('O', 'C', 'S'): return "Open Connect Solutions";
	case PNP_ID('O', 'D', 'M'): return "ODME Inc.";
	case PNP_ID('O', 'D', 'R'): return "Odrac";
	case PNP_ID('O', 'E', 'C'): return "ORION ELECTRIC CO.,LTD";
	case PNP_ID('O', 'E', 'I'): return "Optum Engineering Inc.";
	case PNP_ID('O', 'F', 'I'): return "Jiangxi Jinghao Optical Co., Ltd.";
	case PNP_ID('O', 'H', 'W'): return "M-Labs Limited";
	case PNP_ID('O', 'I', 'C'): return "Option Industrial Computers";
	case PNP_ID('O', 'I', 'M'): return "Option International";
	case PNP_ID('O', 'I', 'N'): return "Option International";
	case PNP_ID('O', 'K', 'I'): return "OKI Electric Industrial Company Ltd";
	case PNP_ID('O', 'L', 'C'): return "Olicom A/S";
	case PNP_ID('O', 'L', 'D'): return "Olidata S.p.A.";
	case PNP_ID('O', 'L', 'I'): return "Olivetti";
	case PNP_ID('O', 'L', 'T'): return "Olitec S.A.";
	case PNP_ID('O', 'L', 'V'): return "Olitec S.A.";
	case PNP_ID('O', 'L', 'Y'): return "OLYMPUS CORPORATION";
	case PNP_ID('O', 'M', 'C'): return "OBJIX Multimedia Corporation";
	case PNP_ID('O', 'M', 'G'): return "RODE";
	case PNP_ID('O', 'M', 'N'): return "Omnitel";
	case PNP_ID('O', 'M', 'R'): return "Omron Corporation";
	case PNP_ID('O', 'N', 'E'): return "Oneac Corporation";
	case PNP_ID('O', 'N', 'K'): return "ONKYO Corporation";
	case PNP_ID('O', 'N', 'L'): return "OnLive, Inc";
	case PNP_ID('O', 'N', 'S'): return "On Systems Inc";
	case PNP_ID('O', 'N', 'W'): return "OPEN Networks Ltd";
	case PNP_ID('O', 'N', 'X'): return "SOMELEC Z.I. Du Vert Galanta";
	case PNP_ID('O', 'O', 'S'): return "OSRAM";
	case PNP_ID('O', 'P', 'C'): return "Opcode Inc";
	case PNP_ID('O', 'P', 'I'): return "D.N.S. Corporation";
	case PNP_ID('O', 'P', 'P'): return "OPPO Digital, Inc.";
	case PNP_ID('O', 'P', 'T'): return "OPTi Inc";
	case PNP_ID('O', 'P', 'V'): return "Optivision Inc";
	case PNP_ID('O', 'Q', 'I'): return "Oksori Company Ltd";
	case PNP_ID('O', 'R', 'G'): return "ORGA Kartensysteme GmbH";
	case PNP_ID('O', 'R', 'I'): return "OSR Open Systems Resources, Inc.";
	case PNP_ID('O', 'R', 'N'): return "ORION ELECTRIC CO., LTD.";
	case PNP_ID('O', 'S', 'A'): return "OSAKA Micro Computer, Inc.";
	case PNP_ID('O', 'S', 'D'): return "Optical Systems Design Pty Ltd";
	case PNP_ID('O', 'S', 'I'): return "Open Stack, Inc.";
	case PNP_ID('O', 'S', 'P'): return "OPTI-UPS Corporation";
	case PNP_ID('O', 'S', 'R'): return "Oksori Company Ltd";
	case PNP_ID('O', 'T', 'B'): return "outsidetheboxstuff.com";
	case PNP_ID('O', 'T', 'I'): return "Orchid Technology";
	case PNP_ID('O', 'T', 'K'): return "OmniTek";
	case PNP_ID('O', 'T', 'M'): return "Optoma Corporation";
	case PNP_ID('O', 'T', 'T'): return "OPTO22, Inc.";
	case PNP_ID('O', 'U', 'K'): return "OUK Company Ltd";
	case PNP_ID('O', 'V', 'R'): return "Oculus VR, Inc.";
	case PNP_ID('O', 'W', 'L'): return "Mediacom Technologies Pte Ltd";
	case PNP_ID('O', 'X', 'U'): return "Oxus Research S.A.";
	case PNP_ID('O', 'Y', 'O'): return "Shadow Systems";
	case PNP_ID('O', 'Z', 'C'): return "OZ Corporation";
	case PNP_ID('O', 'Z', 'D'): return "OZO Co.Ltd";
	case PNP_ID('O', 'Z', 'O'): return "Tribe Computer Works Inc";
	case PNP_ID('P', 'A', 'C'): return "Pacific Avionics Corporation";
	case PNP_ID('P', 'A', 'D'): return "Promotion and Display Technology Ltd.";
	case PNP_ID('P', 'A', 'E'): return "PreSonus Audio Electronics";
	case PNP_ID('P', 'A', 'K'): return "Many CNC System Co., Ltd.";
	case PNP_ID('P', 'A', 'M'): return "Peter Antesberger Messtechnik";
	case PNP_ID('P', 'A', 'N'): return "The Panda Project";
	case PNP_ID('P', 'A', 'R'): return "Parallan Comp Inc";
	case PNP_ID('P', 'B', 'I'): return "Pitney Bowes";
	case PNP_ID('P', 'B', 'L'): return "Packard Bell Electronics";
	case PNP_ID('P', 'B', 'N'): return "Packard Bell NEC";
	case PNP_ID('P', 'B', 'V'): return "Pitney Bowes";
	case PNP_ID('P', 'C', 'A'): return "Philips BU Add On Card";
	case PNP_ID('P', 'C', 'B'): return "OCTAL S.A.";
	case PNP_ID('P', 'C', 'C'): return "PowerCom Technology Company Ltd";
	case PNP_ID('P', 'C', 'G'): return "First Industrial Computer Inc";
	case PNP_ID('P', 'C', 'I'): return "Pioneer Computer Inc";
	case PNP_ID('P', 'C', 'K'): return "PCBANK21";
	case PNP_ID('P', 'C', 'L'): return "pentel.co.,ltd";
	case PNP_ID('P', 'C', 'M'): return "PCM Systems Corporation";
	case PNP_ID('P', 'C', 'O'): return "Performance Concepts Inc.,";
	case PNP_ID('P', 'C', 'P'): return "Procomp USA Inc";
	case PNP_ID('P', 'C', 'S'): return "TOSHIBA PERSONAL COMPUTER SYSTEM CORPRATION";
	case PNP_ID('P', 'C', 'T'): return "PC-Tel Inc";
	case PNP_ID('P', 'C', 'W'): return "Pacific CommWare Inc";
	case PNP_ID('P', 'C', 'X'): return "PC Xperten";
	case PNP_ID('P', 'D', 'M'): return "Psion Dacom Plc.";
	case PNP_ID('P', 'D', 'N'): return "AT&T Paradyne";
	case PNP_ID('P', 'D', 'R'): return "Pure Data Inc";
	case PNP_ID('P', 'D', 'S'): return "PD Systems International Ltd";
	case PNP_ID('P', 'D', 'T'): return "PDTS - Prozessdatentechnik und Systeme";
	case PNP_ID('P', 'D', 'V'): return "Prodrive B.V.";
	case PNP_ID('P', 'E', 'C'): return "POTRANS Electrical Corp.";
	case PNP_ID('P', 'E', 'G'): return "Pegatron Corporation";
	case PNP_ID('P', 'E', 'I'): return "PEI Electronics Inc";
	case PNP_ID('P', 'E', 'L'): return "Primax Electric Ltd";
	case PNP_ID('P', 'E', 'N'): return "Interactive Computer Products Inc";
	case PNP_ID('P', 'E', 'P'): return "Peppercon AG";
	case PNP_ID('P', 'E', 'R'): return "Perceptive Signal Technologies";
	case PNP_ID('P', 'E', 'T'): return "Practical Electronic Tools";
	case PNP_ID('P', 'F', 'T'): return "Telia ProSoft AB";
	case PNP_ID('P', 'G', 'I'): return "PACSGEAR, Inc.";
	case PNP_ID('P', 'G', 'M'): return "Paradigm Advanced Research Centre";
	case PNP_ID('P', 'G', 'P'): return "propagamma kommunikation";
	case PNP_ID('P', 'G', 'S'): return "Princeton Graphic Systems";
	case PNP_ID('P', 'H', 'C'): return "Pijnenburg Beheer N.V.";
	case PNP_ID('P', 'H', 'E'): return "Philips Medical Systems Boeblingen GmbH";
	case PNP_ID('P', 'H', 'I'): return "Invalid Vendor Codename - PHI";
	case PNP_ID('P', 'H', 'L'): return "Philips Consumer Electronics Company";
	case PNP_ID('P', 'H', 'O'): return "Photonics Systems Inc.";
	case PNP_ID('P', 'H', 'S'): return "Philips Communication Systems";
	case PNP_ID('P', 'H', 'Y'): return "Phylon Communications";
	case PNP_ID('P', 'I', 'C'): return "Picturall Ltd.";
	case PNP_ID('P', 'I', 'E'): return "Pacific Image Electronics Company Ltd";
	case PNP_ID('P', 'I', 'M'): return "Prism, LLC";
	case PNP_ID('P', 'I', 'O'): return "Pioneer Electronic Corporation";
	case PNP_ID('P', 'I', 'R'): return "Pico Technology Inc.";
	case PNP_ID('P', 'I', 'S'): return "TECNART CO.,LTD.";
	case PNP_ID('P', 'I', 'X'): return "Pixie Tech Inc";
	case PNP_ID('P', 'J', 'A'): return "Projecta";
	case PNP_ID('P', 'J', 'D'): return "Projectiondesign AS";
	case PNP_ID('P', 'J', 'T'): return "Pan Jit International Inc.";
	case PNP_ID('P', 'K', 'A'): return "Acco UK Ltd.";
	case PNP_ID('P', 'L', 'C'): return "Pro-Log Corporation";
	case PNP_ID('P', 'L', 'F'): return "Panasonic Avionics Corporation";
	case PNP_ID('P', 'L', 'M'): return "PROLINK Microsystems Corp.";
	case PNP_ID('P', 'L', 'T'): return "PT Hartono Istana Teknologi";
	case PNP_ID('P', 'L', 'V'): return "PLUS Vision Corp.";
	case PNP_ID('P', 'L', 'X'): return "Parallax Graphics";
	case PNP_ID('P', 'L', 'Y'): return "Polycom Inc.";
	case PNP_ID('P', 'M', 'C'): return "PMC Consumer Electronics Ltd";
	case PNP_ID('P', 'M', 'D'): return "TDK USA Corporation";
	case PNP_ID('P', 'M', 'M'): return "Point Multimedia System";
	case PNP_ID('P', 'M', 'S'): return "Pabian Embedded Systems";
	case PNP_ID('P', 'M', 'T'): return "Promate Electronic Co., Ltd.";
	case PNP_ID('P', 'M', 'X'): return "Photomatrix";
	case PNP_ID('P', 'N', 'G'): return "Microsoft";
	case PNP_ID('P', 'N', 'L'): return "Panelview, Inc.";
	case PNP_ID('P', 'N', 'P'): return "Microsoft";
	case PNP_ID('P', 'N', 'R'): return "Planar Systems, Inc.";
	case PNP_ID('P', 'N', 'S'): return "PanaScope";
	case PNP_ID('P', 'N', 'T'): return "HOYA Corporation PENTAX Lifecare Division";
	case PNP_ID('P', 'N', 'X'): return "Phoenix Technologies, Ltd.";
	case PNP_ID('P', 'O', 'L'): return "PolyComp (PTY) Ltd.";
	case PNP_ID('P', 'O', 'N'): return "Perpetual Technologies, LLC";
	case PNP_ID('P', 'O', 'R'): return "Portalis LC";
	case PNP_ID('P', 'O', 'S'): return "Positivo Tecnologia S.A.";
	case PNP_ID('P', 'O', 'T'): return "Parrot";
	case PNP_ID('P', 'P', 'C'): return "Phoenixtec Power Company Ltd";
	case PNP_ID('P', 'P', 'D'): return "MEPhI";
	case PNP_ID('P', 'P', 'I'): return "Practical Peripherals";
	case PNP_ID('P', 'P', 'M'): return "Clinton Electronics Corp.";
	case PNP_ID('P', 'P', 'P'): return "Purup Prepress AS";
	case PNP_ID('P', 'P', 'R'): return "PicPro";
	case PNP_ID('P', 'P', 'X'): return "Perceptive Pixel Inc.";
	case PNP_ID('P', 'Q', 'I'): return "Pixel Qi";
	case PNP_ID('P', 'R', 'A'): return "PRO/AUTOMATION";
	case PNP_ID('P', 'R', 'C'): return "PerComm";
	case PNP_ID('P', 'R', 'D'): return "Praim S.R.L.";
	case PNP_ID('P', 'R', 'F'): return "Schneider Electric Japan Holdings, Ltd.";
	case PNP_ID('P', 'R', 'G'): return "The Phoenix Research Group Inc";
	case PNP_ID('P', 'R', 'I'): return "Priva Hortimation BV";
	case PNP_ID('P', 'R', 'M'): return "Prometheus";
	case PNP_ID('P', 'R', 'O'): return "Proteon";
	case PNP_ID('P', 'R', 'P'): return "UEFI Forum";
	case PNP_ID('P', 'R', 'S'): return "Leutron Vision";
	case PNP_ID('P', 'R', 'T'): return "Parade Technologies, Ltd.";
	case PNP_ID('P', 'R', 'X'): return "Proxima Corporation";
	case PNP_ID('P', 'S', 'A'): return "Advanced Signal Processing Technologies";
	case PNP_ID('P', 'S', 'C'): return "Philips Semiconductors";
	case PNP_ID('P', 'S', 'D'): return "Peus-Systems GmbH";
	case PNP_ID('P', 'S', 'E'): return "Practical Solutions Pte., Ltd.";
	case PNP_ID('P', 'S', 'I'): return "PSI-Perceptive Solutions Inc";
	case PNP_ID('P', 'S', 'L'): return "Perle Systems Limited";
	case PNP_ID('P', 'S', 'M'): return "Prosum";
	case PNP_ID('P', 'S', 'T'): return "Global Data SA";
	case PNP_ID('P', 'S', 'Y'): return "Prodea Systems Inc.";
	case PNP_ID('P', 'T', 'A'): return "PAR Tech Inc.";
	case PNP_ID('P', 'T', 'C'): return "PS Technology Corporation";
	case PNP_ID('P', 'T', 'G'): return "Cipher Systems Inc";
	case PNP_ID('P', 'T', 'H'): return "Pathlight Technology Inc";
	case PNP_ID('P', 'T', 'I'): return "Promise Technology Inc";
	case PNP_ID('P', 'T', 'L'): return "Pantel Inc";
	case PNP_ID('P', 'T', 'S'): return "Plain Tree Systems Inc";
	case PNP_ID('P', 'T', 'W'): return "Invalid Vendor Codename - PTW";
	case PNP_ID('P', 'T', 'X'): return "Printronix LLC";
	case PNP_ID('P', 'U', 'L'): return "Pulse-Eight Ltd";
	case PNP_ID('P', 'V', 'C'): return "Invalid Vendor Codename - PVC";
	case PNP_ID('P', 'V', 'G'): return "Proview Global Co., Ltd";
	case PNP_ID('P', 'V', 'I'): return "Prime view international Co., Ltd";
	case PNP_ID('P', 'V', 'M'): return "Penta Studiotechnik GmbH";
	case PNP_ID('P', 'V', 'N'): return "Pixel Vision";
	case PNP_ID('P', 'V', 'P'): return "Klos Technologies, Inc.";
	case PNP_ID('P', 'V', 'R'): return "Pimax Tech. CO., LTD";
	case PNP_ID('P', 'X', 'C'): return "Phoenix Contact";
	case PNP_ID('P', 'X', 'E'): return "PIXELA CORPORATION";
	case PNP_ID('P', 'X', 'L'): return "The Moving Pixel Company";
	case PNP_ID('P', 'X', 'M'): return "Proxim Inc";
	case PNP_ID('P', 'X', 'N'): return "PixelNext Inc";
	case PNP_ID('P', 'X', 'O'): return "Pixio USA";
	case PNP_ID('Q', 'C', 'C'): return "QuakeCom Company Ltd";
	case PNP_ID('Q', 'C', 'H'): return "Metronics Inc";
	case PNP_ID('Q', 'C', 'I'): return "Quanta Computer Inc";
	case PNP_ID('Q', 'C', 'K'): return "Quick Corporation";
	case PNP_ID('Q', 'C', 'L'): return "Quadrant Components Inc";
	case PNP_ID('Q', 'C', 'P'): return "Qualcomm Inc";
	case PNP_ID('Q', 'D', 'I'): return "Quantum Data Incorporated";
	case PNP_ID('Q', 'D', 'L'): return "QD Laser, Inc.";
	case PNP_ID('Q', 'D', 'M'): return "Quadram";
	case PNP_ID('Q', 'D', 'S'): return "Quanta Display Inc.";
	case PNP_ID('Q', 'F', 'F'): return "Padix Co., Inc.";
	case PNP_ID('Q', 'F', 'I'): return "Quickflex, Inc";
	case PNP_ID('Q', 'L', 'C'): return "Q-Logic";
	case PNP_ID('Q', 'Q', 'Q'): return "Chuomusen Co., Ltd.";
	case PNP_ID('Q', 'S', 'C'): return "QSC, LLC";
	case PNP_ID('Q', 'S', 'I'): return "Quantum Solutions, Inc.";
	case PNP_ID('Q', 'T', 'D'): return "Quantum 3D Inc";
	case PNP_ID('Q', 'T', 'H'): return "Questech Ltd";
	case PNP_ID('Q', 'T', 'I'): return "Quicknet Technologies Inc";
	case PNP_ID('Q', 'T', 'M'): return "Quantum";
	case PNP_ID('Q', 'T', 'R'): return "Qtronix Corporation";
	case PNP_ID('Q', 'U', 'A'): return "Quatographic AG";
	case PNP_ID('Q', 'U', 'E'): return "Questra Consulting";
	case PNP_ID('Q', 'V', 'U'): return "Quartics";
	case PNP_ID('R', 'A', 'C'): return "Racore Computer Products Inc";
	case PNP_ID('R', 'A', 'D'): return "Radisys Corporation";
	case PNP_ID('R', 'A', 'I'): return "Rockwell Automation/Intecolor";
	case PNP_ID('R', 'A', 'N'): return "Rancho Tech Inc";
	case PNP_ID('R', 'A', 'R'): return "Raritan, Inc.";
	case PNP_ID('R', 'A', 'S'): return "RAScom Inc";
	case PNP_ID('R', 'A', 'T'): return "Rent-A-Tech";
	case PNP_ID('R', 'A', 'Y'): return "Raylar Design, Inc.";
	case PNP_ID('R', 'C', 'E'): return "Parc d'Activite des Bellevues";
	case PNP_ID('R', 'C', 'H'): return "Reach Technology Inc";
	case PNP_ID('R', 'C', 'I'): return "RC International";
	case PNP_ID('R', 'C', 'N'): return "Radio Consult SRL";
	case PNP_ID('R', 'C', 'O'): return "Rockwell Collins";
	case PNP_ID('R', 'D', 'I'): return "Rainbow Displays, Inc.";
	case PNP_ID('R', 'D', 'L'): return "Riedel Communications Canada Inc.";
	case PNP_ID('R', 'D', 'M'): return "Tremon Enterprises Company Ltd";
	case PNP_ID('R', 'D', 'N'): return "RADIODATA GmbH";
	case PNP_ID('R', 'D', 'S'): return "Radius Inc";
	case PNP_ID('R', 'E', 'A'): return "Real D";
	case PNP_ID('R', 'E', 'C'): return "ReCom";
	case PNP_ID('R', 'E', 'D'): return "Research Electronics Development Inc";
	case PNP_ID('R', 'E', 'F'): return "Reflectivity, Inc.";
	case PNP_ID('R', 'E', 'H'): return "Rehan Electronics Ltd.";
	case PNP_ID('R', 'E', 'L'): return "Reliance Electric Ind Corporation";
	case PNP_ID('R', 'E', 'M'): return "SCI Systems Inc.";
	case PNP_ID('R', 'E', 'N'): return "Renesas Technology Corp.";
	case PNP_ID('R', 'E', 'S'): return "ResMed Pty Ltd";
	case PNP_ID('R', 'E', 'T'): return "Resonance Technology, Inc.";
	case PNP_ID('R', 'E', 'V'): return "Revolution Display, Inc.";
	case PNP_ID('R', 'E', 'X'): return "RATOC Systems, Inc.";
	case PNP_ID('R', 'F', 'I'): return "RAFI GmbH & Co. KG";
	case PNP_ID('R', 'F', 'X'): return "Redfox Technologies Inc.";
	case PNP_ID('R', 'G', 'B'): return "RGB Spectrum";
	case PNP_ID('R', 'G', 'L'): return "Robertson Geologging Ltd";
	case PNP_ID('R', 'H', 'D'): return "RightHand Technologies";
	case PNP_ID('R', 'H', 'M'): return "Rohm Company Ltd";
	case PNP_ID('R', 'H', 'T'): return "Red Hat, Inc.";
	case PNP_ID('R', 'I', 'C'): return "RICOH COMPANY, LTD.";
	case PNP_ID('R', 'I', 'I'): return "Racal Interlan Inc";
	case PNP_ID('R', 'I', 'O'): return "Rios Systems Company Ltd";
	case PNP_ID('R', 'I', 'T'): return "Ritech Inc";
	case PNP_ID('R', 'I', 'V'): return "Rivulet Communications";
	case PNP_ID('R', 'J', 'A'): return "Roland Corporation";
	case PNP_ID('R', 'J', 'S'): return "Advanced Engineering";
	case PNP_ID('R', 'K', 'C'): return "Reakin Technolohy Corporation";
	case PNP_ID('R', 'L', 'D'): return "MEPCO";
	case PNP_ID('R', 'L', 'N'): return "RadioLAN Inc";
	case PNP_ID('R', 'M', 'C'): return "Raritan Computer, Inc";
	case PNP_ID('R', 'M', 'P'): return "Research Machines";
	case PNP_ID('R', 'M', 'S'): return "Shenzhen Ramos Digital Technology Co., Ltd";
	case PNP_ID('R', 'M', 'T'): return "Roper Mobile";
	case PNP_ID('R', 'N', 'B'): return "Rainbow Technologies";
	case PNP_ID('R', 'N', 'L'): return "Reonel Oy";
	case PNP_ID('R', 'O', 'B'): return "Robust Electronics GmbH";
	case PNP_ID('R', 'O', 'H'): return "Rohm Co., Ltd.";
	case PNP_ID('R', 'O', 'K'): return "Rockwell International";
	case PNP_ID('R', 'O', 'P'): return "Roper International Ltd";
	case PNP_ID('R', 'O', 'S'): return "Rohde & Schwarz";
	case PNP_ID('R', 'P', 'I'): return "RoomPro Technologies";
	case PNP_ID('R', 'P', 'L'): return "Raspberry PI";
	case PNP_ID('R', 'P', 'T'): return "R.P.T.Intergroups";
	case PNP_ID('R', 'R', 'I'): return "Radicom Research Inc";
	case PNP_ID('R', 'R', 'O'): return "AVARRO";
	case PNP_ID('R', 'S', 'C'): return "PhotoTelesis";
	case PNP_ID('R', 'S', 'H'): return "ADC-Centre";
	case PNP_ID('R', 'S', 'I'): return "Rampage Systems Inc";
	case PNP_ID('R', 'S', 'N'): return "Radiospire Networks, Inc.";
	case PNP_ID('R', 'S', 'Q'): return "R Squared";
	case PNP_ID('R', 'S', 'R'): return "Zhong Shan City Richsound Electronic Industrial Ltd.";
	case PNP_ID('R', 'S', 'S'): return "Rockwell Semiconductor Systems";
	case PNP_ID('R', 'S', 'V'): return "Ross Video Ltd";
	case PNP_ID('R', 'S', 'X'): return "Rapid Tech Corporation";
	case PNP_ID('R', 'T', 'C'): return "Relia Technologies";
	case PNP_ID('R', 'T', 'I'): return "Rancho Tech Inc";
	case PNP_ID('R', 'T', 'K'): return "Invalid Vendor Codename - RTK";
	case PNP_ID('R', 'T', 'L'): return "Realtek Semiconductor Company Ltd";
	case PNP_ID('R', 'T', 'S'): return "Raintree Systems";
	case PNP_ID('R', 'U', 'N'): return "RUNCO International";
	case PNP_ID('R', 'U', 'P'): return "Ups Manufactoring s.r.l.";
	case PNP_ID('R', 'V', 'C'): return "RSI Systems Inc";
	case PNP_ID('R', 'V', 'I'): return "Realvision Inc";
	case PNP_ID('R', 'V', 'L'): return "Reveal Computer Prod";
	case PNP_ID('R', 'W', 'C'): return "Red Wing Corporation";
	case PNP_ID('R', 'X', 'T'): return "Tectona SoftSolutions (P) Ltd.,";
	case PNP_ID('R', 'Z', 'R'): return "Razer Taiwan Co. Ltd.";
	case PNP_ID('R', 'Z', 'S'): return "Rozsnyó, s.r.o.";
	case PNP_ID('S', 'A', 'A'): return "Sanritz Automation Co.,Ltd.";
	case PNP_ID('S', 'A', 'E'): return "Saab Aerotech";
	case PNP_ID('S', 'A', 'G'): return "Sedlbauer";
	case PNP_ID('S', 'A', 'I'): return "Sage Inc";
	case PNP_ID('S', 'A', 'K'): return "Saitek Ltd";
	case PNP_ID('S', 'A', 'M'): return "Samsung Electric Company";
	case PNP_ID('S', 'A', 'N'): return "Sanyo Electric Co.,Ltd.";
	case PNP_ID('S', 'A', 'S'): return "Stores Automated Systems Inc";
	case PNP_ID('S', 'A', 'T'): return "Shuttle Tech";
	case PNP_ID('S', 'B', 'C'): return "Shanghai Bell Telephone Equip Mfg Co";
	case PNP_ID('S', 'B', 'D'): return "Softbed - Consulting & Development Ltd";
	case PNP_ID('S', 'B', 'I'): return "SMART Technologies Inc.";
	case PNP_ID('S', 'B', 'S'): return "SBS-or Industrial Computers GmbH";
	case PNP_ID('S', 'B', 'T'): return "Senseboard Technologies AB";
	case PNP_ID('S', 'C', 'A'): return "Schneider Consumer Group";
	case PNP_ID('S', 'C', 'B'): return "SeeCubic B.V.";
	case PNP_ID('S', 'C', 'C'): return "SORD Computer Corporation";
	case PNP_ID('S', 'C', 'D'): return "Sanyo Electric Company Ltd";
	case PNP_ID('S', 'C', 'E'): return "Sun Corporation";
	case PNP_ID('S', 'C', 'G'): return "Seco S.p.A.";
	case PNP_ID('S', 'C', 'H'): return "Schlumberger Cards";
	case PNP_ID('S', 'C', 'I'): return "System Craft";
	case PNP_ID('S', 'C', 'L'): return "Sigmacom Co., Ltd.";
	case PNP_ID('S', 'C', 'M'): return "SCM Microsystems Inc";
	case PNP_ID('S', 'C', 'N'): return "Scanport, Inc.";
	case PNP_ID('S', 'C', 'O'): return "SORCUS Computer GmbH";
	case PNP_ID('S', 'C', 'P'): return "Scriptel Corporation";
	case PNP_ID('S', 'C', 'R'): return "Systran Corporation";
	case PNP_ID('S', 'C', 'S'): return "Nanomach Anstalt";
	case PNP_ID('S', 'C', 'T'): return "Smart Card Technology";
	case PNP_ID('S', 'C', 'X'): return "Socionext Inc.";
	case PNP_ID('S', 'D', 'A'): return "SAT (Societe Anonyme)";
	case PNP_ID('S', 'D', 'C'): return "Samsung Display Corp.";
	case PNP_ID('S', 'D', 'D'): return "Intrada-SDD Ltd";
	case PNP_ID('S', 'D', 'E'): return "Sherwood Digital Electronics Corporation";
	case PNP_ID('S', 'D', 'F'): return "SODIFF E&T CO., Ltd.";
	case PNP_ID('S', 'D', 'H'): return "Communications Specialies, Inc.";
	case PNP_ID('S', 'D', 'I'): return "Samtron Displays Inc";
	case PNP_ID('S', 'D', 'K'): return "SAIT-Devlonics";
	case PNP_ID('S', 'D', 'R'): return "SDR Systems";
	case PNP_ID('S', 'D', 'S'): return "SunRiver Data System";
	case PNP_ID('S', 'D', 'T'): return "Siemens AG";
	case PNP_ID('S', 'D', 'X'): return "SDX Business Systems Ltd";
	case PNP_ID('S', 'E', 'A'): return "Seanix Technology Inc.";
	case PNP_ID('S', 'E', 'B'): return "system elektronik GmbH";
	case PNP_ID('S', 'E', 'C'): return "Seiko Epson Corporation";
	case PNP_ID('S', 'E', 'E'): return "SeeColor Corporation";
	case PNP_ID('S', 'E', 'G'): return "Invalid Vendor Codename - SEG";
	case PNP_ID('S', 'E', 'I'): return "Seitz & Associates Inc";
	case PNP_ID('S', 'E', 'L'): return "Way2Call Communications";
	case PNP_ID('S', 'E', 'M'): return "Samsung Electronics Company Ltd";
	case PNP_ID('S', 'E', 'N'): return "Sencore";
	case PNP_ID('S', 'E', 'O'): return "SEOS Ltd";
	case PNP_ID('S', 'E', 'P'): return "SEP Eletronica Ltda.";
	case PNP_ID('S', 'E', 'R'): return "Sony Ericsson Mobile Communications Inc.";
	case PNP_ID('S', 'E', 'S'): return "Session Control LLC";
	case PNP_ID('S', 'E', 'T'): return "SendTek Corporation";
	case PNP_ID('S', 'F', 'L'): return "Shiftall Inc.";
	case PNP_ID('S', 'F', 'M'): return "TORNADO Company";
	case PNP_ID('S', 'F', 'T'): return "Mikroforum Ring 3";
	case PNP_ID('S', 'G', 'C'): return "Spectragraphics Corporation";
	case PNP_ID('S', 'G', 'D'): return "Sigma Designs, Inc.";
	case PNP_ID('S', 'G', 'E'): return "Kansai Electric Company Ltd";
	case PNP_ID('S', 'G', 'I'): return "Scan Group Ltd";
	case PNP_ID('S', 'G', 'L'): return "Super Gate Technology Company Ltd";
	case PNP_ID('S', 'G', 'M'): return "SAGEM";
	case PNP_ID('S', 'G', 'N'): return "Shenzhen Soogeen Electronics Co., LTD.";
	case PNP_ID('S', 'G', 'O'): return "Logos Design A/S";
	case PNP_ID('S', 'G', 'T'): return "Stargate Technology";
	case PNP_ID('S', 'G', 'W'): return "Shanghai Guowei Science and Technology Co., Ltd.";
	case PNP_ID('S', 'G', 'X'): return "Silicon Graphics Inc";
	case PNP_ID('S', 'G', 'Z'): return "Systec Computer GmbH";
	case PNP_ID('S', 'H', 'C'): return "ShibaSoku Co., Ltd.";
	case PNP_ID('S', 'H', 'G'): return "Soft & Hardware development Goldammer GmbH";
	case PNP_ID('S', 'H', 'I'): return "Jiangsu Shinco Electronic Group Co., Ltd";
	case PNP_ID('S', 'H', 'P'): return "Sharp Corporation";
	case PNP_ID('S', 'H', 'R'): return "Digital Discovery";
	case PNP_ID('S', 'H', 'T'): return "Shin Ho Tech";
	case PNP_ID('S', 'H', 'U'): return "Shure Inc.";
	case PNP_ID('S', 'I', 'A'): return "SIEMENS AG";
	case PNP_ID('S', 'I', 'B'): return "Sanyo Electric Company Ltd";
	case PNP_ID('S', 'I', 'C'): return "Sysmate Corporation";
	case PNP_ID('S', 'I', 'D'): return "Seiko Instruments Information Devices Inc";
	case PNP_ID('S', 'I', 'E'): return "Siemens";
	case PNP_ID('S', 'I', 'G'): return "Sigma Designs Inc";
	case PNP_ID('S', 'I', 'I'): return "Silicon Image, Inc.";
	case PNP_ID('S', 'I', 'L'): return "Silicon Laboratories, Inc";
	case PNP_ID('S', 'I', 'M'): return "S3 Inc";
	case PNP_ID('S', 'I', 'N'): return "Singular Technology Co., Ltd.";
	case PNP_ID('S', 'I', 'R'): return "Sirius Technologies Pty Ltd";
	case PNP_ID('S', 'I', 'S'): return "Silicon Integrated Systems Corporation";
	case PNP_ID('S', 'I', 'T'): return "Sitintel";
	case PNP_ID('S', 'I', 'U'): return "Seiko Instruments USA Inc";
	case PNP_ID('S', 'I', 'X'): return "Zuniq Data Corporation";
	case PNP_ID('S', 'J', 'E'): return "Sejin Electron Inc";
	case PNP_ID('S', 'K', 'D'): return "Schneider & Koch";
	case PNP_ID('S', 'K', 'G'): return "Shenzhen KTC Technology Group";
	case PNP_ID('S', 'K', 'I'): return "LLC SKTB “SKIT”";
	case PNP_ID('S', 'K', 'M'): return "Guangzhou Teclast Information Technology Limited";
	case PNP_ID('S', 'K', 'T'): return "Samsung Electro-Mechanics Company Ltd";
	case PNP_ID('S', 'K', 'W'): return "Skyworth";
	case PNP_ID('S', 'K', 'Y'): return "SKYDATA S.P.A.";
	case PNP_ID('S', 'L', 'A'): return "Systeme Lauer GmbH&Co KG";
	case PNP_ID('S', 'L', 'B'): return "Shlumberger Ltd";
	case PNP_ID('S', 'L', 'C'): return "Syslogic Datentechnik AG";
	case PNP_ID('S', 'L', 'F'): return "StarLeaf";
	case PNP_ID('S', 'L', 'H'): return "Silicon Library Inc.";
	case PNP_ID('S', 'L', 'I'): return "Symbios Logic Inc";
	case PNP_ID('S', 'L', 'K'): return "Silitek Corporation";
	case PNP_ID('S', 'L', 'M'): return "Solomon Technology Corporation";
	case PNP_ID('S', 'L', 'R'): return "Schlumberger Technology Corporate";
	case PNP_ID('S', 'L', 'S'): return "Schnick-Schnack-Systems GmbH";
	case PNP_ID('S', 'L', 'T'): return "Salt Internatioinal Corp.";
	case PNP_ID('S', 'L', 'X'): return "Specialix";
	case PNP_ID('S', 'M', 'A'): return "SMART Modular Technologies";
	case PNP_ID('S', 'M', 'B'): return "Schlumberger";
	case PNP_ID('S', 'M', 'C'): return "Standard Microsystems Corporation";
	case PNP_ID('S', 'M', 'E'): return "Sysmate Company";
	case PNP_ID('S', 'M', 'I'): return "SpaceLabs Medical Inc";
	case PNP_ID('S', 'M', 'K'): return "SMK CORPORATION";
	case PNP_ID('S', 'M', 'L'): return "Sumitomo Metal Industries, Ltd.";
	case PNP_ID('S', 'M', 'M'): return "Shark Multimedia Inc";
	case PNP_ID('S', 'M', 'N'): return "Somnium Space Ltd.";
	case PNP_ID('S', 'M', 'O'): return "STMicroelectronics";
	case PNP_ID('S', 'M', 'P'): return "Simple Computing";
	case PNP_ID('S', 'M', 'R'): return "B.& V. s.r.l.";
	case PNP_ID('S', 'M', 'S'): return "Silicom Multimedia Systems Inc";
	case PNP_ID('S', 'M', 'T'): return "Silcom Manufacturing Tech Inc";
	case PNP_ID('S', 'N', 'C'): return "Sentronic International Corp.";
	case PNP_ID('S', 'N', 'I'): return "Siemens Microdesign GmbH";
	case PNP_ID('S', 'N', 'K'): return "S&K Electronics";
	case PNP_ID('S', 'N', 'N'): return "SUNNY ELEKTRONIK";
	case PNP_ID('S', 'N', 'O'): return "SINOSUN TECHNOLOGY CO., LTD";
	case PNP_ID('S', 'N', 'P'): return "Siemens Nixdorf Info Systems";
	case PNP_ID('S', 'N', 'S'): return "Cirtech (UK) Ltd";
	case PNP_ID('S', 'N', 'T'): return "SuperNet Inc";
	case PNP_ID('S', 'N', 'V'): return "SONOVE GmbH";
	case PNP_ID('S', 'N', 'W'): return "Snell & Wilcox";
	case PNP_ID('S', 'N', 'X'): return "Sonix Comm. Ltd";
	case PNP_ID('S', 'N', 'Y'): return "Sony";
	case PNP_ID('S', 'O', 'C'): return "Santec Corporation";
	case PNP_ID('S', 'O', 'I'): return "Silicon Optix Corporation";
	case PNP_ID('S', 'O', 'L'): return "Solitron Technologies Inc";
	case PNP_ID('S', 'O', 'N'): return "Sony";
	case PNP_ID('S', 'O', 'R'): return "Sorcus Computer GmbH";
	case PNP_ID('S', 'O', 'T'): return "Sotec Company Ltd";
	case PNP_ID('S', 'O', 'Y'): return "SOYO Group, Inc";
	case PNP_ID('S', 'P', 'C'): return "SpinCore Technologies, Inc";
	case PNP_ID('S', 'P', 'E'): return "SPEA Software AG";
	case PNP_ID('S', 'P', 'H'): return "G&W Instruments GmbH";
	case PNP_ID('S', 'P', 'I'): return "SPACE-I Co., Ltd.";
	case PNP_ID('S', 'P', 'K'): return "SpeakerCraft";
	case PNP_ID('S', 'P', 'L'): return "Smart Silicon Systems Pty Ltd";
	case PNP_ID('S', 'P', 'N'): return "Sapience Corporation";
	case PNP_ID('S', 'P', 'O'): return "SAMPO CORPORATION";
	case PNP_ID('S', 'P', 'R'): return "pmns GmbH";
	case PNP_ID('S', 'P', 'S'): return "Synopsys Inc";
	case PNP_ID('S', 'P', 'T'): return "Sceptre Tech Inc";
	case PNP_ID('S', 'P', 'U'): return "SIM2 Multimedia S.P.A.";
	case PNP_ID('S', 'P', 'X'): return "Simplex Time Recorder Co.";
	case PNP_ID('S', 'Q', 'T'): return "Sequent Computer Systems Inc";
	case PNP_ID('S', 'R', 'C'): return "Integrated Tech Express Inc";
	case PNP_ID('S', 'R', 'D'): return "Setred";
	case PNP_ID('S', 'R', 'F'): return "Surf Communication Solutions Ltd";
	case PNP_ID('S', 'R', 'G'): return "Intuitive Surgical, Inc.";
	case PNP_ID('S', 'R', 'S'): return "SR-Systems e.K.";
	case PNP_ID('S', 'R', 'T'): return "SeeReal Technologies GmbH";
	case PNP_ID('S', 'S', 'C'): return "Sierra Semiconductor Inc";
	case PNP_ID('S', 'S', 'D'): return "FlightSafety International";
	case PNP_ID('S', 'S', 'E'): return "Samsung Electronic Co.";
	case PNP_ID('S', 'S', 'G'): return "Steelseries ApS";
	case PNP_ID('S', 'S', 'I'): return "S-S Technology Inc";
	case PNP_ID('S', 'S', 'J'): return "Sankyo Seiki Mfg.co., Ltd";
	case PNP_ID('S', 'S', 'L'): return "Shenzhen South-Top Computer Co., Ltd.";
	case PNP_ID('S', 'S', 'P'): return "Spectrum Signal Proecessing Inc";
	case PNP_ID('S', 'S', 'S'): return "S3 Inc";
	case PNP_ID('S', 'S', 'T'): return "SystemSoft Corporation";
	case PNP_ID('S', 'T', 'A'): return "ST Electronics Systems Assembly Pte Ltd";
	case PNP_ID('S', 'T', 'B'): return "STB Systems Inc";
	case PNP_ID('S', 'T', 'C'): return "STAC Electronics";
	case PNP_ID('S', 'T', 'D'): return "STD Computer Inc";
	case PNP_ID('S', 'T', 'E'): return "SII Ido-Tsushin Inc";
	case PNP_ID('S', 'T', 'F'): return "Starflight Electronics";
	case PNP_ID('S', 'T', 'G'): return "StereoGraphics Corp.";
	case PNP_ID('S', 'T', 'H'): return "Semtech Corporation";
	case PNP_ID('S', 'T', 'I'): return "Smart Tech Inc";
	case PNP_ID('S', 'T', 'K'): return "SANTAK CORP.";
	case PNP_ID('S', 'T', 'L'): return "SigmaTel Inc";
	case PNP_ID('S', 'T', 'M'): return "SGS Thomson Microelectronics";
	case PNP_ID('S', 'T', 'N'): return "Samsung Electronics America";
	case PNP_ID('S', 'T', 'O'): return "Stollmann E+V GmbH";
	case PNP_ID('S', 'T', 'P'): return "StreamPlay Ltd";
	case PNP_ID('S', 'T', 'Q'): return "Synthetel Corporation";
	case PNP_ID('S', 'T', 'R'): return "Starlight Networks Inc";
	case PNP_ID('S', 'T', 'S'): return "SITECSYSTEM CO., LTD.";
	case PNP_ID('S', 'T', 'T'): return "Star Paging Telecom Tech (Shenzhen) Co. Ltd.";
	case PNP_ID('S', 'T', 'U'): return "Sentelic Corporation";
	case PNP_ID('S', 'T', 'V'): return "Beijing Guochengwantong Information Technology Co., Ltd.";
	case PNP_ID('S', 'T', 'W'): return "Starwin Inc.";
	case PNP_ID('S', 'T', 'X'): return "ST-Ericsson";
	case PNP_ID('S', 'T', 'Y'): return "SDS Technologies";
	case PNP_ID('S', 'U', 'B'): return "Subspace Comm. Inc";
	case PNP_ID('S', 'U', 'M'): return "Summagraphics Corporation";
	case PNP_ID('S', 'U', 'N'): return "Sun Electronics Corporation";
	case PNP_ID('S', 'U', 'P'): return "Supra Corporation";
	case PNP_ID('S', 'U', 'R'): return "Surenam Computer Corporation";
	case PNP_ID('S', 'V', 'A'): return "SGEG";
	case PNP_ID('S', 'V', 'C'): return "Intellix Corp.";
	case PNP_ID('S', 'V', 'D'): return "SVD Computer";
	case PNP_ID('S', 'V', 'I'): return "Sun Microsystems";
	case PNP_ID('S', 'V', 'R'): return "Sensics, Inc.";
	case PNP_ID('S', 'V', 'S'): return "SVSI";
	case PNP_ID('S', 'V', 'T'): return "SEVIT Co., Ltd.";
	case PNP_ID('S', 'W', 'C'): return "Software Café";
	case PNP_ID('S', 'W', 'I'): return "Sierra Wireless Inc.";
	case PNP_ID('S', 'W', 'L'): return "Sharedware Ltd";
	case PNP_ID('S', 'W', 'O'): return "Guangzhou Shirui Electronics Co., Ltd.";
	case PNP_ID('S', 'W', 'S'): return "Static";
	case PNP_ID('S', 'W', 'T'): return "Software Technologies Group,Inc.";
	case PNP_ID('S', 'X', 'B'): return "Syntax-Brillian";
	case PNP_ID('S', 'X', 'D'): return "Silex technology, Inc.";
	case PNP_ID('S', 'X', 'G'): return "SELEX GALILEO";
	case PNP_ID('S', 'X', 'I'): return "Silex Inside";
	case PNP_ID('S', 'X', 'L'): return "SolutionInside";
	case PNP_ID('S', 'X', 'T'): return "SHARP TAKAYA ELECTRONIC INDUSTRY CO.,LTD.";
	case PNP_ID('S', 'Y', 'C'): return "Sysmic";
	case PNP_ID('S', 'Y', 'E'): return "SY Electronics Ltd";
	case PNP_ID('S', 'Y', 'K'): return "Stryker Communications";
	case PNP_ID('S', 'Y', 'L'): return "Sylvania Computer Products";
	case PNP_ID('S', 'Y', 'M'): return "Symicron Computer Communications Ltd.";
	case PNP_ID('S', 'Y', 'N'): return "Synaptics Inc";
	case PNP_ID('S', 'Y', 'P'): return "SYPRO Co Ltd";
	case PNP_ID('S', 'Y', 'S'): return "Sysgration Ltd";
	case PNP_ID('S', 'Y', 'T'): return "Seyeon Tech Company Ltd";
	case PNP_ID('S', 'Y', 'V'): return "SYVAX Inc";
	case PNP_ID('S', 'Y', 'X'): return "Prime Systems, Inc.";
	case PNP_ID('S', 'Z', 'M'): return "Shenzhen MTC Co., Ltd";
	case PNP_ID('T', 'A', 'A'): return "Tandberg";
	case PNP_ID('T', 'A', 'B'): return "Todos Data System AB";
	case PNP_ID('T', 'A', 'G'): return "Teles AG";
	case PNP_ID('T', 'A', 'I'): return "Toshiba America Info Systems Inc";
	case PNP_ID('T', 'A', 'M'): return "Tamura Seisakusyo Ltd";
	case PNP_ID('T', 'A', 'S'): return "Taskit Rechnertechnik GmbH";
	case PNP_ID('T', 'A', 'T'): return "Teleliaison Inc";
	case PNP_ID('T', 'A', 'V'): return "Thales Avionics";
	case PNP_ID('T', 'A', 'X'): return "Taxan (Europe) Ltd";
	case PNP_ID('T', 'B', 'B'): return "Triple S Engineering Inc";
	case PNP_ID('T', 'B', 'C'): return "Turbo Communication, Inc";
	case PNP_ID('T', 'B', 'S'): return "Turtle Beach System";
	case PNP_ID('T', 'C', 'C'): return "Tandon Corporation";
	case PNP_ID('T', 'C', 'D'): return "Taicom Data Systems Co., Ltd.";
	case PNP_ID('T', 'C', 'E'): return "Century Corporation";
	case PNP_ID('T', 'C', 'F'): return "Televic Conference";
	case PNP_ID('T', 'C', 'H'): return "Interaction Systems, Inc";
	case PNP_ID('T', 'C', 'I'): return "Tulip Computers Int'l B.V.";
	case PNP_ID('T', 'C', 'J'): return "TEAC America Inc";
	case PNP_ID('T', 'C', 'L'): return "Technical Concepts Ltd";
	case PNP_ID('T', 'C', 'M'): return "3Com Corporation";
	case PNP_ID('T', 'C', 'N'): return "Tecnetics (PTY) Ltd";
	case PNP_ID('T', 'C', 'O'): return "Thomas-Conrad Corporation";
	case PNP_ID('T', 'C', 'R'): return "Thomson Consumer Electronics";
	case PNP_ID('T', 'C', 'S'): return "Tatung Company of America Inc";
	case PNP_ID('T', 'C', 'T'): return "Telecom Technology Centre Co. Ltd.";
	case PNP_ID('T', 'C', 'X'): return "FREEMARS Heavy Industries";
	case PNP_ID('T', 'D', 'C'): return "Teradici";
	case PNP_ID('T', 'D', 'D'): return "Tandberg Data Display AS";
	case PNP_ID('T', 'D', 'G'): return "Six15 Technologies";
	case PNP_ID('T', 'D', 'M'): return "Tandem Computer Europe Inc";
	case PNP_ID('T', 'D', 'P'): return "3D Perception";
	case PNP_ID('T', 'D', 'S'): return "Tri-Data Systems Inc";
	case PNP_ID('T', 'D', 'T'): return "TDT";
	case PNP_ID('T', 'D', 'V'): return "TDVision Systems, Inc.";
	case PNP_ID('T', 'D', 'Y'): return "Tandy Electronics";
	case PNP_ID('T', 'E', 'A'): return "TEAC System Corporation";
	case PNP_ID('T', 'E', 'C'): return "Tecmar Inc";
	case PNP_ID('T', 'E', 'K'): return "Tektronix Inc";
	case PNP_ID('T', 'E', 'L'): return "Promotion and Display Technology Ltd.";
	case PNP_ID('T', 'E', 'N'): return "Tencent";
	case PNP_ID('T', 'E', 'R'): return "TerraTec Electronic GmbH";
	case PNP_ID('T', 'E', 'T'): return "TETRADYNE CO., LTD.";
	case PNP_ID('T', 'E', 'V'): return "Televés, S.A.";
	case PNP_ID('T', 'E', 'Z'): return "Tech Source Inc.";
	case PNP_ID('T', 'G', 'C'): return "Toshiba Global Commerce Solutions, Inc.";
	case PNP_ID('T', 'G', 'I'): return "TriGem Computer Inc";
	case PNP_ID('T', 'G', 'M'): return "TriGem Computer,Inc.";
	case PNP_ID('T', 'G', 'S'): return "Torus Systems Ltd";
	case PNP_ID('T', 'G', 'V'): return "Grass Valley Germany GmbH";
	case PNP_ID('T', 'G', 'W'): return "TECHNOGYM S.p.A.";
	case PNP_ID('T', 'H', 'N'): return "Thundercom Holdings Sdn. Bhd.";
	case PNP_ID('T', 'I', 'C'): return "Trigem KinfoComm";
	case PNP_ID('T', 'I', 'L'): return "Technical Illusions Inc.";
	case PNP_ID('T', 'I', 'P'): return "TIPTEL AG";
	case PNP_ID('T', 'I', 'V'): return "OOO Technoinvest";
	case PNP_ID('T', 'I', 'X'): return "Tixi.Com GmbH";
	case PNP_ID('T', 'K', 'C'): return "Taiko Electric Works.LTD";
	case PNP_ID('T', 'K', 'G'): return "Tek Gear";
	case PNP_ID('T', 'K', 'N'): return "Teknor Microsystem Inc";
	case PNP_ID('T', 'K', 'O'): return "TouchKo, Inc.";
	case PNP_ID('T', 'K', 'S'): return "TimeKeeping Systems, Inc.";
	case PNP_ID('T', 'L', 'A'): return "Ferrari Electronic GmbH";
	case PNP_ID('T', 'L', 'D'): return "Telindus";
	case PNP_ID('T', 'L', 'E'): return "Zhejiang Tianle Digital Electric Co., Ltd.";
	case PNP_ID('T', 'L', 'F'): return "Teleforce.,co,ltd";
	case PNP_ID('T', 'L', 'I'): return "TOSHIBA TELI CORPORATION";
	case PNP_ID('T', 'L', 'K'): return "Telelink AG";
	case PNP_ID('T', 'L', 'L'): return "Thinklogical";
	case PNP_ID('T', 'L', 'N'): return "Techlogix Networx";
	case PNP_ID('T', 'L', 'S'): return "Teleste Educational OY";
	case PNP_ID('T', 'L', 'T'): return "Dai Telecom S.p.A.";
	case PNP_ID('T', 'L', 'V'): return "S3 Inc";
	case PNP_ID('T', 'L', 'X'): return "Telxon Corporation";
	case PNP_ID('T', 'L', 'Y'): return "Truly Semiconductors Ltd.";
	case PNP_ID('T', 'M', 'A'): return "Tianma Microelectronics Ltd.";
	case PNP_ID('T', 'M', 'C'): return "Techmedia Computer Systems Corporation";
	case PNP_ID('T', 'M', 'E'): return "AT&T Microelectronics";
	case PNP_ID('T', 'M', 'I'): return "Texas Microsystem";
	case PNP_ID('T', 'M', 'M'): return "Time Management, Inc.";
	case PNP_ID('T', 'M', 'O'): return "Terumo Corporation";
	case PNP_ID('T', 'M', 'R'): return "Taicom International Inc";
	case PNP_ID('T', 'M', 'S'): return "Trident Microsystems Ltd";
	case PNP_ID('T', 'M', 'T'): return "T-Metrics Inc.";
	case PNP_ID('T', 'M', 'V'): return "TeamViewer Germany GmbH";
	case PNP_ID('T', 'M', 'X'): return "Thermotrex Corporation";
	case PNP_ID('T', 'N', 'C'): return "TNC Industrial Company Ltd";
	case PNP_ID('T', 'N', 'J'): return "Invalid Vendor Codename - TNJ";
	case PNP_ID('T', 'N', 'M'): return "TECNIMAGEN SA";
	case PNP_ID('T', 'N', 'Y'): return "Tennyson Tech Pty Ltd";
	case PNP_ID('T', 'O', 'E'): return "TOEI Electronics Co., Ltd.";
	case PNP_ID('T', 'O', 'G'): return "The OPEN Group";
	case PNP_ID('T', 'O', 'L'): return "TCL Corporation";
	case PNP_ID('T', 'O', 'M'): return "Ceton Corporation";
	case PNP_ID('T', 'O', 'N'): return "TONNA";
	case PNP_ID('T', 'O', 'P'): return "Orion Communications Co., Ltd.";
	case PNP_ID('T', 'O', 'S'): return "Dynabook Inc.";
	case PNP_ID('T', 'O', 'U'): return "Touchstone Technology";
	case PNP_ID('T', 'P', 'C'): return "Touch Panel Systems Corporation";
	case PNP_ID('T', 'P', 'D'): return "Times (Shanghai) Computer Co., Ltd.";
	case PNP_ID('T', 'P', 'E'): return "Technology Power Enterprises Inc";
	case PNP_ID('T', 'P', 'J'): return "Junnila";
	case PNP_ID('T', 'P', 'K'): return "TOPRE CORPORATION";
	case PNP_ID('T', 'P', 'R'): return "Topro Technology Inc";
	case PNP_ID('T', 'P', 'S'): return "Teleprocessing Systeme GmbH";
	case PNP_ID('T', 'P', 'T'): return "Thruput Ltd";
	case PNP_ID('T', 'P', 'V'): return "Top Victory Electronics ( Fujian ) Company Ltd";
	case PNP_ID('T', 'P', 'Z'): return "Ypoaz Systems Inc";
	case PNP_ID('T', 'R', 'A'): return "TriTech Microelectronics International";
	case PNP_ID('T', 'R', 'B'): return "Triumph Board a.s.";
	case PNP_ID('T', 'R', 'C'): return "Trioc AB";
	case PNP_ID('T', 'R', 'D'): return "Trident Microsystem Inc";
	case PNP_ID('T', 'R', 'E'): return "Tremetrics";
	case PNP_ID('T', 'R', 'I'): return "Tricord Systems";
	case PNP_ID('T', 'R', 'L'): return "Royal Information";
	case PNP_ID('T', 'R', 'M'): return "Tekram Technology Company Ltd";
	case PNP_ID('T', 'R', 'N'): return "Datacommunicatie Tron B.V.";
	case PNP_ID('T', 'R', 'P'): return "TRAPEZE GROUP";
	case PNP_ID('T', 'R', 'S'): return "Torus Systems Ltd";
	case PNP_ID('T', 'R', 'T'): return "Tritec Electronic AG";
	case PNP_ID('T', 'R', 'U'): return "Aashima Technology B.V.";
	case PNP_ID('T', 'R', 'V'): return "Trivisio Prototyping GmbH";
	case PNP_ID('T', 'R', 'X'): return "Trex Enterprises";
	case PNP_ID('T', 'S', 'B'): return "Toshiba America Info Systems Inc";
	case PNP_ID('T', 'S', 'C'): return "Sanyo Electric Company Ltd";
	case PNP_ID('T', 'S', 'D'): return "TechniSat Digital GmbH";
	case PNP_ID('T', 'S', 'E'): return "Tottori Sanyo Electric";
	case PNP_ID('T', 'S', 'F'): return "Racal-Airtech Software Forge Ltd";
	case PNP_ID('T', 'S', 'G'): return "The Software Group Ltd";
	case PNP_ID('T', 'S', 'H'): return "ELAN MICROELECTRONICS CORPORATION";
	case PNP_ID('T', 'S', 'I'): return "TeleVideo Systems";
	case PNP_ID('T', 'S', 'L'): return "Tottori SANYO Electric Co., Ltd.";
	case PNP_ID('T', 'S', 'P'): return "U.S. Navy";
	case PNP_ID('T', 'S', 'T'): return "Transtream Inc";
	case PNP_ID('T', 'S', 'V'): return "TRANSVIDEO";
	case PNP_ID('T', 'S', 'W'): return "VRSHOW Technology Limited";
	case PNP_ID('T', 'S', 'Y'): return "TouchSystems";
	case PNP_ID('T', 'T', 'A'): return "Topson Technology Co., Ltd.";
	case PNP_ID('T', 'T', 'B'): return "National Semiconductor Japan Ltd";
	case PNP_ID('T', 'T', 'C'): return "Telecommunications Techniques Corporation";
	case PNP_ID('T', 'T', 'E'): return "TTE, Inc.";
	case PNP_ID('T', 'T', 'I'): return "Trenton Terminals Inc";
	case PNP_ID('T', 'T', 'K'): return "Totoku Electric Company Ltd";
	case PNP_ID('T', 'T', 'L'): return "2-Tel B.V";
	case PNP_ID('T', 'T', 'P'): return "Toshiba Corporation";
	case PNP_ID('T', 'T', 'R'): return "Hubei Century Joint Innovation Technology Co.Ltd";
	case PNP_ID('T', 'T', 'S'): return "TechnoTrend Systemtechnik GmbH";
	case PNP_ID('T', 'T', 'X'): return "Taitex Corporation";
	case PNP_ID('T', 'T', 'Y'): return "TRIDELITY Display Solutions GmbH";
	case PNP_ID('T', 'U', 'A'): return "T+A elektroakustik GmbH";
	case PNP_ID('T', 'U', 'T'): return "Tut Systems";
	case PNP_ID('T', 'V', 'D'): return "Tecnovision";
	case PNP_ID('T', 'V', 'I'): return "Truevision";
	case PNP_ID('T', 'V', 'L'): return "Total Vision LTD";
	case PNP_ID('T', 'V', 'M'): return "Taiwan Video & Monitor Corporation";
	case PNP_ID('T', 'V', 'O'): return "TV One Ltd";
	case PNP_ID('T', 'V', 'R'): return "TV Interactive Corporation";
	case PNP_ID('T', 'V', 'S'): return "TVS Electronics Limited";
	case PNP_ID('T', 'V', 'V'): return "TV1 GmbH";
	case PNP_ID('T', 'W', 'A'): return "Tidewater Association";
	case PNP_ID('T', 'W', 'E'): return "Kontron Electronik";
	case PNP_ID('T', 'W', 'H'): return "Twinhead International Corporation";
	case PNP_ID('T', 'W', 'I'): return "Easytel oy";
	case PNP_ID('T', 'W', 'K'): return "TOWITOKO electronics GmbH";
	case PNP_ID('T', 'W', 'X'): return "TEKWorx Limited";
	case PNP_ID('T', 'X', 'L'): return "Trixel Ltd";
	case PNP_ID('T', 'X', 'N'): return "Texas Insturments";
	case PNP_ID('T', 'X', 'T'): return "Textron Defense System";
	case PNP_ID('T', 'Y', 'N'): return "Tyan Computer Corporation";
	case PNP_ID('U', 'A', 'S'): return "Ultima Associates Pte Ltd";
	case PNP_ID('U', 'B', 'I'): return "Ungermann-Bass Inc";
	case PNP_ID('U', 'B', 'L'): return "Ubinetics Ltd.";
	case PNP_ID('U', 'B', 'U'): return "Canonical Ltd.";
	case PNP_ID('U', 'D', 'N'): return "Uniden Corporation";
	case PNP_ID('U', 'E', 'C'): return "Ultima Electronics Corporation";
	case PNP_ID('U', 'E', 'G'): return "Elitegroup Computer Systems Company Ltd";
	case PNP_ID('U', 'E', 'I'): return "Universal Electronics Inc";
	case PNP_ID('U', 'E', 'T'): return "Universal Empowering Technologies";
	case PNP_ID('U', 'F', 'G'): return "UNIGRAF-USA";
	case PNP_ID('U', 'F', 'O'): return "UFO Systems Inc";
	case PNP_ID('U', 'G', 'R'): return "Ugreen Group Ltd.";
	case PNP_ID('U', 'H', 'B'): return "XOCECO";
	case PNP_ID('U', 'I', 'C'): return "Uniform Industrial Corporation";
	case PNP_ID('U', 'J', 'R'): return "Ueda Japan Radio Co., Ltd.";
	case PNP_ID('U', 'L', 'T'): return "Ultra Network Tech";
	case PNP_ID('U', 'M', 'C'): return "United Microelectr Corporation";
	case PNP_ID('U', 'M', 'G'): return "Umezawa Giken Co.,Ltd";
	case PNP_ID('U', 'M', 'M'): return "Universal Multimedia";
	case PNP_ID('U', 'M', 'T'): return "UltiMachine";
	case PNP_ID('U', 'N', 'A'): return "Unisys DSD";
	case PNP_ID('U', 'N', 'B'): return "Unisys Corporation";
	case PNP_ID('U', 'N', 'C'): return "Unisys Corporation";
	case PNP_ID('U', 'N', 'D'): return "Unisys Corporation";
	case PNP_ID('U', 'N', 'E'): return "Unisys Corporation";
	case PNP_ID('U', 'N', 'F'): return "Unisys Corporation";
	case PNP_ID('U', 'N', 'I'): return "Uniform Industry Corp.";
	case PNP_ID('U', 'N', 'M'): return "Unisys Corporation";
	case PNP_ID('U', 'N', 'O'): return "Unisys Corporation";
	case PNP_ID('U', 'N', 'P'): return "Unitop";
	case PNP_ID('U', 'N', 'S'): return "Unisys Corporation";
	case PNP_ID('U', 'N', 'T'): return "Unisys Corporation";
	case PNP_ID('U', 'N', 'Y'): return "Unicate";
	case PNP_ID('U', 'P', 'P'): return "UPPI";
	case PNP_ID('U', 'P', 'S'): return "Systems Enhancement";
	case PNP_ID('U', 'R', 'D'): return "Video Computer S.p.A.";
	case PNP_ID('U', 'S', 'A'): return "Utimaco Safeware AG";
	case PNP_ID('U', 'S', 'D'): return "U.S. Digital Corporation";
	case PNP_ID('U', 'S', 'E'): return "U. S. Electronics Inc.";
	case PNP_ID('U', 'S', 'I'): return "Universal Scientific Industrial Co., Ltd.";
	case PNP_ID('U', 'S', 'R'): return "U.S. Robotics Inc";
	case PNP_ID('U', 'T', 'C'): return "Unicompute Technology Co., Ltd.";
	case PNP_ID('U', 'T', 'D'): return "Up to Date Tech";
	case PNP_ID('U', 'W', 'C'): return "Uniwill Computer Corp.";
	case PNP_ID('V', 'A', 'D'): return "Vaddio, LLC";
	case PNP_ID('V', 'A', 'I'): return "VAIO Corporation";
	case PNP_ID('V', 'A', 'L'): return "Valence Computing Corporation";
	case PNP_ID('V', 'A', 'R'): return "Varian Australia Pty Ltd";
	case PNP_ID('V', 'A', 'T'): return "VADATECH INC";
	case PNP_ID('V', 'A', 'V'): return "aviica";
	case PNP_ID('V', 'B', 'R'): return "VBrick Systems Inc.";
	case PNP_ID('V', 'B', 'T'): return "Valley Board Ltda";
	case PNP_ID('V', 'C', 'C'): return "Virtual Computer Corporation";
	case PNP_ID('V', 'C', 'E'): return "VARCem";
	case PNP_ID('V', 'C', 'I'): return "VistaCom Inc";
	case PNP_ID('V', 'C', 'J'): return "Victor Company of Japan, Limited";
	case PNP_ID('V', 'C', 'M'): return "Vector Magnetics, LLC";
	case PNP_ID('V', 'C', 'X'): return "VCONEX";
	case PNP_ID('V', 'D', 'A'): return "Victor Data Systems";
	case PNP_ID('V', 'D', 'C'): return "VDC Display Systems";
	case PNP_ID('V', 'D', 'M'): return "Vadem";
	case PNP_ID('V', 'D', 'O'): return "Video & Display Oriented Corporation";
	case PNP_ID('V', 'D', 'S'): return "Vidisys GmbH & Company";
	case PNP_ID('V', 'D', 'T'): return "Viditec, Inc.";
	case PNP_ID('V', 'E', 'C'): return "Vector Informatik GmbH";
	case PNP_ID('V', 'E', 'K'): return "Vektrex";
	case PNP_ID('V', 'E', 'S'): return "Vestel Elektronik Sanayi ve Ticaret A. S.";
	case PNP_ID('V', 'F', 'I'): return "VeriFone Inc";
	case PNP_ID('V', 'H', 'I'): return "Macrocad Development Inc.";
	case PNP_ID('V', 'I', 'A'): return "VIA Tech Inc";
	case PNP_ID('V', 'I', 'B'): return "Tatung UK Ltd";
	case PNP_ID('V', 'I', 'C'): return "Victron B.V.";
	case PNP_ID('V', 'I', 'D'): return "Ingram Macrotron Germany";
	case PNP_ID('V', 'I', 'K'): return "Viking Connectors";
	case PNP_ID('V', 'I', 'M'): return "Via Mons Ltd.";
	case PNP_ID('V', 'I', 'N'): return "Vine Micros Ltd";
	case PNP_ID('V', 'I', 'O'): return "Zake IP Holdings LLC (3B tech)";
	case PNP_ID('V', 'I', 'R'): return "Visual Interface, Inc";
	case PNP_ID('V', 'I', 'S'): return "Visioneer";
	case PNP_ID('V', 'I', 'T'): return "Visitech AS";
	case PNP_ID('V', 'I', 'Z'): return "VIZIO, Inc";
	case PNP_ID('V', 'L', 'B'): return "ValleyBoard Ltda.";
	case PNP_ID('V', 'L', 'C'): return "VersaLogic Corporation";
	case PNP_ID('V', 'L', 'K'): return "Vislink International Ltd";
	case PNP_ID('V', 'L', 'M'): return "LENOVO BEIJING CO. LTD.";
	case PNP_ID('V', 'L', 'T'): return "VideoLan Technologies";
	case PNP_ID('V', 'L', 'V'): return "Valve Corporation";
	case PNP_ID('V', 'M', 'I'): return "Vermont Microsystems";
	case PNP_ID('V', 'M', 'L'): return "Vine Micros Limited";
	case PNP_ID('V', 'M', 'W'): return "VMware Inc.,";
	case PNP_ID('V', 'N', 'C'): return "Vinca Corporation";
	case PNP_ID('V', 'N', 'X'): return "Venetex Corporation";
	case PNP_ID('V', 'O', 'B'): return "MaxData Computer AG";
	case PNP_ID('V', 'P', 'I'): return "Video Products Inc";
	case PNP_ID('V', 'P', 'R'): return "Best Buy";
	case PNP_ID('V', 'P', 'X'): return "VPixx Technologies Inc.";
	case PNP_ID('V', 'Q', '@'): return "Vision Quest";
	case PNP_ID('V', 'R', 'C'): return "Virtual Resources Corporation";
	case PNP_ID('V', 'R', 'G'): return "VRgineers, Inc.";
	case PNP_ID('V', 'R', 'M'): return "VRmagic Holding AG";
	case PNP_ID('V', 'R', 'S'): return "VRstudios, Inc.";
	case PNP_ID('V', 'R', 'T'): return "Varjo Technologies";
	case PNP_ID('V', 'S', 'C'): return "ViewSonic Corporation";
	case PNP_ID('V', 'S', 'D'): return "3M";
	case PNP_ID('V', 'S', 'I'): return "VideoServer";
	case PNP_ID('V', 'S', 'N'): return "Ingram Macrotron";
	case PNP_ID('V', 'S', 'P'): return "Vision Systems GmbH";
	case PNP_ID('V', 'S', 'R'): return "V-Star Electronics Inc.";
	case PNP_ID('V', 'T', 'B'): return "Videotechnik Breithaupt";
	case PNP_ID('V', 'T', 'C'): return "VTel Corporation";
	case PNP_ID('V', 'T', 'G'): return "Voice Technologies Group Inc";
	case PNP_ID('V', 'T', 'I'): return "VLSI Tech Inc";
	case PNP_ID('V', 'T', 'K'): return "Viewteck Co., Ltd.";
	case PNP_ID('V', 'T', 'L'): return "Vivid Technology Pte Ltd";
	case PNP_ID('V', 'T', 'M'): return "Miltope Corporation";
	case PNP_ID('V', 'T', 'N'): return "VIDEOTRON CORP.";
	case PNP_ID('V', 'T', 'S'): return "VTech Computers Ltd";
	case PNP_ID('V', 'T', 'V'): return "VATIV Technologies";
	case PNP_ID('V', 'T', 'X'): return "Vestax Corporation";
	case PNP_ID('V', 'U', 'T'): return "Vutrix (UK) Ltd";
	case PNP_ID('V', 'V', 'I'): return "VITEC";
	case PNP_ID('V', 'W', 'B'): return "Vweb Corp.";
	case PNP_ID('W', 'A', 'C'): return "Wacom Tech";
	case PNP_ID('W', 'A', 'L'): return "Wave Access";
	case PNP_ID('W', 'A', 'N'): return "Invalid Vendor Codename - WAN";
	case PNP_ID('W', 'A', 'V'): return "Wavephore";
	case PNP_ID('W', 'B', 'N'): return "MicroSoftWare";
	case PNP_ID('W', 'B', 'S'): return "WB Systemtechnik GmbH";
	case PNP_ID('W', 'C', 'I'): return "Wisecom Inc";
	case PNP_ID('W', 'C', 'S'): return "Woodwind Communications Systems Inc";
	case PNP_ID('W', 'D', 'C'): return "Western Digital";
	case PNP_ID('W', 'D', 'E'): return "Westinghouse Digital Electronics";
	case PNP_ID('W', 'E', 'B'): return "WebGear Inc";
	case PNP_ID('W', 'E', 'C'): return "Winbond Electronics Corporation";
	case PNP_ID('W', 'E', 'L'): return "W-DEV";
	case PNP_ID('W', 'E', 'Y'): return "WEY Design AG";
	case PNP_ID('W', 'H', 'I'): return "Whistle Communications";
	case PNP_ID('W', 'I', 'I'): return "Innoware Inc";
	case PNP_ID('W', 'I', 'L'): return "WIPRO Information Technology Ltd";
	case PNP_ID('W', 'I', 'N'): return "Wintop Technology Inc";
	case PNP_ID('W', 'I', 'P'): return "Wipro Infotech";
	case PNP_ID('W', 'K', 'H'): return "Uni-Take Int'l Inc.";
	case PNP_ID('W', 'L', 'D'): return "Wildfire Communications Inc";
	case PNP_ID('W', 'L', 'F'): return "WOLF Advanced Technology";
	case PNP_ID('W', 'M', 'I'): return "Weidmuller Interface GmbH & Co. KG";
	case PNP_ID('W', 'M', 'L'): return "Wolfson Microelectronics Ltd";
	case PNP_ID('W', 'M', 'O'): return "Westermo Teleindustri AB";
	case PNP_ID('W', 'M', 'T'): return "Winmate Communication Inc";
	case PNP_ID('W', 'N', 'I'): return "WillNet Inc.";
	case PNP_ID('W', 'N', 'V'): return "Winnov L.P.";
	case PNP_ID('W', 'N', 'X'): return "Diebold Nixdorf Systems GmbH";
	case PNP_ID('W', 'P', 'A'): return "Matsushita Communication Industrial Co., Ltd.";
	case PNP_ID('W', 'P', 'I'): return "Wearnes Peripherals International (Pte) Ltd";
	case PNP_ID('W', 'R', 'C'): return "WiNRADiO Communications";
	case PNP_ID('W', 'S', 'C'): return "CIS Technology Inc";
	case PNP_ID('W', 'S', 'P'): return "Wireless And Smart Products Inc.";
	case PNP_ID('W', 'S', 'T'): return "Wistron Corporation";
	case PNP_ID('W', 'T', 'C'): return "ACC Microelectronics";
	case PNP_ID('W', 'T', 'I'): return "WorkStation Tech";
	case PNP_ID('W', 'T', 'K'): return "Wearnes Thakral Pte";
	case PNP_ID('W', 'T', 'S'): return "Restek Electric Company Ltd";
	case PNP_ID('W', 'V', 'M'): return "Wave Systems Corporation";
	case PNP_ID('W', 'V', 'V'): return "WolfVision GmbH";
	case PNP_ID('W', 'W', 'P'): return "Wipotec Wiege- und Positioniersysteme GmbH";
	case PNP_ID('W', 'W', 'V'): return "World Wide Video, Inc.";
	case PNP_ID('W', 'X', 'T'): return "Woxter Technology Co. Ltd";
	case PNP_ID('W', 'Y', 'R'): return "WyreStorm Technologies LLC";
	case PNP_ID('W', 'Y', 'S'): return "Wyse Technology";
	case PNP_ID('W', 'Y', 'T'): return "Wooyoung Image & Information Co.,Ltd.";
	case PNP_ID('X', 'A', 'C'): return "XAC Automation Corp";
	case PNP_ID('X', 'A', 'D'): return "Alpha Data";
	case PNP_ID('X', 'D', 'M'): return "XDM Ltd.";
	case PNP_ID('X', 'E', 'R'): return "Invalid Vendor Codename - XER";
	case PNP_ID('X', 'E', 'S'): return "Extreme Engineering Solutions, Inc.";
	case PNP_ID('X', 'F', 'G'): return "Jan Strapko - FOTO";
	case PNP_ID('X', 'F', 'O'): return "EXFO Electro Optical Engineering";
	case PNP_ID('X', 'I', 'N'): return "Xinex Networks Inc";
	case PNP_ID('X', 'I', 'O'): return "Xiotech Corporation";
	case PNP_ID('X', 'I', 'R'): return "Xirocm Inc";
	case PNP_ID('X', 'I', 'T'): return "Xitel Pty ltd";
	case PNP_ID('X', 'L', 'X'): return "Xilinx, Inc.";
	case PNP_ID('X', 'M', 'I'): return "Xiaomi Corporation";
	case PNP_ID('X', 'M', 'M'): return "C3PO S.L.";
	case PNP_ID('X', 'N', 'T'): return "XN Technologies, Inc.";
	case PNP_ID('X', 'O', 'C'): return "Invalid Vendor Codename - XOC";
	case PNP_ID('X', 'Q', 'U'): return "SHANGHAI SVA-DAV ELECTRONICS CO., LTD";
	case PNP_ID('X', 'R', 'C'): return "Xircom Inc";
	case PNP_ID('X', 'R', 'O'): return "XORO ELECTRONICS (CHENGDU) LIMITED";
	case PNP_ID('X', 'S', 'N'): return "Xscreen AS";
	case PNP_ID('X', 'S', 'T'): return "XS Technologies Inc";
	case PNP_ID('X', 'S', 'Y'): return "XSYS";
	case PNP_ID('X', 'T', 'D'): return "Icuiti Corporation";
	case PNP_ID('X', 'T', 'E'): return "X2E GmbH";
	case PNP_ID('X', 'T', 'L'): return "Crystal Computer";
	case PNP_ID('X', 'T', 'N'): return "X-10 (USA) Inc";
	case PNP_ID('X', 'Y', 'C'): return "Xycotec Computer GmbH";
	case PNP_ID('X', 'Y', 'E'): return "Shenzhen Zhuona Technology Co., Ltd.";
	case PNP_ID('Y', 'E', 'D'): return "Y-E Data Inc";
	case PNP_ID('Y', 'H', 'Q'): return "Yokogawa Electric Corporation";
	case PNP_ID('Y', 'H', 'W'): return "Exacom SA";
	case PNP_ID('Y', 'M', 'H'): return "Yamaha Corporation";
	case PNP_ID('Y', 'O', 'W'): return "American Biometric Company";
	case PNP_ID('Z', 'A', 'N'): return "Zandar Technologies plc";
	case PNP_ID('Z', 'A', 'X'): return "Zefiro Acoustics";
	case PNP_ID('Z', 'A', 'Z'): return "ZeeVee, Inc.";
	case PNP_ID('Z', 'B', 'R'): return "Zebra Technologies International, LLC";
	case PNP_ID('Z', 'B', 'X'): return "Zebax Technologies";
	case PNP_ID('Z', 'C', 'T'): return "ZeitControl cardsystems GmbH";
	case PNP_ID('Z', 'D', 'S'): return "Zenith Data Systems";
	case PNP_ID('Z', 'E', 'N'): return "ZENIC Inc.";
	case PNP_ID('Z', 'G', 'T'): return "Zenith Data Systems";
	case PNP_ID('Z', 'I', 'C'): return "Nationz Technologies Inc.";
	case PNP_ID('Z', 'M', 'C'): return "HangZhou ZMCHIVIN";
	case PNP_ID('Z', 'M', 'T'): return "Zalman Tech Co., Ltd.";
	case PNP_ID('Z', 'M', 'Z'): return "Z Microsystems";
	case PNP_ID('Z', 'N', 'I'): return "Zetinet Inc";
	case PNP_ID('Z', 'N', 'X'): return "Znyx Adv. Systems";
	case PNP_ID('Z', 'O', 'W'): return "Zowie Intertainment, Inc";
	case PNP_ID('Z', 'R', 'N'): return "Zoran Corporation";
	case PNP_ID('Z', 'S', 'E'): return "Zenith Data Systems";
	case PNP_ID('Z', 'T', 'C'): return "ZyDAS Technology Corporation";
	case PNP_ID('Z', 'T', 'E'): return "ZTE Corporation";
	case PNP_ID('Z', 'T', 'I'): return "Zoom Telephonics Inc";
	case PNP_ID('Z', 'T', 'M'): return "ZT Group Int'l Inc.";
	case PNP_ID('Z', 'T', 'T'): return "Z3 Technology";
	case PNP_ID('Z', 'W', 'E'): return "Shenzhen Zowee Technology Co., LTD";
	case PNP_ID('Z', 'Y', 'D'): return "Zydacron Inc";
	case PNP_ID('Z', 'Y', 'P'): return "Zypcom Inc";
	case PNP_ID('Z', 'Y', 'T'): return "Zytex Computers";
	case PNP_ID('Z', 'Y', 'X'): return "Zyxel";
	case PNP_ID('Z', 'Z', 'Z'): return "Boca Research Inc";
	}
	return NULL;
}
#undef PNP_ID

/* Wayland backend, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

struct wlr_wl_linux_dmabuf_feedback_v1 {
	struct wlr_wl_backend *backend;
	dev_t main_device_id;
	struct wlr_wl_linux_dmabuf_v1_table_entry *format_table;
	size_t format_table_size;

	dev_t tranche_target_device_id;
};

struct wlr_wl_linux_dmabuf_v1_table_entry {
	uint32_t format;
	uint32_t pad; /* unused */
	uint64_t modifier;
};

struct wlr_wl_backend *get_wl_backend_from_backend(struct wlr_backend *wlr_backend) {
	assert(wlr_backend_is_wl(wlr_backend));
	struct wlr_wl_backend *backend = wl_container_of(wlr_backend, backend, backend);
	return backend;
}

static int dispatch_events_wlbe(int fd, uint32_t mask, void *data) {
	struct wlr_wl_backend *wl = data;

	int count = 0;
	if (mask & WL_EVENT_READABLE) {
		count = wl_display_dispatch(wl->remote_display);
	}
	if (mask & WL_EVENT_WRITABLE) {
		wl_display_flush(wl->remote_display);
	}
	if (mask == 0) {
		count = wl_display_dispatch_pending(wl->remote_display);
		wl_display_flush(wl->remote_display);
	}

	// Make sure we've consumed all data before disconnecting due to hangup,
	// so that we process any wl_display.error events
	if (!(mask & WL_EVENT_READABLE) && (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR))) {
		if (mask & WL_EVENT_ERROR) {
			fprintf(stderr, "Failed to read from remote Wayland display");
		} else {
			fprintf(stderr, "Disconnected from remote Wayland display");
		}
		wlr_backend_destroy(&wl->backend);
		return 0;
	}

	if (count < 0) {
		fprintf(stderr, "Failed to dispatch remote Wayland display");
		wlr_backend_destroy(&wl->backend);
		return 0;
	}
	return count;
}

static void xdg_wm_base_handle_ping_wlbe(void *data,
		struct xdg_wm_base *base, uint32_t serial) {
	xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener xdg_wm_base_listener_wlbe = {
	xdg_wm_base_handle_ping_wlbe,
};

static void presentation_handle_clock_id_wlbe(void *data,
		struct wp_presentation *presentation, uint32_t clock) {
	struct wlr_wl_backend *wl = data;

	if (clock != CLOCK_MONOTONIC) {
		wp_presentation_destroy(wl->presentation);
		wl->presentation = NULL;
	}
}

static const struct wp_presentation_listener presentation_listener_wlbe = {
	.clock_id = presentation_handle_clock_id_wlbe,
};

static void linux_dmabuf_v1_handle_format_wlbe(void *data,
		struct zwp_linux_dmabuf_v1 *linux_dmabuf_v1, uint32_t format) {
	// Note, this event is deprecated
	struct wlr_wl_backend *wl = data;

	wyo_drm_format_set_add(&wl->linux_dmabuf_v1_formats, format,
		DRM_FORMAT_MOD_INVALID);
}

static void linux_dmabuf_v1_handle_modifier_wlbe(void *data,
		struct zwp_linux_dmabuf_v1 *linux_dmabuf_v1, uint32_t format,
		uint32_t modifier_hi, uint32_t modifier_lo) {
	struct wlr_wl_backend *wl = data;

	uint64_t modifier = ((uint64_t)modifier_hi << 32) | modifier_lo;
	wyo_drm_format_set_add(&wl->linux_dmabuf_v1_formats, format, modifier);
}

static const struct zwp_linux_dmabuf_v1_listener linux_dmabuf_v1_listener_wlbe = {
	.format = linux_dmabuf_v1_handle_format_wlbe,
	.modifier = linux_dmabuf_v1_handle_modifier_wlbe,
};

static void linux_dmabuf_feedback_v1_handle_done_wlbe(void *data,
		struct zwp_linux_dmabuf_feedback_v1 *feedback) {
	// This space is intentionally left blank
}

static void linux_dmabuf_feedback_v1_handle_format_table_wlbe(void *data,
		struct zwp_linux_dmabuf_feedback_v1 *feedback, int fd, uint32_t size) {
	struct wlr_wl_linux_dmabuf_feedback_v1 *feedback_data = data;

	feedback_data->format_table = NULL;

	void *table_data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (table_data == MAP_FAILED) {
		fprintf(stderr, "failed to mmap DMA-BUF format table");
	} else {
		feedback_data->format_table = table_data;
		feedback_data->format_table_size = size;
	}
	close(fd);
}

static void linux_dmabuf_feedback_v1_handle_main_device_wlbe(void *data,
		struct zwp_linux_dmabuf_feedback_v1 *feedback,
		struct wl_array *dev_id_arr) {
	struct wlr_wl_linux_dmabuf_feedback_v1 *feedback_data = data;

	dev_t dev_id;
	assert(dev_id_arr->size == sizeof(dev_id));
	memcpy(&dev_id, dev_id_arr->data, sizeof(dev_id));

	feedback_data->main_device_id = dev_id;

	drmDevice *device = NULL;
	if (drmGetDeviceFromDevId(dev_id, 0, &device) != 0) {
		fprintf(stderr, "drmGetDeviceFromDevId failed");
		return;
	}

	const char *name = NULL;
	if (device->available_nodes & (1 << DRM_NODE_RENDER)) {
		name = device->nodes[DRM_NODE_RENDER];
	} else {
		// Likely a split display/render setup. Pick the primary node and hope
		// Mesa will open the right render node under-the-hood.
		assert(device->available_nodes & (1 << DRM_NODE_PRIMARY));
		name = device->nodes[DRM_NODE_PRIMARY];
		fprintf(stderr, "DRM device %s has no render node, "
			"falling back to primary node", name);
	}

	struct wlr_wl_backend *wl = feedback_data->backend;
	assert(wl->drm_render_name == NULL);
	wl->drm_render_name = strdup(name);

	drmFreeDevice(&device);
}

static void linux_dmabuf_feedback_v1_handle_tranche_done_wlbe(void *data,
		struct zwp_linux_dmabuf_feedback_v1 *feedback) {
	struct wlr_wl_linux_dmabuf_feedback_v1 *feedback_data = data;
	feedback_data->tranche_target_device_id = 0;
}

static void linux_dmabuf_feedback_v1_handle_tranche_target_device_wlbe(void *data,
		struct zwp_linux_dmabuf_feedback_v1 *feedback,
		struct wl_array *dev_id_arr) {
	struct wlr_wl_linux_dmabuf_feedback_v1 *feedback_data = data;

	dev_t dev_id;
	assert(dev_id_arr->size == sizeof(dev_id));
	memcpy(&dev_id, dev_id_arr->data, sizeof(dev_id));

	feedback_data->tranche_target_device_id = dev_id;
}

static void linux_dmabuf_feedback_v1_handle_tranche_formats_wlbe(void *data,
		struct zwp_linux_dmabuf_feedback_v1 *feedback,
		struct wl_array *indices_arr) {
	struct wlr_wl_linux_dmabuf_feedback_v1 *feedback_data = data;

	if (feedback_data->format_table == NULL) {
		return;
	}
	if (feedback_data->tranche_target_device_id != feedback_data->main_device_id) {
		return;
	}

	size_t table_cap = feedback_data->format_table_size /
		sizeof(struct wlr_wl_linux_dmabuf_v1_table_entry);
	uint16_t *index_ptr;
	wl_array_for_each(index_ptr, indices_arr) {
		assert(*index_ptr < table_cap);
		const struct wlr_wl_linux_dmabuf_v1_table_entry *entry =
			&feedback_data->format_table[*index_ptr];
		wyo_drm_format_set_add(&feedback_data->backend->linux_dmabuf_v1_formats,
			entry->format, entry->modifier);
	}
}

static void linux_dmabuf_feedback_v1_handle_tranche_flags_wlbe(void *data,
		struct zwp_linux_dmabuf_feedback_v1 *feedback, uint32_t flags) {
	// TODO: handle SCANOUT flag
}

static const struct zwp_linux_dmabuf_feedback_v1_listener
		linux_dmabuf_feedback_v1_listener_wlbe = {
	.done = linux_dmabuf_feedback_v1_handle_done_wlbe,
	.format_table = linux_dmabuf_feedback_v1_handle_format_table_wlbe,
	.main_device = linux_dmabuf_feedback_v1_handle_main_device_wlbe,
	.tranche_done = linux_dmabuf_feedback_v1_handle_tranche_done_wlbe,
	.tranche_target_device = linux_dmabuf_feedback_v1_handle_tranche_target_device_wlbe,
	.tranche_formats = linux_dmabuf_feedback_v1_handle_tranche_formats_wlbe,
	.tranche_flags = linux_dmabuf_feedback_v1_handle_tranche_flags_wlbe,
};

static bool device_has_name_wlbe(const drmDevice *device, const char *name) {
	for (size_t i = 0; i < DRM_NODE_MAX; i++) {
		if (!(device->available_nodes & (1 << i))) {
			continue;
		}
		if (strcmp(device->nodes[i], name) == 0) {
			return true;
		}
	}
	return false;
}

static char *get_render_name_wlbe(const char *name) {
	uint32_t flags = 0;
	int devices_len = drmGetDevices2(flags, NULL, 0);
	if (devices_len < 0) {
		fprintf(stderr, "drmGetDevices2 failed: %s", strerror(-devices_len));
		return NULL;
	}
	drmDevice **devices = calloc(devices_len, sizeof(*devices));
	if (devices == NULL) {
		fprintf(stderr, "Allocation failed");
		return NULL;
	}
	devices_len = drmGetDevices2(flags, devices, devices_len);
	if (devices_len < 0) {
		free(devices);
		fprintf(stderr, "drmGetDevices2 failed: %s", strerror(-devices_len));
		return NULL;
	}

	const drmDevice *match = NULL;
	for (int i = 0; i < devices_len; i++) {
		if (device_has_name_wlbe(devices[i], name)) {
			match = devices[i];
			break;
		}
	}

	char *render_name = NULL;
	if (match == NULL) {
		fprintf(stderr, "Cannot find DRM device %s", name);
	} else if (!(match->available_nodes & (1 << DRM_NODE_RENDER))) {
		// Likely a split display/render setup. Pick the primary node and hope
		// Mesa will open the right render node under-the-hood.
		fprintf(stderr, "DRM device %s has no render node, "
			"falling back to primary node", name);
		assert(match->available_nodes & (1 << DRM_NODE_PRIMARY));
		render_name = strdup(match->nodes[DRM_NODE_PRIMARY]);
	} else {
		render_name = strdup(match->nodes[DRM_NODE_RENDER]);
	}

	for (int i = 0; i < devices_len; i++) {
		drmFreeDevice(&devices[i]);
	}
	free(devices);

	return render_name;
}

static void legacy_drm_handle_device_wlbe(void *data, struct wl_drm *drm,
		const char *name) {
	struct wlr_wl_backend *wl = data;
	assert(wl->drm_render_name == NULL);
	wl->drm_render_name = get_render_name_wlbe(name);
}

static void legacy_drm_handle_format_wlbe(void *data, struct wl_drm *drm,
		uint32_t format) {
	// This space is intentionally left blank
}

static void legacy_drm_handle_authenticated_wlbe(void *data, struct wl_drm *drm) {
	// This space is intentionally left blank
}

static void legacy_drm_handle_capabilities_wlbe(void *data, struct wl_drm *drm,
		uint32_t caps) {
	// This space is intentionally left blank
}

static const struct wl_drm_listener legacy_drm_listener_wlbe = {
	.device = legacy_drm_handle_device_wlbe,
	.format = legacy_drm_handle_format_wlbe,
	.authenticated = legacy_drm_handle_authenticated_wlbe,
	.capabilities = legacy_drm_handle_capabilities_wlbe,
};

static void shm_handle_format_wlbe(void *data, struct wl_shm *shm,
		uint32_t shm_format) {
	struct wlr_wl_backend *wl = data;
	uint32_t drm_format = convert_wl_shm_format_to_drm(shm_format);
	wyo_drm_format_set_add(&wl->shm_formats, drm_format, DRM_FORMAT_MOD_INVALID);
}

static const struct wl_shm_listener shm_listener_wlbe = {
	.format = shm_handle_format_wlbe,
};

static void registry_global_wlbe(void *data, struct wl_registry *registry,
		uint32_t name, const char *iface, uint32_t version) {
	struct wlr_wl_backend *wl = data;

	fprintf(stderr, "Remote wayland global: %s v%" PRIu32, iface, version);

	if (strcmp(iface, wl_compositor_interface.name) == 0) {
		wl->compositor = wl_registry_bind(registry, name,
			&wl_compositor_interface, 4);
	} else if (strcmp(iface, wl_seat_interface.name) == 0) {
		uint32_t target_version = version;
		if (version < 5) {
			target_version = 5;
		}
		if (version > 9) {
			target_version = 9;
		}
		struct wl_seat *wl_seat = wl_registry_bind(registry, name,
			&wl_seat_interface, target_version);
		if (!create_wl_seat(wl_seat, wl, name)) {
			wl_seat_destroy(wl_seat);
		}
	} else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
		wl->xdg_wm_base = wl_registry_bind(registry, name,
			&xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(wl->xdg_wm_base, &xdg_wm_base_listener_wlbe, NULL);
	} else if (strcmp(iface, zxdg_decoration_manager_v1_interface.name) == 0) {
		wl->zxdg_decoration_manager_v1 = wl_registry_bind(registry, name,
			&zxdg_decoration_manager_v1_interface, 1);
	} else if (strcmp(iface, zwp_pointer_gestures_v1_interface.name) == 0) {
		wl->zwp_pointer_gestures_v1 = wl_registry_bind(registry, name,
			&zwp_pointer_gestures_v1_interface, version < 3 ? version : 3);
	} else if (strcmp(iface, wp_presentation_interface.name) == 0) {
		wl->presentation = wl_registry_bind(registry, name,
			&wp_presentation_interface, 1);
		wp_presentation_add_listener(wl->presentation,
			&presentation_listener_wlbe, wl);
	} else if (strcmp(iface, zwp_tablet_manager_v2_interface.name) == 0) {
		wl->tablet_manager = wl_registry_bind(registry, name,
			&zwp_tablet_manager_v2_interface, 1);
	} else if (strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0 &&
			version >= 3) {
		wl->zwp_linux_dmabuf_v1 = wl_registry_bind(registry, name,
			&zwp_linux_dmabuf_v1_interface, version >= 4 ? 4 : version);
		zwp_linux_dmabuf_v1_add_listener(wl->zwp_linux_dmabuf_v1,
			&linux_dmabuf_v1_listener_wlbe, wl);
	} else if (strcmp(iface, zwp_relative_pointer_manager_v1_interface.name) == 0) {
		wl->zwp_relative_pointer_manager_v1 = wl_registry_bind(registry, name,
			&zwp_relative_pointer_manager_v1_interface, 1);
	} else if (strcmp(iface, wl_drm_interface.name) == 0) {
		wl->legacy_drm = wl_registry_bind(registry, name, &wl_drm_interface, 1);
		wl_drm_add_listener(wl->legacy_drm, &legacy_drm_listener_wlbe, wl);
	} else if (strcmp(iface, wl_shm_interface.name) == 0) {
		uint32_t target_version = version;
		if (version > 2) {
			target_version = 2;
		}
		wl->shm = wl_registry_bind(registry, name, &wl_shm_interface, target_version);
		wl_shm_add_listener(wl->shm, &shm_listener_wlbe, wl);
	} else if (strcmp(iface, xdg_activation_v1_interface.name) == 0) {
		wl->activation_v1 = wl_registry_bind(registry, name,
			&xdg_activation_v1_interface, 1);
	} else if (strcmp(iface, wl_subcompositor_interface.name) == 0) {
		wl->subcompositor = wl_registry_bind(registry, name,
			&wl_subcompositor_interface, 1);
	} else if (strcmp(iface, wp_viewporter_interface.name) == 0) {
		wl->viewporter = wl_registry_bind(registry, name,
			&wp_viewporter_interface, 1);
	} else if (strcmp(iface, wp_linux_drm_syncobj_manager_v1_interface.name) == 0) {
		wl->drm_syncobj_manager_v1 = wl_registry_bind(registry, name,
			&wp_linux_drm_syncobj_manager_v1_interface, 1);
	}
}

static void registry_global_remove_wlbe(void *data, struct wl_registry *registry,
		uint32_t name) {
	struct wlr_wl_backend *wl = data;

	struct wlr_wl_seat *seat;
	wl_list_for_each(seat, &wl->seats, link) {
		if (seat->global_name == name) {
			destroy_wl_seat(seat);
			break;
		}
	}
}

static const struct wl_registry_listener registry_listener_wlbe = {
	.global = registry_global_wlbe,
	.global_remove = registry_global_remove_wlbe
};

/*
 * Initializes the wayland backend. Opens a connection to a remote wayland
 * compositor and creates surfaces for each output, then registers globals on
 * the specified display.
 */
static bool backend_start_wlbe(struct wlr_backend *backend) {
	struct wlr_wl_backend *wl = get_wl_backend_from_backend(backend);
	fprintf(stderr, "Starting Wayland backend");

	wl->started = true;

	struct wlr_wl_seat *seat;
	wl_list_for_each(seat, &wl->seats, link) {
		if (seat->wl_keyboard) {
			init_seat_keyboard(seat);
		}

		if (seat->wl_touch) {
			init_seat_touch(seat);
		}

		if (wl->tablet_manager) {
			init_seat_tablet(seat);
		}
	}

	for (size_t i = 0; i < wl->requested_outputs; ++i) {
		wyo_wl_output_create(&wl->backend);
	}

	return true;
}

static void backend_destroy_wlbe(struct wlr_backend *backend) {
	if (!backend) {
		return;
	}

	struct wlr_wl_backend *wl = get_wl_backend_from_backend(backend);

	struct wlr_wl_output *output, *tmp_output;
	wl_list_for_each_safe(output, tmp_output, &wl->outputs, link) {
		wyo_output_destroy(&output->wlr_output);
	}

	// Avoid using wl_list_for_each_safe() here: destroying a buffer may
	// have the side-effect of destroying the next one in the list
	while (!wl_list_empty(&wl->buffers)) {
		struct wlr_wl_buffer *buffer = wl_container_of(wl->buffers.next, buffer, link);
		destroy_wl_buffer(buffer);
	}

	struct wlr_wl_drm_syncobj_timeline *timeline, *tmp_timeline;
	wl_list_for_each_safe(timeline, tmp_timeline, &wl->drm_syncobj_timelines, link) {
		destroy_wl_drm_syncobj_timeline(timeline);
	}

	wyo_backend_finish(backend);

	wl_list_remove(&wl->event_loop_destroy.link);

	wl_event_source_remove(wl->remote_display_src);

	close(wl->drm_fd);

	wyo_drm_format_set_finish(&wl->shm_formats);
	wyo_drm_format_set_finish(&wl->linux_dmabuf_v1_formats);

	struct wlr_wl_seat *seat, *tmp_seat;
	wl_list_for_each_safe(seat, tmp_seat, &wl->seats, link) {
		destroy_wl_seat(seat);
	}

	if (wl->activation_v1) {
		xdg_activation_v1_destroy(wl->activation_v1);
	}
	if (wl->zxdg_decoration_manager_v1) {
		zxdg_decoration_manager_v1_destroy(wl->zxdg_decoration_manager_v1);
	}
	if (wl->zwp_pointer_gestures_v1) {
		zwp_pointer_gestures_v1_destroy(wl->zwp_pointer_gestures_v1);
	}
	if (wl->tablet_manager) {
		zwp_tablet_manager_v2_destroy(wl->tablet_manager);
	}
	if (wl->presentation) {
		wp_presentation_destroy(wl->presentation);
	}
	if (wl->zwp_linux_dmabuf_v1) {
		zwp_linux_dmabuf_v1_destroy(wl->zwp_linux_dmabuf_v1);
	}
	if (wl->drm_syncobj_manager_v1) {
		wp_linux_drm_syncobj_manager_v1_destroy(wl->drm_syncobj_manager_v1);
	}
	if (wl->legacy_drm != NULL) {
		wl_drm_destroy(wl->legacy_drm);
	}
	if (wl->shm) {
		if (wl_shm_get_version(wl->shm) >= WL_SHM_RELEASE_SINCE_VERSION) {
			wl_shm_release(wl->shm);
		} else {
			wl_shm_destroy(wl->shm);
		}
	}
	if (wl->zwp_relative_pointer_manager_v1) {
		zwp_relative_pointer_manager_v1_destroy(wl->zwp_relative_pointer_manager_v1);
	}
	if (wl->subcompositor) {
		wl_subcompositor_destroy(wl->subcompositor);
	}
	if (wl->viewporter) {
		wp_viewporter_destroy(wl->viewporter);
	}
	free(wl->drm_render_name);
	free(wl->activation_token);
	xdg_wm_base_destroy(wl->xdg_wm_base);
	wl_compositor_destroy(wl->compositor);
	wl_registry_destroy(wl->registry);
	wl_display_flush(wl->remote_display);
	wl_event_queue_destroy(wl->busy_loop_queue);
	if (wl->own_remote_display) {
		wl_display_disconnect(wl->remote_display);
	}
	free(wl);
}

static int backend_get_drm_fd_wlbe(struct wlr_backend *backend) {
	struct wlr_wl_backend *wl = get_wl_backend_from_backend(backend);
	return wl->drm_fd;
}

static const struct wlr_backend_impl backend_impl_wlbe = {
	.start = backend_start_wlbe,
	.destroy = backend_destroy_wlbe,
	.get_drm_fd = backend_get_drm_fd_wlbe,
};

bool wlr_backend_is_wl(struct wlr_backend *b) {
	return b->impl == &backend_impl_wlbe;
}

static void handle_event_loop_destroy_wlbe(struct wl_listener *listener, void *data) {
	struct wlr_wl_backend *wl = wl_container_of(listener, wl, event_loop_destroy);
	backend_destroy_wlbe(&wl->backend);
}

struct wlr_backend *wyo_wl_backend_create(struct wl_event_loop *loop,
		struct wl_display *remote_display) {
	fprintf(stderr, "Creating wayland backend");

	struct wlr_wl_backend *wl = calloc(1, sizeof(*wl));
	if (!wl) {
		fprintf(stderr, "Allocation failed");
		return NULL;
	}

	wyo_backend_init(&wl->backend, &backend_impl_wlbe);

	wl->event_loop = loop;
	wl_list_init(&wl->outputs);
	wl_list_init(&wl->seats);
	wl_list_init(&wl->buffers);
	wl_list_init(&wl->drm_syncobj_timelines);

	if (remote_display != NULL) {
		wl->remote_display = remote_display;
	} else {
		wl->remote_display = wl_display_connect(NULL);
		if (!wl->remote_display) {
			fprintf(stderr, "Could not connect to remote display");
			goto error_wl;
		}
		wl->own_remote_display = true;
	}

	wl->busy_loop_queue = wl_display_create_queue(wl->remote_display);
	if (wl->busy_loop_queue == NULL) {
		fprintf(stderr, "Could not create a Wayland event queue");
		goto error_display;
	}

	wl->registry = wl_display_get_registry(wl->remote_display);
	if (!wl->registry) {
		fprintf(stderr, "Could not obtain reference to remote registry");
		goto error_queue;
	}
	wl_registry_add_listener(wl->registry, &registry_listener_wlbe, wl);

	wl_display_roundtrip(wl->remote_display); // get globals

	if (!wl->compositor) {
		fprintf(stderr,
			"Remote Wayland compositor does not support wl_compositor");
		goto error_registry;
	}
	if (!wl->xdg_wm_base) {
		fprintf(stderr,
			"Remote Wayland compositor does not support xdg-shell");
		goto error_registry;
	}

	wl->backend.features.timeline = wl->drm_syncobj_manager_v1 != NULL;

	wl_display_roundtrip(wl->remote_display); // process initial event bursts

	struct zwp_linux_dmabuf_feedback_v1 *linux_dmabuf_feedback_v1 = NULL;
	struct wlr_wl_linux_dmabuf_feedback_v1 feedback_data = { .backend = wl };
	if (wl->zwp_linux_dmabuf_v1 != NULL &&
			zwp_linux_dmabuf_v1_get_version(wl->zwp_linux_dmabuf_v1) >=
			ZWP_LINUX_DMABUF_V1_GET_DEFAULT_FEEDBACK_SINCE_VERSION) {
		linux_dmabuf_feedback_v1 =
			zwp_linux_dmabuf_v1_get_default_feedback(wl->zwp_linux_dmabuf_v1);
		if (linux_dmabuf_feedback_v1 == NULL) {
			fprintf(stderr, "Allocation failed");
			goto error_registry;
		}
		zwp_linux_dmabuf_feedback_v1_add_listener(linux_dmabuf_feedback_v1,
			&linux_dmabuf_feedback_v1_listener_wlbe, &feedback_data);

		if (wl->legacy_drm != NULL) {
			wl_drm_destroy(wl->legacy_drm);
			wl->legacy_drm = NULL;

			free(wl->drm_render_name);
			wl->drm_render_name = NULL;
		}

		wl_display_roundtrip(wl->remote_display); // get linux-dmabuf feedback events

		if (feedback_data.format_table != NULL) {
			munmap(feedback_data.format_table, feedback_data.format_table_size);
		}

		zwp_linux_dmabuf_feedback_v1_destroy(linux_dmabuf_feedback_v1);
	}

	if (wl->zwp_linux_dmabuf_v1) {
		wl->backend.buffer_caps |= WLR_BUFFER_CAP_DMABUF;
	}
	if (wl->shm) {
		wl->backend.buffer_caps |= WLR_BUFFER_CAP_SHM;
	}

	int fd = wl_display_get_fd(wl->remote_display);
	wl->remote_display_src = wl_event_loop_add_fd(loop, fd, WL_EVENT_READABLE,
		dispatch_events_wlbe, wl);
	if (!wl->remote_display_src) {
		fprintf(stderr, "Failed to create event source");
		goto error_registry;
	}
	wl_event_source_check(wl->remote_display_src);

	if (wl->drm_render_name != NULL) {
		fprintf(stderr, "Opening DRM render node %s", wl->drm_render_name);
		wl->drm_fd = open(wl->drm_render_name, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (wl->drm_fd < 0) {
			fprintf(stderr, "Failed to open DRM render node %s",
				wl->drm_render_name);
			goto error_remote_display_src;
		}
	} else {
		wl->drm_fd = -1;
	}

	wl->event_loop_destroy.notify = handle_event_loop_destroy_wlbe;
	wl_event_loop_add_destroy_listener(loop, &wl->event_loop_destroy);

	const char *token = getenv("XDG_ACTIVATION_TOKEN");
	if (token != NULL) {
		wl->activation_token = strdup(token);
		unsetenv("XDG_ACTIVATION_TOKEN");
	}

	return &wl->backend;

error_remote_display_src:
	wl_event_source_remove(wl->remote_display_src);
error_registry:
	free(wl->drm_render_name);
	if (wl->compositor) {
		wl_compositor_destroy(wl->compositor);
	}
	if (wl->xdg_wm_base) {
		xdg_wm_base_destroy(wl->xdg_wm_base);
	}
	wl_registry_destroy(wl->registry);
error_queue:
	wl_event_queue_destroy(wl->busy_loop_queue);
error_display:
	if (wl->own_remote_display) {
		wl_display_disconnect(wl->remote_display);
	}
error_wl:
	wyo_backend_finish(&wl->backend);
	free(wl);
	return NULL;
}

struct wl_display *wyo_wl_backend_get_remote_display(struct wlr_backend *backend) {
	struct wlr_wl_backend *wl = get_wl_backend_from_backend(backend);
	return wl->remote_display;
}

static const uint32_t SUPPORTED_OUTPUT_STATE_wlo =
	WYO_OUTPUT_STATE_BACKEND_OPTIONAL |
	WYO_OUTPUT_STATE_BUFFER |
	WYO_OUTPUT_STATE_ENABLED |
	WYO_OUTPUT_STATE_MODE |
	WYO_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED |
	WYO_OUTPUT_STATE_WAIT_TIMELINE |
	WYO_OUTPUT_STATE_SIGNAL_TIMELINE;

static size_t last_output_num_wlo = 0;

static const char *surface_tag_wlo = "wlr_wl_output";

static struct wlr_wl_output *get_wl_output_from_output_wlo(
		struct wyo_output *wlr_output) {
	assert(wyo_output_is_wl(wlr_output));
	struct wlr_wl_output *output = wl_container_of(wlr_output, output, wlr_output);
	return output;
}

struct wlr_wl_output *get_wl_output_from_surface(struct wlr_wl_backend *wl,
		struct wl_surface *surface) {
	if (wl_proxy_get_tag((struct wl_proxy *)surface) != &surface_tag_wlo) {
		return NULL;
	}
	struct wlr_wl_output *output = wl_surface_get_user_data(surface);
	assert(output != NULL);
	if (output->backend != wl) {
		return NULL;
	}
	return output;
}

static void surface_frame_callback_wlo(void *data, struct wl_callback *cb,
		uint32_t time) {
	struct wlr_wl_output *output = data;

	if (cb == NULL) {
		return;
	}

	assert(output->frame_callback == cb);
	wl_callback_destroy(cb);
	output->frame_callback = NULL;

	wyo_output_send_frame(&output->wlr_output);
}

static const struct wl_callback_listener frame_listener_wlo = {
	.done = surface_frame_callback_wlo
};

static void presentation_feedback_destroy_wlo(
		struct wlr_wl_presentation_feedback *feedback) {
	wl_list_remove(&feedback->link);
	wp_presentation_feedback_destroy(feedback->feedback);
	free(feedback);
}

static void presentation_feedback_handle_sync_output_wlo(void *data,
		struct wp_presentation_feedback *feedback, struct wl_output *output) {
	// This space is intentionally left blank
}

static void presentation_feedback_handle_presented_wlo(void *data,
		struct wp_presentation_feedback *wp_feedback, uint32_t tv_sec_hi,
		uint32_t tv_sec_lo, uint32_t tv_nsec, uint32_t refresh_ns,
		uint32_t seq_hi, uint32_t seq_lo, uint32_t flags) {
	struct wlr_wl_presentation_feedback *feedback = data;

	struct wyo_output_event_present event = {
		.commit_seq = feedback->commit_seq,
		.presented = true,
		.when = {
			.tv_sec = ((uint64_t)tv_sec_hi << 32) | tv_sec_lo,
			.tv_nsec = tv_nsec,
		},
		.seq = ((uint64_t)seq_hi << 32) | seq_lo,
		.refresh = refresh_ns,
		.flags = flags,
	};
	wyo_output_send_present(&feedback->output->wlr_output, &event);

	presentation_feedback_destroy_wlo(feedback);
}

static void presentation_feedback_handle_discarded_wlo(void *data,
		struct wp_presentation_feedback *wp_feedback) {
	struct wlr_wl_presentation_feedback *feedback = data;

	struct wyo_output_event_present event = {
		.commit_seq = feedback->commit_seq,
		.presented = false,
	};
	wyo_output_send_present(&feedback->output->wlr_output, &event);

	presentation_feedback_destroy_wlo(feedback);
}

static const struct wp_presentation_feedback_listener
		presentation_feedback_listener_wlo = {
	.sync_output = presentation_feedback_handle_sync_output_wlo,
	.presented = presentation_feedback_handle_presented_wlo,
	.discarded = presentation_feedback_handle_discarded_wlo,
};

static void buffer_remove_drm_syncobj_waiter_wlo(struct wlr_wl_buffer *buffer) {
	wyo_drm_syncobj_timeline_waiter_finish(&buffer->drm_syncobj_waiter);
	buffer->has_drm_syncobj_waiter = false;
}

void destroy_wl_buffer(struct wlr_wl_buffer *buffer) {
	if (buffer == NULL) {
		return;
	}
	wl_list_remove(&buffer->buffer_destroy.link);
	wl_list_remove(&buffer->link);
	wl_buffer_destroy(buffer->wl_buffer);
	if (buffer->has_drm_syncobj_waiter) {
		buffer_remove_drm_syncobj_waiter_wlo(buffer);
	}
	if (!buffer->released) {
		wyo_buffer_unlock(buffer->buffer);
	}
	wyo_drm_syncobj_timeline_unref(buffer->fallback_signal_timeline);
	free(buffer);
}

static void buffer_release_wlo(struct wlr_wl_buffer *buffer) {
	if (buffer->released) {
		return;
	}
	buffer->released = true;
	wyo_buffer_unlock(buffer->buffer); // might free buffer
}

static void buffer_handle_release_wlo(void *data, struct wl_buffer *wl_buffer) {
	struct wlr_wl_buffer *buffer = data;
	if (buffer->has_drm_syncobj_waiter) {
		return;
	}
	buffer_release_wlo(buffer);
}

static const struct wl_buffer_listener buffer_listener_wlo = {
	.release = buffer_handle_release_wlo,
};

static void buffer_handle_drm_syncobj_ready_wlo(struct wlr_drm_syncobj_timeline_waiter *waiter) {
	struct wlr_wl_buffer *buffer = wl_container_of(waiter, buffer, drm_syncobj_waiter);
	buffer_remove_drm_syncobj_waiter_wlo(buffer);
	buffer_release_wlo(buffer);
}

static void buffer_handle_buffer_destroy_wlo(struct wl_listener *listener,
		void *data) {
	struct wlr_wl_buffer *buffer =
		wl_container_of(listener, buffer, buffer_destroy);
	destroy_wl_buffer(buffer);
}

static bool test_buffer_wlo(struct wlr_wl_backend *wl,
		struct wlr_buffer *wlr_buffer) {
	struct wlr_dmabuf_attributes dmabuf;
	struct wlr_shm_attributes shm;
	if (wyo_buffer_get_dmabuf(wlr_buffer, &dmabuf)) {
		return wyo_drm_format_set_has(&wl->linux_dmabuf_v1_formats,
			dmabuf.format, dmabuf.modifier);
	} else if (wyo_buffer_get_shm(wlr_buffer, &shm)) {
		return wyo_drm_format_set_has(&wl->shm_formats, shm.format,
			DRM_FORMAT_MOD_INVALID);
	} else {
		return false;
	}
}

struct dmabuf_listener_data {
	struct wl_buffer *wl_buffer;
	bool done;
};

static void dmabuf_handle_created_wlo(void *data_, struct zwp_linux_buffer_params_v1 *params,
		struct wl_buffer *buffer) {
	struct dmabuf_listener_data *data = data_;
	data->wl_buffer = buffer;
	data->done = true;
	fprintf(stderr, "DMA-BUF imported into parent Wayland compositor");
}

static void dmabuf_handle_failed_wlo(void *data_, struct zwp_linux_buffer_params_v1 *params) {
	struct dmabuf_listener_data *data = data_;
	data->done = true;
	fprintf(stderr, "Failed to import DMA-BUF into parent Wayland compositor");
}

static const struct zwp_linux_buffer_params_v1_listener dmabuf_listener_wlo = {
	.created = dmabuf_handle_created_wlo,
	.failed = dmabuf_handle_failed_wlo,
};

static struct wl_buffer *import_dmabuf_wlo(struct wlr_wl_backend *wl,
		struct wlr_dmabuf_attributes *dmabuf) {
	uint32_t modifier_hi = dmabuf->modifier >> 32;
	uint32_t modifier_lo = (uint32_t)dmabuf->modifier;
	struct zwp_linux_buffer_params_v1 *params =
		zwp_linux_dmabuf_v1_create_params(wl->zwp_linux_dmabuf_v1);
	for (int i = 0; i < dmabuf->n_planes; i++) {
		zwp_linux_buffer_params_v1_add(params, dmabuf->fd[i], i,
			dmabuf->offset[i], dmabuf->stride[i], modifier_hi, modifier_lo);
	}

	struct dmabuf_listener_data data = {0};
	zwp_linux_buffer_params_v1_add_listener(params, &dmabuf_listener_wlo, &data);
	zwp_linux_buffer_params_v1_create(params, dmabuf->width, dmabuf->height, dmabuf->format, 0);

	struct wl_event_queue *display_queue =
		wl_proxy_get_queue((struct wl_proxy *)wl->remote_display);
	wl_proxy_set_queue((struct wl_proxy *)params, wl->busy_loop_queue);

	while (!data.done) {
		if (wl_display_dispatch_queue(wl->remote_display, wl->busy_loop_queue) < 0) {
			fprintf(stderr, "wl_display_dispatch_queue() failed");
			break;
		}
	}

	struct wl_buffer *buffer = data.wl_buffer;
	if (buffer != NULL) {
		wl_proxy_set_queue((struct wl_proxy *)buffer, display_queue);
	}

	zwp_linux_buffer_params_v1_destroy(params);
	return buffer;
}

static struct wl_buffer *import_shm_wlo(struct wlr_wl_backend *wl,
		struct wlr_shm_attributes *shm) {
	enum wl_shm_format wl_shm_format = convert_drm_format_to_wl_shm(shm->format);
	uint32_t size = shm->stride * shm->height;
	struct wl_shm_pool *pool = wl_shm_create_pool(wl->shm, shm->fd, shm->offset + size);
	if (pool == NULL) {
		return NULL;
	}
	struct wl_buffer *wl_buffer = wl_shm_pool_create_buffer(pool, shm->offset,
		shm->width, shm->height, shm->stride, wl_shm_format);
	wl_shm_pool_destroy(pool);
	return wl_buffer;
}

static struct wlr_wl_buffer *create_wl_buffer_wlo(struct wlr_wl_backend *wl,
		struct wlr_buffer *wlr_buffer) {
	if (!test_buffer_wlo(wl, wlr_buffer)) {
		return NULL;
	}

	struct wlr_dmabuf_attributes dmabuf;
	struct wlr_shm_attributes shm;
	struct wl_buffer *wl_buffer;
	if (wyo_buffer_get_dmabuf(wlr_buffer, &dmabuf)) {
		wl_buffer = import_dmabuf_wlo(wl, &dmabuf);
	} else if (wyo_buffer_get_shm(wlr_buffer, &shm)) {
		wl_buffer = import_shm_wlo(wl, &shm);
	} else {
		return NULL;
	}
	if (wl_buffer == NULL) {
		return NULL;
	}

	struct wlr_wl_buffer *buffer = calloc(1, sizeof(*buffer));
	if (buffer == NULL) {
		wl_buffer_destroy(wl_buffer);
		return NULL;
	}
	buffer->wl_buffer = wl_buffer;
	buffer->buffer = wyo_buffer_lock(wlr_buffer);
	wl_list_insert(&wl->buffers, &buffer->link);

	wl_buffer_add_listener(wl_buffer, &buffer_listener_wlo, buffer);

	buffer->buffer_destroy.notify = buffer_handle_buffer_destroy_wlo;
	wl_signal_add(&wlr_buffer->events.destroy, &buffer->buffer_destroy);

	return buffer;
}

static struct wlr_wl_buffer *get_or_create_wl_buffer_wlo(struct wlr_wl_backend *wl,
		struct wlr_buffer *wlr_buffer) {
	struct wlr_wl_buffer *buffer;
	wl_list_for_each(buffer, &wl->buffers, link) {
		// We can only re-use a wlr_wl_buffer if the parent compositor has
		// released it, because wl_buffer.release is per-wl_buffer, not per
		// wl_surface.commit.
		if (buffer->buffer == wlr_buffer && buffer->released) {
			buffer->released = false;
			wyo_buffer_lock(buffer->buffer);
			return buffer;
		}
	}

	return create_wl_buffer_wlo(wl, wlr_buffer);
}

void destroy_wl_drm_syncobj_timeline(struct wlr_wl_drm_syncobj_timeline *timeline) {
	wp_linux_drm_syncobj_timeline_v1_destroy(timeline->wl);
	wyo_addon_finish(&timeline->addon);
	wl_list_remove(&timeline->link);
	free(timeline);
}

static void drm_syncobj_timeline_addon_destroy_wlo(struct wlr_addon *addon) {
	struct wlr_wl_drm_syncobj_timeline *timeline = wl_container_of(addon, timeline, addon);
	destroy_wl_drm_syncobj_timeline(timeline);
}

static const struct wlr_addon_interface drm_syncobj_timeline_addon_impl_wlo = {
	.name = "wlr_wl_drm_syncobj_timeline",
	.destroy = drm_syncobj_timeline_addon_destroy_wlo,
};

static struct wlr_wl_drm_syncobj_timeline *get_or_create_drm_syncobj_timeline_wlo(
		struct wlr_wl_backend *wl, struct wlr_drm_syncobj_timeline *wlr_timeline) {
	struct wlr_addon *addon =
		wyo_addon_find(&wlr_timeline->addons, wl, &drm_syncobj_timeline_addon_impl_wlo);
	if (addon != NULL) {
		struct wlr_wl_drm_syncobj_timeline *timeline = wl_container_of(addon, timeline, addon);
		return timeline;
	}

	struct wlr_wl_drm_syncobj_timeline *timeline = calloc(1, sizeof(*timeline));
	if (timeline == NULL) {
		return NULL;
	}

	timeline->base = wlr_timeline;

	int fd = wyo_drm_syncobj_timeline_export(wlr_timeline);
	if (fd < 0) {
		free(timeline);
		return NULL;
	}

	timeline->wl = wp_linux_drm_syncobj_manager_v1_import_timeline(wl->drm_syncobj_manager_v1, fd);
	close(fd);
	if (timeline->wl == NULL) {
		free(timeline);
		return NULL;
	}

	wyo_addon_init(&timeline->addon, &wlr_timeline->addons, wl, &drm_syncobj_timeline_addon_impl_wlo);
	wl_list_insert(&wl->drm_syncobj_timelines, &timeline->link);

	return timeline;
}

static bool update_title_wlo(struct wlr_wl_output *output, const char *title) {
	struct wyo_output *wlr_output = &output->wlr_output;

	char default_title[64];
	if (title == NULL) {
		snprintf(default_title, sizeof(default_title), "wlroots - %s", wlr_output->name);
		title = default_title;
	}

	char *wl_title = strdup(title);
	if (wl_title == NULL) {
		return false;
	}

	free(output->title);
	output->title = wl_title;
	return true;
}

static bool update_app_id_wlo(struct wlr_wl_output *output, const char *app_id) {
	if (app_id == NULL) {
		app_id = "wlroots";
	}

	char *wl_app_id = strdup(app_id);
	if (wl_app_id == NULL) {
		return false;
	}

	free(output->app_id);
	output->app_id = wl_app_id;
	return true;
}

static bool output_test_wlo(struct wyo_output *wlr_output,
		const struct wyo_output_state *state) {
	struct wlr_wl_output *output =
		get_wl_output_from_output_wlo(wlr_output);

	if (state->committed & WYO_OUTPUT_STATE_BUFFER) {
		// If the size doesn't match, reject buffer (scaling is not currently
		// supported but could be implemented with viewporter)
		int pending_width, pending_height;
		output_pending_resolution(wlr_output, state,
			&pending_width, &pending_height);
		if (state->buffer->width != pending_width ||
				state->buffer->height != pending_height) {
			fprintf(stderr, "Primary buffer size mismatch");
			return false;
		}
		// Source crop is also not currently supported
		struct wlr_fbox src_box;
		output_state_get_buffer_src_box(state, &src_box);
		if (src_box.x != 0.0 || src_box.y != 0.0 ||
				src_box.width != (double)state->buffer->width ||
				src_box.height != (double)state->buffer->height) {
			fprintf(stderr, "Source crop not supported in wayland output");
			return false;
		}
	}

	uint32_t unsupported = state->committed & ~SUPPORTED_OUTPUT_STATE_wlo;
	if (unsupported != 0) {
		fprintf(stderr, "Unsupported output state fields: 0x%"PRIx32,
			unsupported);
		return false;
	}

	// Adaptive sync is effectively always enabled when using the Wayland
	// backend. This is not something we have control over, so we set the state
	// to enabled on creating the output and never allow changing it.
	assert(wlr_output->adaptive_sync_status == WYO_OUTPUT_ADAPTIVE_SYNC_ENABLED);
	if (state->committed & WYO_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED) {
		if (!state->adaptive_sync_enabled) {
			fprintf(stderr, "Disabling adaptive sync is not supported");
			return false;
		}
	}

	if (state->committed & WYO_OUTPUT_STATE_MODE) {
		assert(state->mode_type == WYO_OUTPUT_STATE_MODE_CUSTOM);

		if (state->custom_mode.refresh != 0) {
			fprintf(stderr, "Refresh rates are not supported");
			return false;
		}
	}

	if ((state->committed & WYO_OUTPUT_STATE_BUFFER) &&
			!test_buffer_wlo(output->backend, state->buffer)) {
		fprintf(stderr, "Unsupported buffer format");
		return false;
	}

	if ((state->committed & WYO_OUTPUT_STATE_SIGNAL_TIMELINE) &&
			!(state->committed & WYO_OUTPUT_STATE_WAIT_TIMELINE)) {
		fprintf(stderr, "Signal timeline requires a wait timeline");
		return false;
	}

	if ((state->committed & WYO_OUTPUT_STATE_WAIT_TIMELINE) ||
			(state->committed & WYO_OUTPUT_STATE_SIGNAL_TIMELINE)) {
		struct wlr_dmabuf_attributes dmabuf;
		if (!wyo_buffer_get_dmabuf(state->buffer, &dmabuf)) {
			fprintf(stderr, "Wait/signal timelines require DMA-BUFs");
			return false;
		}
	}

	if (state->committed & WYO_OUTPUT_STATE_LAYERS) {
		// If we can't use a sub-surface for a layer, then we can't use a
		// sub-surface for any layer underneath
		bool supported = output->backend->subcompositor != NULL;
		for (ssize_t i = state->layers_len - 1; i >= 0; i--) {
			struct wyo_output_layer_state *layer_state = &state->layers[i];
			if (layer_state->buffer != NULL) {
				int x = layer_state->dst_box.x;
				int y = layer_state->dst_box.y;
				int width = layer_state->dst_box.width;
				int height = layer_state->dst_box.height;
				bool needs_viewport = width != layer_state->buffer->width ||
					height != layer_state->buffer->height;
				if (!wyo_fbox_empty(&layer_state->src_box)) {
					needs_viewport = needs_viewport ||
						layer_state->src_box.x != 0 ||
						layer_state->src_box.y != 0 ||
						layer_state->src_box.width != width ||
						layer_state->src_box.height != height;
				}
				if (x < 0 || y < 0 ||
						x + width > wlr_output->width ||
						y + height > wlr_output->height ||
						(output->backend->viewporter == NULL && needs_viewport)) {
					supported = false;
				}
				supported = supported &&
					test_buffer_wlo(output->backend, layer_state->buffer);
			}
			layer_state->accepted = supported;
		}
	}

	return true;
}

static void output_layer_handle_addon_destroy_wlo(struct wlr_addon *addon) {
	struct wyo_wl_output_layer *layer = wl_container_of(addon, layer, addon);

	wyo_addon_finish(&layer->addon);
	if (layer->viewport != NULL) {
		wp_viewport_destroy(layer->viewport);
	}
	wl_subsurface_destroy(layer->subsurface);
	wl_surface_destroy(layer->surface);
	free(layer);
}

static const struct wlr_addon_interface output_layer_addon_impl_wlo = {
	.name = "wyo_wl_output_layer",
	.destroy = output_layer_handle_addon_destroy_wlo,
};

static struct wyo_wl_output_layer *get_or_create_output_layer_wlo(
		struct wlr_wl_output *output, struct wyo_output_layer *wlr_layer) {
	assert(output->backend->subcompositor != NULL);

	struct wyo_wl_output_layer *layer;
	struct wlr_addon *addon = wyo_addon_find(&wlr_layer->addons, output,
		&output_layer_addon_impl_wlo);
	if (addon != NULL) {
		layer = wl_container_of(addon, layer, addon);
		return layer;
	}

	layer = calloc(1, sizeof(*layer));
	if (layer == NULL) {
		return NULL;
	}

	wyo_addon_init(&layer->addon, &wlr_layer->addons, output,
		&output_layer_addon_impl_wlo);

	layer->surface = wl_compositor_create_surface(output->backend->compositor);
	layer->subsurface = wl_subcompositor_get_subsurface(
		output->backend->subcompositor, layer->surface, output->surface);

	// Set an empty input region so that input events are handled by the main
	// surface
	struct wl_region *region = wl_compositor_create_region(output->backend->compositor);
	wl_surface_set_input_region(layer->surface, region);
	wl_region_destroy(region);

	if (output->backend->viewporter != NULL) {
		layer->viewport = wp_viewporter_get_viewport(output->backend->viewporter, layer->surface);
	}

	return layer;
}

static bool has_layers_order_changed_wlo(struct wlr_wl_output *output,
		struct wyo_output_layer_state *layers, size_t layers_len) {
	// output_basic_check() ensures that layers_len equals the number of
	// registered output layers
	size_t i = 0;
	struct wyo_output_layer *layer;
	wl_list_for_each(layer, &output->wlr_output.layers, link) {
		assert(i < layers_len);
		const struct wyo_output_layer_state *layer_state = &layers[i];
		if (layer_state->layer != layer) {
			return true;
		}
		i++;
	}
	assert(i == layers_len);
	return false;
}

static void output_layer_unmap_wlo(struct wyo_wl_output_layer *layer) {
	if (!layer->mapped) {
		return;
	}

	wl_surface_attach(layer->surface, NULL, 0, 0);
	wl_surface_commit(layer->surface);
	layer->mapped = false;
}

static void damage_surface_wlo(struct wl_surface *surface,
		const pixman_region32_t *damage) {
	if (damage == NULL) {
		wl_surface_damage_buffer(surface,
			0, 0, INT32_MAX, INT32_MAX);
		return;
	}

	int rects_len;
	const pixman_box32_t *rects = pixman_region32_rectangles(damage, &rects_len);
	for (int i = 0; i < rects_len; i++) {
		const pixman_box32_t *r = &rects[i];
		wl_surface_damage_buffer(surface, r->x1, r->y1,
			r->x2 - r->x1, r->y2 - r->y1);
	}
}

static bool output_layer_commit_wlo(struct wlr_wl_output *output,
		struct wyo_wl_output_layer *layer,
		const struct wyo_output_layer_state *state) {
	if (state->layer->dst_box.x != state->dst_box.x ||
			state->layer->dst_box.y != state->dst_box.y) {
		wl_subsurface_set_position(layer->subsurface, state->dst_box.x, state->dst_box.y);
	}

	if (state->buffer == NULL) {
		output_layer_unmap_wlo(layer);
		return true;
	}

	struct wlr_wl_buffer *buffer =
		get_or_create_wl_buffer_wlo(output->backend, state->buffer);
	if (buffer == NULL) {
		return false;
	}

	if (layer->viewport != NULL &&
			(state->layer->dst_box.width != state->dst_box.width ||
			state->layer->dst_box.height != state->dst_box.height)) {
		wp_viewport_set_destination(layer->viewport, state->dst_box.width, state->dst_box.height);
	}
	if (layer->viewport != NULL && !wyo_fbox_equal(&state->layer->src_box, &state->src_box)) {
		struct wlr_fbox src_box = state->src_box;
		if (wyo_fbox_empty(&src_box)) {
			// -1 resets the box
			src_box = (struct wlr_fbox){
				.x = -1,
				.y = -1,
				.width = -1,
				.height = -1,
			};
		}
		wp_viewport_set_source(layer->viewport,
			wl_fixed_from_double(src_box.x),
			wl_fixed_from_double(src_box.y),
			wl_fixed_from_double(src_box.width),
			wl_fixed_from_double(src_box.height));
	}

	wl_surface_attach(layer->surface, buffer->wl_buffer, 0, 0);
	damage_surface_wlo(layer->surface, state->damage);
	wl_surface_commit(layer->surface);
	layer->mapped = true;
	return true;
}

static bool commit_layers_wlo(struct wlr_wl_output *output,
		struct wyo_output_layer_state *layers, size_t layers_len) {
	if (output->backend->subcompositor == NULL) {
		return true;
	}

	bool reordered = has_layers_order_changed_wlo(output, layers, layers_len);

	struct wyo_wl_output_layer *prev_layer = NULL;
	for (size_t i = 0; i < layers_len; i++) {
		struct wyo_wl_output_layer *layer =
			get_or_create_output_layer_wlo(output, layers[i].layer);
		if (layer == NULL) {
			return false;
		}

		if (!layers[i].accepted) {
			output_layer_unmap_wlo(layer);
			continue;
		}

		if (prev_layer != NULL && reordered) {
			wl_subsurface_place_above(layer->subsurface,
				prev_layer->surface);
		}

		if (!output_layer_commit_wlo(output, layer, &layers[i])) {
			return false;
		}

		prev_layer = layer;
	}

	return true;
}

static void unmap_callback_handle_done_wlo(void *data, struct wl_callback *callback,
		uint32_t cb_data) {
	struct wlr_wl_output *output = data;
	output->unmap_callback = NULL;
	wl_callback_destroy(callback);
}

static const struct wl_callback_listener unmap_callback_listener_wlo = {
	.done = unmap_callback_handle_done_wlo,
};

static bool output_commit_wlo(struct wyo_output *wlr_output, const struct wyo_output_state *state) {
	struct wlr_wl_output *output = get_wl_output_from_output_wlo(wlr_output);

	if (!output_test_wlo(wlr_output, state)) {
		return false;
	}

	struct wlr_wl_backend *wl = output->backend;

	bool pending_enabled = output_pending_enabled(wlr_output, state);

	if (wlr_output->enabled && !pending_enabled) {
		if (output->own_surface) {
			output->unmap_callback = wl_display_sync(output->backend->remote_display);
			if (output->unmap_callback == NULL) {
				return false;
			}
			wl_callback_add_listener(output->unmap_callback, &unmap_callback_listener_wlo, output);
		}

		wl_surface_attach(output->surface, NULL, 0, 0);
		wl_surface_commit(output->surface);

		output->initialized = false;
		output->configured = false;
		output->has_configure_serial = false;
		output->requested_width = output->requested_height = 0;
	} else if (output->own_surface && pending_enabled && !output->initialized) {
		xdg_toplevel_set_title(output->xdg_toplevel, output->title);
		xdg_toplevel_set_app_id(output->xdg_toplevel, output->app_id);
		wl_surface_commit(output->surface);
		output->initialized = true;

		struct wl_event_queue *display_queue =
			wl_proxy_get_queue((struct wl_proxy *)wl->remote_display);
		wl_proxy_set_queue((struct wl_proxy *)output->xdg_surface, wl->busy_loop_queue);
		wl_proxy_set_queue((struct wl_proxy *)output->xdg_toplevel, wl->busy_loop_queue);

		wl_display_flush(wl->remote_display);
		while (!output->configured) {
			if (wl_display_dispatch_queue(wl->remote_display, wl->busy_loop_queue) == -1) {
				fprintf(stderr, "wl_display_dispatch_queue() failed");
				break;
			}
		}

		wl_proxy_set_queue((struct wl_proxy *)output->xdg_surface, display_queue);
		wl_proxy_set_queue((struct wl_proxy *)output->xdg_toplevel, display_queue);

		if (!output->configured) {
			return false;
		}
	}

	struct wlr_wl_buffer *buffer = NULL;
	if (state->committed & WYO_OUTPUT_STATE_BUFFER) {
		const pixman_region32_t *damage = NULL;
		if (state->committed & WYO_OUTPUT_STATE_DAMAGE) {
			damage = &state->damage;
		}

		struct wlr_buffer *wlr_buffer = state->buffer;
		buffer = get_or_create_wl_buffer_wlo(wl, wlr_buffer);
		if (buffer == NULL) {
			return false;
		}

		wl_surface_attach(output->surface, buffer->wl_buffer, 0, 0);
		damage_surface_wlo(output->surface, damage);
	}

	if (state->committed & WYO_OUTPUT_STATE_WAIT_TIMELINE) {
		struct wlr_wl_drm_syncobj_timeline *wait_timeline =
			get_or_create_drm_syncobj_timeline_wlo(wl, state->wait_timeline);

		struct wlr_wl_drm_syncobj_timeline *signal_timeline;
		uint64_t signal_point;
		if (state->committed & WYO_OUTPUT_STATE_SIGNAL_TIMELINE) {
			signal_timeline = get_or_create_drm_syncobj_timeline_wlo(wl, state->signal_timeline);
			signal_point = state->signal_point;
		} else {
			if (buffer->fallback_signal_timeline == NULL) {
				buffer->fallback_signal_timeline =
					wyo_drm_syncobj_timeline_create(wl->drm_fd);
				if (buffer->fallback_signal_timeline == NULL) {
					return false;
				}
			}
			signal_timeline =
				get_or_create_drm_syncobj_timeline_wlo(wl, buffer->fallback_signal_timeline);
			signal_point = ++buffer->fallback_signal_point;
		}

		if (wait_timeline == NULL || signal_timeline == NULL) {
			return false;
		}

		if (output->drm_syncobj_surface_v1 == NULL) {
			output->drm_syncobj_surface_v1 = wp_linux_drm_syncobj_manager_v1_get_surface(
				wl->drm_syncobj_manager_v1, output->surface);
			if (output->drm_syncobj_surface_v1 == NULL) {
				return false;
			}
		}

		uint32_t wait_point_hi = state->wait_point >> 32;
		uint32_t wait_point_lo = state->wait_point & UINT32_MAX;
		uint32_t signal_point_hi = signal_point >> 32;
		uint32_t signal_point_lo = signal_point & UINT32_MAX;

		wp_linux_drm_syncobj_surface_v1_set_acquire_point(output->drm_syncobj_surface_v1,
			wait_timeline->wl, wait_point_hi, wait_point_lo);
		wp_linux_drm_syncobj_surface_v1_set_release_point(output->drm_syncobj_surface_v1,
			signal_timeline->wl, signal_point_hi, signal_point_lo);

		if (!wyo_drm_syncobj_timeline_waiter_init(&buffer->drm_syncobj_waiter,
				signal_timeline->base, signal_point, 0, wl->event_loop,
				buffer_handle_drm_syncobj_ready_wlo)) {
			return false;
		}
		buffer->has_drm_syncobj_waiter = true;
	} else {
		if (output->drm_syncobj_surface_v1 != NULL) {
			wp_linux_drm_syncobj_surface_v1_destroy(output->drm_syncobj_surface_v1);
			output->drm_syncobj_surface_v1 = NULL;
		}
	}

	if ((state->committed & WYO_OUTPUT_STATE_LAYERS) &&
			!commit_layers_wlo(output, state->layers, state->layers_len)) {
		return false;
	}

	if (pending_enabled) {
		if (output->frame_callback != NULL) {
			wl_callback_destroy(output->frame_callback);
		}
		output->frame_callback = wl_surface_frame(output->surface);
		wl_callback_add_listener(output->frame_callback, &frame_listener_wlo, output);

		struct wp_presentation_feedback *wp_feedback = NULL;
		if (wl->presentation != NULL) {
			wp_feedback = wp_presentation_feedback(wl->presentation, output->surface);
		}

		if (output->has_configure_serial) {
			xdg_surface_ack_configure(output->xdg_surface, output->configure_serial);
			output->has_configure_serial = false;
		}

		wl_surface_commit(output->surface);

		if (wp_feedback != NULL) {
			struct wlr_wl_presentation_feedback *feedback =
				calloc(1, sizeof(*feedback));
			if (feedback == NULL) {
				wp_presentation_feedback_destroy(wp_feedback);
				return false;
			}
			feedback->output = output;
			feedback->feedback = wp_feedback;
			feedback->commit_seq = output->wlr_output.commit_seq + 1;
			wl_list_insert(&output->presentation_feedbacks, &feedback->link);

			wp_presentation_feedback_add_listener(wp_feedback,
				&presentation_feedback_listener_wlo, feedback);
		} else {
			struct wyo_output_event_present present_event = {
				.commit_seq = wlr_output->commit_seq + 1,
				.presented = true,
			};
			output_defer_present(wlr_output, present_event);
		}
	}

	wl_display_flush(wl->remote_display);

	return true;
}

static bool output_set_cursor_wlo(struct wyo_output *wlr_output,
		struct wlr_buffer *wlr_buffer, int hotspot_x, int hotspot_y) {
	struct wlr_wl_output *output = get_wl_output_from_output_wlo(wlr_output);
	struct wlr_wl_backend *backend = output->backend;

	output->cursor.hotspot_x = hotspot_x;
	output->cursor.hotspot_y = hotspot_y;

	if (output->cursor.surface == NULL) {
		output->cursor.surface =
			wl_compositor_create_surface(backend->compositor);
	}
	struct wl_surface *surface = output->cursor.surface;

	if (wlr_buffer != NULL) {
		struct wlr_wl_buffer *buffer =
			get_or_create_wl_buffer_wlo(output->backend, wlr_buffer);
		if (buffer == NULL) {
			return false;
		}

		wl_surface_attach(surface, buffer->wl_buffer, 0, 0);
		wl_surface_damage_buffer(surface, 0, 0, INT32_MAX, INT32_MAX);
		wl_surface_commit(surface);
	} else {
		wl_surface_attach(surface, NULL, 0, 0);
		wl_surface_commit(surface);
	}

	update_wl_output_cursor(output);
	wl_display_flush(backend->remote_display);
	return true;
}

static const struct wlr_drm_format_set *output_get_formats_wlo(
		struct wyo_output *wlr_output, uint32_t buffer_caps) {
	struct wlr_wl_output *output = get_wl_output_from_output_wlo(wlr_output);
	if (buffer_caps & WLR_BUFFER_CAP_DMABUF) {
		return &output->backend->linux_dmabuf_v1_formats;
	} else if (buffer_caps & WLR_BUFFER_CAP_SHM) {
		return &output->backend->shm_formats;
	}
	return NULL;
}

static void output_destroy_wlo(struct wyo_output *wlr_output) {
	struct wlr_wl_output *output = get_wl_output_from_output_wlo(wlr_output);
	if (output == NULL) {
		return;
	}

	wyo_output_finish(wlr_output);

	wl_list_remove(&output->link);

	if (output->cursor.surface) {
		wl_surface_destroy(output->cursor.surface);
	}

	if (output->frame_callback) {
		wl_callback_destroy(output->frame_callback);
	}

	struct wlr_wl_presentation_feedback *feedback, *feedback_tmp;
	wl_list_for_each_safe(feedback, feedback_tmp,
			&output->presentation_feedbacks, link) {
		presentation_feedback_destroy_wlo(feedback);
	}

	if (output->unmap_callback) {
		wl_callback_destroy(output->unmap_callback);
	}

	if (output->drm_syncobj_surface_v1) {
		wp_linux_drm_syncobj_surface_v1_destroy(output->drm_syncobj_surface_v1);
	}
	if (output->zxdg_toplevel_decoration_v1) {
		zxdg_toplevel_decoration_v1_destroy(output->zxdg_toplevel_decoration_v1);
	}
	if (output->xdg_toplevel) {
		xdg_toplevel_destroy(output->xdg_toplevel);
	}
	if (output->xdg_surface) {
		xdg_surface_destroy(output->xdg_surface);
	}
	if (output->own_surface) {
		wl_surface_destroy(output->surface);
	}
	wl_display_flush(output->backend->remote_display);

	free(output->title);
	free(output->app_id);

	free(output);
}

void update_wl_output_cursor(struct wlr_wl_output *output) {
	struct wlr_wl_pointer *pointer = output->cursor.pointer;
	if (pointer) {
		assert(pointer->output == output);
		assert(output->enter_serial);

		struct wlr_wl_seat *seat = pointer->seat;
		wl_pointer_set_cursor(seat->wl_pointer, output->enter_serial,
			output->cursor.surface, output->cursor.hotspot_x,
			output->cursor.hotspot_y);
	}
}

static bool output_move_cursor_wlo(struct wyo_output *_output, int x, int y) {
	// TODO: only return true if x == current x and y == current y
	return true;
}

static const struct wyo_output_impl output_impl_wlo = {
	.destroy = output_destroy_wlo,
	.test = output_test_wlo,
	.commit = output_commit_wlo,
	.set_cursor = output_set_cursor_wlo,
	.move_cursor = output_move_cursor_wlo,
	.get_cursor_formats = output_get_formats_wlo,
	.get_primary_formats = output_get_formats_wlo,
};

bool wyo_output_is_wl(struct wyo_output *wlr_output) {
	return wlr_output->impl == &output_impl_wlo;
}

static void xdg_surface_handle_configure_wlo(void *data,
		struct xdg_surface *xdg_surface, uint32_t serial) {
	struct wlr_wl_output *output = data;
	assert(output && output->xdg_surface == xdg_surface);

	int32_t req_width = output->wlr_output.width;
	int32_t req_height = output->wlr_output.height;
	if (output->requested_width > 0) {
		req_width = output->requested_width;
		output->requested_width = 0;
	}
	if (output->requested_height > 0) {
		req_height = output->requested_height;
		output->requested_height = 0;
	}

	if (output->unmap_callback != NULL) {
		return;
	}

	output->configured = true;
	output->has_configure_serial = true;
	output->configure_serial = serial;

	if (!output->wlr_output.enabled) {
		// We're waiting for a configure event after an initial commit to enable
		// the output. Do not notify the compositor about the requested state.
		return;
	}

	struct wyo_output_state state;
	wyo_output_state_init(&state);
	wyo_output_state_set_custom_mode(&state, req_width, req_height, 0);
	wyo_output_send_request_state(&output->wlr_output, &state);
	wyo_output_state_finish(&state);
}

static const struct xdg_surface_listener xdg_surface_listener_wlo = {
	.configure = xdg_surface_handle_configure_wlo,
};

static void xdg_toplevel_handle_configure_wlo(void *data,
		struct xdg_toplevel *xdg_toplevel,
		int32_t width, int32_t height, struct wl_array *states) {
	struct wlr_wl_output *output = data;
	assert(output && output->xdg_toplevel == xdg_toplevel);

	if (width > 0) {
		output->requested_width = width;
	}
	if (height > 0) {
		output->requested_height = height;
	}
}

static void xdg_toplevel_handle_close_wlo(void *data,
		struct xdg_toplevel *xdg_toplevel) {
	struct wlr_wl_output *output = data;
	assert(output && output->xdg_toplevel == xdg_toplevel);

	wyo_output_destroy(&output->wlr_output);
}

static const struct xdg_toplevel_listener xdg_toplevel_listener_wlo = {
	.configure = xdg_toplevel_handle_configure_wlo,
	.close = xdg_toplevel_handle_close_wlo,
};

static struct wlr_wl_output *output_create_wlo(struct wlr_wl_backend *backend,
		struct wl_surface *surface) {
	struct wlr_wl_output *output = calloc(1, sizeof(*output));
	if (output == NULL) {
		fprintf(stderr, "Failed to allocate wlr_wl_output");
		return NULL;
	}
	struct wyo_output *wlr_output = &output->wlr_output;

	struct wyo_output_state state;
	wyo_output_state_init(&state);
	wyo_output_state_set_custom_mode(&state, 1280, 720, 0);

	wyo_output_init(wlr_output, &backend->backend, &output_impl_wlo,
		backend->event_loop, &state);
	wyo_output_state_finish(&state);

	wlr_output->adaptive_sync_status = WYO_OUTPUT_ADAPTIVE_SYNC_ENABLED;

	size_t output_num = ++last_output_num_wlo;

	char name[64];
	snprintf(name, sizeof(name), "WL-%zu", output_num);
	wyo_output_set_name(wlr_output, name);

	char description[128];
	snprintf(description, sizeof(description), "Wayland output %zu", output_num);
	wyo_output_set_description(wlr_output, description);

	output->surface = surface;
	output->backend = backend;
	wl_list_init(&output->presentation_feedbacks);

	wl_proxy_set_tag((struct wl_proxy *)output->surface, &surface_tag_wlo);
	wl_surface_set_user_data(output->surface, output);

	wl_list_insert(&backend->outputs, &output->link);

	return output;
}

static void output_start_wlo(struct wlr_wl_output *output) {
	struct wyo_output *wlr_output = &output->wlr_output;
	struct wlr_wl_backend *backend = output->backend;

	wl_signal_emit_mutable(&backend->backend.events.new_output, wlr_output);

	struct wlr_wl_seat *seat;
	wl_list_for_each(seat, &backend->seats, link) {
		if (seat->wl_pointer) {
			create_pointer(seat, output);
		}
	}
}

struct wyo_output *wyo_wl_output_create(struct wlr_backend *wlr_backend) {
	struct wlr_wl_backend *backend = get_wl_backend_from_backend(wlr_backend);
	if (!backend->started) {
		++backend->requested_outputs;
		return NULL;
	}

	struct wl_surface *surface = wl_compositor_create_surface(backend->compositor);
	if (surface == NULL) {
		fprintf(stderr, "Could not create output surface");
		return NULL;
	}

	struct wlr_wl_output *output = output_create_wlo(backend, surface);
	if (output == NULL) {
		wl_surface_destroy(surface);
		return NULL;
	}

	output->own_surface = true;

	output->xdg_surface =
		xdg_wm_base_get_xdg_surface(backend->xdg_wm_base, output->surface);
	if (!output->xdg_surface) {
		fprintf(stderr, "Could not get xdg surface");
		goto error;
	}

	output->xdg_toplevel =
		xdg_surface_get_toplevel(output->xdg_surface);
	if (!output->xdg_toplevel) {
		fprintf(stderr, "Could not get xdg toplevel");
		goto error;
	}

	if (backend->zxdg_decoration_manager_v1) {
		output->zxdg_toplevel_decoration_v1 =
			zxdg_decoration_manager_v1_get_toplevel_decoration(
			backend->zxdg_decoration_manager_v1, output->xdg_toplevel);
		if (!output->zxdg_toplevel_decoration_v1) {
			fprintf(stderr, "Could not get xdg toplevel decoration");
			goto error;
		}
		zxdg_toplevel_decoration_v1_set_mode(output->zxdg_toplevel_decoration_v1,
			ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
	}

	if (!update_title_wlo(output, NULL)) {
		fprintf(stderr, "Could not allocate xdg toplevel title");
		goto error;
	}
	if (!update_app_id_wlo(output, NULL)) {
		fprintf(stderr, "Could not allocate xdg toplevel app_id");
		goto error;
	}

	xdg_surface_add_listener(output->xdg_surface,
			&xdg_surface_listener_wlo, output);
	xdg_toplevel_add_listener(output->xdg_toplevel,
			&xdg_toplevel_listener_wlo, output);

	wl_display_flush(backend->remote_display);

	output_start_wlo(output);

	// TODO: let the compositor do this bit
	if (backend->activation_v1 && backend->activation_token) {
		xdg_activation_v1_activate(backend->activation_v1,
				backend->activation_token, output->surface);
	}

	return &output->wlr_output;

error:
	wyo_output_destroy(&output->wlr_output);
	return NULL;
}

struct wyo_output *wyo_wl_output_create_from_surface(struct wlr_backend *wlr_backend,
		struct wl_surface *surface) {
	struct wlr_wl_backend *backend = get_wl_backend_from_backend(wlr_backend);
	assert(backend->started);

	struct wlr_wl_output *output = output_create_wlo(backend, surface);
	if (output == NULL) {
		wl_surface_destroy(surface);
		return NULL;
	}

	output_start_wlo(output);

	return &output->wlr_output;
}

void wyo_wl_output_set_title(struct wyo_output *output, const char *title) {
	struct wlr_wl_output *wl_output = get_wl_output_from_output_wlo(output);
	assert(wl_output->xdg_toplevel != NULL);

	if (update_title_wlo(wl_output, title) && wl_output->initialized) {
		xdg_toplevel_set_title(wl_output->xdg_toplevel, wl_output->title);
		wl_display_flush(wl_output->backend->remote_display);
	}
}

void wyo_wl_output_set_app_id(struct wyo_output *output, const char *app_id) {
	struct wlr_wl_output *wl_output = get_wl_output_from_output_wlo(output);
	assert(wl_output->xdg_toplevel != NULL);

	if (update_app_id_wlo(wl_output, app_id) && wl_output->initialized) {
		xdg_toplevel_set_app_id(wl_output->xdg_toplevel, wl_output->app_id);
		wl_display_flush(wl_output->backend->remote_display);
	}
}

struct wl_surface *wyo_wl_output_get_surface(struct wyo_output *output) {
	struct wlr_wl_output *wl_output = get_wl_output_from_output_wlo(output);
	return wl_output->surface;
}

static struct wlr_wl_pointer *output_get_pointer_wlp(struct wlr_wl_output *output,
		const struct wl_pointer *wl_pointer) {
	struct wlr_wl_seat *seat;
	wl_list_for_each(seat, &output->backend->seats, link) {
		if (seat->wl_pointer != wl_pointer) {
			continue;
		}

		struct wlr_wl_pointer *pointer;
		wl_list_for_each(pointer, &seat->pointers, link) {
			if (pointer->output == output) {
				return pointer;
			}
		}
	}

	return NULL;
}

static void pointer_handle_enter_wlp(void *data, struct wl_pointer *wl_pointer,
		uint32_t serial, struct wl_surface *surface, wl_fixed_t sx,
		wl_fixed_t sy) {
	struct wlr_wl_seat *seat = data;
	if (surface == NULL) {
		return;
	}

	struct wlr_wl_output *output = get_wl_output_from_surface(seat->backend, surface);
	if (output == NULL) {
		return;
	}

	struct wlr_wl_pointer *pointer = output_get_pointer_wlp(output, wl_pointer);
	seat->active_pointer = pointer;

	// Manage cursor icon/rendering on output
	struct wlr_wl_pointer *current = output->cursor.pointer;
	if (current && current != pointer) {
		fprintf(stderr, "Ignoring seat '%s' pointer in favor of seat '%s'",
			seat->name, current->seat->name);
		return;
	}

	output->enter_serial = serial;
	output->cursor.pointer = pointer;
	update_wl_output_cursor(output);
}

static void pointer_handle_leave_wlp(void *data, struct wl_pointer *wl_pointer,
		uint32_t serial, struct wl_surface *surface) {
	struct wlr_wl_seat *seat = data;
	if (surface == NULL) {
		return;
	}

	struct wlr_wl_output *output = get_wl_output_from_surface(seat->backend, surface);
	if (output == NULL) {
		return;
	}

	if (seat->active_pointer != NULL &&
			seat->active_pointer->output == output) {
		seat->active_pointer = NULL;
	}

	if (output->cursor.pointer == seat->active_pointer) {
		output->enter_serial = 0;
		output->cursor.pointer = NULL;
	}
}

static void pointer_handle_motion_wlp(void *data, struct wl_pointer *wl_pointer,
		uint32_t time, wl_fixed_t sx, wl_fixed_t sy) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	struct wyo_output *wlr_output = &pointer->output->wlr_output;
	struct wlr_pointer_motion_absolute_event event = {
		.pointer = &pointer->wlr_pointer,
		.time_msec = time,
		.x = wl_fixed_to_double(sx) / wlr_output->width,
		.y = wl_fixed_to_double(sy) / wlr_output->height,
	};
	wl_signal_emit_mutable(&pointer->wlr_pointer.events.motion_absolute, &event);
}

static void pointer_handle_button_wlp(void *data, struct wl_pointer *wl_pointer,
		uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	struct wlr_pointer_button_event event = {
		.pointer = &pointer->wlr_pointer,
		.button = button,
		.state = state,
		.time_msec = time,
	};
	wyo_pointer_notify_button(&pointer->wlr_pointer, &event);
}

static void pointer_handle_axis_wlp(void *data, struct wl_pointer *wl_pointer,
		uint32_t time, uint32_t axis, wl_fixed_t value) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	struct wlr_pointer_axis_event event = {
		.pointer = &pointer->wlr_pointer,
		.delta = wl_fixed_to_double(value),
		.delta_discrete = pointer->axis_discrete,
		.orientation = axis,
		.time_msec = time,
		.source = pointer->axis_source,
		.relative_direction = pointer->axis_relative_direction,
	};
	wl_signal_emit_mutable(&pointer->wlr_pointer.events.axis, &event);

	pointer->axis_discrete = 0;
}

static void pointer_handle_frame_wlp(void *data, struct wl_pointer *wl_pointer) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	wl_signal_emit_mutable(&pointer->wlr_pointer.events.frame,
		&pointer->wlr_pointer);
}

static void pointer_handle_axis_source_wlp(void *data,
		struct wl_pointer *wl_pointer, uint32_t axis_source) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	pointer->axis_source = axis_source;
}

static void pointer_handle_axis_stop_wlp(void *data, struct wl_pointer *wl_pointer,
		uint32_t time, uint32_t axis) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	struct wlr_pointer_axis_event event = {
		.pointer = &pointer->wlr_pointer,
		.delta = 0,
		.delta_discrete = 0,
		.orientation = axis,
		.time_msec = time,
		.source = pointer->axis_source,
	};
	wl_signal_emit_mutable(&pointer->wlr_pointer.events.axis, &event);
}

static void pointer_handle_axis_discrete_wlp(void *data,
		struct wl_pointer *wl_pointer, uint32_t axis, int32_t discrete) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	pointer->axis_discrete = discrete * WLR_POINTER_AXIS_DISCRETE_STEP;
}

static void pointer_handle_axis_value120_wlp(void *data,
		struct wl_pointer *wl_pointer, uint32_t axis, int32_t value120) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	pointer->axis_discrete = value120;
}

static void pointer_handle_axis_relative_direction_wlp(void *data,
		struct wl_pointer *wl_pointer, uint32_t axis, uint32_t direction) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	pointer->axis_relative_direction = direction;
}

static const struct wl_pointer_listener pointer_listener_wlp = {
	.enter = pointer_handle_enter_wlp,
	.leave = pointer_handle_leave_wlp,
	.motion = pointer_handle_motion_wlp,
	.button = pointer_handle_button_wlp,
	.axis = pointer_handle_axis_wlp,
	.frame = pointer_handle_frame_wlp,
	.axis_source = pointer_handle_axis_source_wlp,
	.axis_stop = pointer_handle_axis_stop_wlp,
	.axis_discrete = pointer_handle_axis_discrete_wlp,
	.axis_value120 = pointer_handle_axis_value120_wlp,
	.axis_relative_direction = pointer_handle_axis_relative_direction_wlp,
};

static void gesture_swipe_begin_wlp(void *data,
		struct zwp_pointer_gesture_swipe_v1 *zwp_pointer_gesture_swipe_v1,
		uint32_t serial, uint32_t time, struct wl_surface *surface,
		uint32_t fingers) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	pointer->fingers = fingers;

	struct wlr_pointer_swipe_begin_event wlr_event = {
		.pointer = &pointer->wlr_pointer,
		.time_msec = time,
		.fingers = fingers,
	};
	wl_signal_emit_mutable(&pointer->wlr_pointer.events.swipe_begin, &wlr_event);
}

static void gesture_swipe_update_wlp(void *data,
		struct zwp_pointer_gesture_swipe_v1 *zwp_pointer_gesture_swipe_v1,
		uint32_t time, wl_fixed_t dx, wl_fixed_t dy) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	struct wlr_pointer_swipe_update_event wlr_event = {
		.pointer = &pointer->wlr_pointer,
		.time_msec = time,
		.fingers = pointer->fingers,
		.dx = wl_fixed_to_double(dx),
		.dy = wl_fixed_to_double(dy),
	};
	wl_signal_emit_mutable(&pointer->wlr_pointer.events.swipe_update, &wlr_event);
}

static void gesture_swipe_end_wlp(void *data,
		struct zwp_pointer_gesture_swipe_v1 *zwp_pointer_gesture_swipe_v1,
		uint32_t serial, uint32_t time, int32_t cancelled) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	struct wlr_pointer_swipe_end_event wlr_event = {
		.pointer = &pointer->wlr_pointer,
		.time_msec = time,
		.cancelled = cancelled,
	};
	wl_signal_emit_mutable(&pointer->wlr_pointer.events.swipe_end, &wlr_event);
}

static const struct zwp_pointer_gesture_swipe_v1_listener gesture_swipe_impl_wlp = {
	.begin = gesture_swipe_begin_wlp,
	.update = gesture_swipe_update_wlp,
	.end = gesture_swipe_end_wlp,
};

static void gesture_pinch_begin_wlp(void *data,
		struct zwp_pointer_gesture_pinch_v1 *zwp_pointer_gesture_pinch_v1,
		uint32_t serial, uint32_t time, struct wl_surface *surface,
		uint32_t fingers) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	pointer->fingers = fingers;

	struct wlr_pointer_pinch_begin_event wlr_event = {
		.pointer = &pointer->wlr_pointer,
		.time_msec = time,
		.fingers = pointer->fingers,
	};

	wl_signal_emit_mutable(&pointer->wlr_pointer.events.pinch_begin, &wlr_event);
}

static void gesture_pinch_update_wlp(void *data,
		struct zwp_pointer_gesture_pinch_v1 *zwp_pointer_gesture_pinch_v1,
		uint32_t time, wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t scale,
		wl_fixed_t rotation) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	struct wlr_pointer_pinch_update_event wlr_event = {
		.pointer = &pointer->wlr_pointer,
		.time_msec = time,
		.fingers = pointer->fingers,
		.dx = wl_fixed_to_double(dx),
		.dy = wl_fixed_to_double(dy),
		.scale = wl_fixed_to_double(scale),
		.rotation = wl_fixed_to_double(rotation),
	};
	wl_signal_emit_mutable(&pointer->wlr_pointer.events.pinch_update, &wlr_event);
}

static void gesture_pinch_end_wlp(void *data,
		struct zwp_pointer_gesture_pinch_v1 *zwp_pointer_gesture_pinch_v1,
		uint32_t serial, uint32_t time, int32_t cancelled) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	struct wlr_pointer_pinch_end_event wlr_event = {
		.pointer = &pointer->wlr_pointer,
		.time_msec = time,
		.cancelled = cancelled,
	};
	wl_signal_emit_mutable(&pointer->wlr_pointer.events.pinch_end, &wlr_event);
}

static const struct zwp_pointer_gesture_pinch_v1_listener gesture_pinch_impl_wlp = {
	.begin = gesture_pinch_begin_wlp,
	.update = gesture_pinch_update_wlp,
	.end = gesture_pinch_end_wlp,
};

static void gesture_hold_begin_wlp(void *data,
		struct zwp_pointer_gesture_hold_v1 *zwp_pointer_gesture_hold_v1,
		uint32_t serial, uint32_t time, struct wl_surface *surface,
		uint32_t fingers) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	pointer->fingers = fingers;

	struct wlr_pointer_hold_begin_event wlr_event = {
		.pointer = &pointer->wlr_pointer,
		.time_msec = time,
		.fingers = fingers,
	};
	wl_signal_emit_mutable(&pointer->wlr_pointer.events.hold_begin, &wlr_event);
}

static void gesture_hold_end_wlp(void *data,
		struct zwp_pointer_gesture_hold_v1 *zwp_pointer_gesture_hold_v1,
		uint32_t serial, uint32_t time, int32_t cancelled) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	struct wlr_pointer_hold_end_event wlr_event = {
		.pointer = &pointer->wlr_pointer,
		.time_msec = time,
		.cancelled = cancelled,
	};
	wl_signal_emit_mutable(&pointer->wlr_pointer.events.hold_end, &wlr_event);
}

static const struct zwp_pointer_gesture_hold_v1_listener gesture_hold_impl_wlp = {
	.begin = gesture_hold_begin_wlp,
	.end = gesture_hold_end_wlp,
};

static void relative_pointer_handle_relative_motion_wlp(void *data,
		struct zwp_relative_pointer_v1 *relative_pointer, uint32_t utime_hi,
		uint32_t utime_lo, wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t dx_unaccel,
		wl_fixed_t dy_unaccel) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_pointer *pointer = seat->active_pointer;
	if (pointer == NULL) {
		return;
	}

	uint64_t time_usec = (uint64_t)utime_hi << 32 | utime_lo;

	struct wlr_pointer_motion_event wlr_event = {
		.pointer = &pointer->wlr_pointer,
		.time_msec = (uint32_t)(time_usec / 1000),
		.delta_x = wl_fixed_to_double(dx),
		.delta_y = wl_fixed_to_double(dy),
		.unaccel_dx = wl_fixed_to_double(dx_unaccel),
		.unaccel_dy = wl_fixed_to_double(dy_unaccel),
	};
	wl_signal_emit_mutable(&pointer->wlr_pointer.events.motion, &wlr_event);
}

static const struct zwp_relative_pointer_v1_listener relative_pointer_listener_wlp = {
	.relative_motion = relative_pointer_handle_relative_motion_wlp,
};

const struct wlr_pointer_impl wl_pointer_impl = {
	.name = "wl-pointer",
};

static void destroy_pointer_wlp(struct wlr_wl_pointer *pointer) {
	if (pointer->output->cursor.pointer == pointer) {
		pointer->output->cursor.pointer = NULL;
	}
	if (pointer->seat->active_pointer == pointer) {
		pointer->seat->active_pointer = NULL;
	}

	wyo_pointer_finish(&pointer->wlr_pointer);
	wl_list_remove(&pointer->output_destroy.link);
	wl_list_remove(&pointer->link);
	free(pointer);
}

static void pointer_output_destroy_wlp(struct wl_listener *listener, void *data) {
	struct wlr_wl_pointer *pointer =
		wl_container_of(listener, pointer, output_destroy);
	destroy_pointer_wlp(pointer);
}

void create_pointer(struct wlr_wl_seat *seat, struct wlr_wl_output *output) {
	assert(seat->wl_pointer);

	if (output_get_pointer_wlp(output, seat->wl_pointer)) {
		fprintf(stderr,
			"pointer for output '%s' from seat '%s' already exists",
			output->wlr_output.name, seat->name);
		return;
	}

	fprintf(stderr, "creating pointer for output '%s' from seat '%s'",
		output->wlr_output.name, seat->name);

	struct wlr_wl_pointer *pointer = calloc(1, sizeof(*pointer));
	if (pointer == NULL) {
		fprintf(stderr, "failed to allocate wlr_wl_pointer");
		return;
	}

	char name[64] = {0};
	snprintf(name, sizeof(name), "wayland-pointer-%s", seat->name);
	wyo_pointer_init(&pointer->wlr_pointer, &wl_pointer_impl, name);

	pointer->wlr_pointer.output_name = strdup(output->wlr_output.name);

	pointer->seat = seat;
	pointer->output = output;

	wl_signal_add(&output->wlr_output.events.destroy, &pointer->output_destroy);
	pointer->output_destroy.notify = pointer_output_destroy_wlp;

	wl_signal_emit_mutable(&seat->backend->backend.events.new_input,
		&pointer->wlr_pointer.base);

	wl_list_insert(&seat->pointers, &pointer->link);
}

void init_seat_pointer(struct wlr_wl_seat *seat) {
	assert(seat->wl_pointer);

	struct wlr_wl_backend *backend = seat->backend;

	wl_list_init(&seat->pointers);

	struct wlr_wl_output *output;
	wl_list_for_each(output, &backend->outputs, link) {
		create_pointer(seat, output);
	}

	if (backend->zwp_pointer_gestures_v1) {
		uint32_t version = zwp_pointer_gestures_v1_get_version(
			backend->zwp_pointer_gestures_v1);

		seat->gesture_swipe = zwp_pointer_gestures_v1_get_swipe_gesture(
			backend->zwp_pointer_gestures_v1, seat->wl_pointer);
		zwp_pointer_gesture_swipe_v1_add_listener(seat->gesture_swipe,
			&gesture_swipe_impl_wlp, seat);

		seat->gesture_pinch = zwp_pointer_gestures_v1_get_pinch_gesture(
			backend->zwp_pointer_gestures_v1, seat->wl_pointer);
		zwp_pointer_gesture_pinch_v1_add_listener(seat->gesture_pinch,
			&gesture_pinch_impl_wlp, seat);

		if (version >= ZWP_POINTER_GESTURES_V1_GET_HOLD_GESTURE) {
			seat->gesture_hold = zwp_pointer_gestures_v1_get_hold_gesture(
				backend->zwp_pointer_gestures_v1, seat->wl_pointer);
			zwp_pointer_gesture_hold_v1_add_listener(seat->gesture_hold,
				&gesture_hold_impl_wlp, seat);
		}
	}

	if (backend->zwp_relative_pointer_manager_v1) {
		seat->relative_pointer =
			zwp_relative_pointer_manager_v1_get_relative_pointer(
				backend->zwp_relative_pointer_manager_v1, seat->wl_pointer);
		zwp_relative_pointer_v1_add_listener(seat->relative_pointer,
			&relative_pointer_listener_wlp, seat);
	}

	wl_pointer_add_listener(seat->wl_pointer, &pointer_listener_wlp, seat);
}

void finish_seat_pointer(struct wlr_wl_seat *seat) {
	assert(seat->wl_pointer);

	wl_pointer_release(seat->wl_pointer);

	struct wlr_wl_pointer *pointer, *tmp;
	wl_list_for_each_safe(pointer, tmp, &seat->pointers, link) {
		destroy_pointer_wlp(pointer);
	}

	if (seat->gesture_swipe != NULL) {
		zwp_pointer_gesture_swipe_v1_destroy(seat->gesture_swipe);
	}
	if (seat->gesture_pinch != NULL) {
		zwp_pointer_gesture_pinch_v1_destroy(seat->gesture_pinch);
	}
	if (seat->gesture_hold != NULL) {
		zwp_pointer_gesture_hold_v1_destroy(seat->gesture_hold);
	}
	if (seat->relative_pointer != NULL) {
		zwp_relative_pointer_v1_destroy(seat->relative_pointer);
	}

	seat->wl_pointer = NULL;
	seat->active_pointer = NULL;
}

static void keyboard_handle_keymap_wls(void *data, struct wl_keyboard *wl_keyboard,
		uint32_t format, int32_t fd, uint32_t size) {
	close(fd);
}

static void keyboard_handle_enter_wls(void *data, struct wl_keyboard *wl_keyboard,
		uint32_t serial, struct wl_surface *surface, struct wl_array *keys) {
	struct wlr_keyboard *keyboard = data;

	int64_t time_msec = get_current_time_msec();

	uint32_t *keycode_ptr;
	wl_array_for_each(keycode_ptr, keys) {
		struct wlr_keyboard_key_event event = {
			.keycode = *keycode_ptr,
			.state = WL_KEYBOARD_KEY_STATE_PRESSED,
			.time_msec = time_msec,
			.update_state = false,
		};
		wyo_keyboard_notify_key(keyboard, &event);
	}
}

static void keyboard_handle_leave_wls(void *data, struct wl_keyboard *wl_keyboard,
		uint32_t serial, struct wl_surface *surface) {
	struct wlr_keyboard *keyboard = data;

	int64_t time_msec = get_current_time_msec();
	while (keyboard->num_keycodes > 0) {
		struct wlr_keyboard_key_event event = {
			.keycode = keyboard->keycodes[keyboard->num_keycodes - 1],
			.state = WL_KEYBOARD_KEY_STATE_RELEASED,
			.time_msec = time_msec,
			.update_state = false,
		};
		wyo_keyboard_notify_key(keyboard, &event);
	}
}

static void keyboard_handle_key_wls(void *data, struct wl_keyboard *wl_keyboard,
		uint32_t serial, uint32_t time, uint32_t key, uint32_t state) {
	struct wlr_keyboard *keyboard = data;

	struct wlr_keyboard_key_event wlr_event = {
		.keycode = key,
		.state = state,
		.time_msec = time,
		.update_state = false,
	};
	wyo_keyboard_notify_key(keyboard, &wlr_event);
}

static void keyboard_handle_modifiers_wls(void *data, struct wl_keyboard *wl_keyboard,
		uint32_t serial, uint32_t mods_depressed, uint32_t mods_latched,
		uint32_t mods_locked, uint32_t group) {
	struct wlr_keyboard *keyboard = data;
	wyo_keyboard_notify_modifiers(keyboard, mods_depressed, mods_latched,
		mods_locked, group);
}

static void keyboard_handle_repeat_info_wls(void *data,
		struct wl_keyboard *wl_keyboard, int32_t rate, int32_t delay) {
	// This space is intentionally left blank
}

static const struct wl_keyboard_listener keyboard_listener_wls = {
	.keymap = keyboard_handle_keymap_wls,
	.enter = keyboard_handle_enter_wls,
	.leave = keyboard_handle_leave_wls,
	.key = keyboard_handle_key_wls,
	.modifiers = keyboard_handle_modifiers_wls,
	.repeat_info = keyboard_handle_repeat_info_wls
};

static const struct wlr_keyboard_impl keyboard_impl_wls = {
	.name = "wl-keyboard",
};

void init_seat_keyboard(struct wlr_wl_seat *seat) {
	assert(seat->wl_keyboard);

	char name[128] = {0};
	snprintf(name, sizeof(name), "wayland-keyboard-%s", seat->name);

	wyo_keyboard_init(&seat->wlr_keyboard, &keyboard_impl_wls, name);
	wl_keyboard_add_listener(seat->wl_keyboard, &keyboard_listener_wls,
		&seat->wlr_keyboard);

	wl_signal_emit_mutable(&seat->backend->backend.events.new_input,
		&seat->wlr_keyboard.base);
}

static void touch_coordinates_to_absolute_wls(struct wlr_wl_seat *seat,
		wl_fixed_t x, wl_fixed_t y, double *sx, double *sy) {
	/**
	 * TODO: multi-output touch support
	 * Although the wayland backend supports multi-output pointers, the support
	 * for multi-output touch has been left on the side for simplicity reasons.
	 * If this is a feature you want/need, please open an issue on the wlroots
	 * tracker here https://gitlab.freedesktop.org/wlroots/wlroots/-/issues
	 */
	struct wlr_wl_output *output, *tmp;
	wl_list_for_each_safe(output, tmp, &seat->backend->outputs, link) {
		*sx = wl_fixed_to_double(x) / output->wlr_output.width;
		*sy = wl_fixed_to_double(y) / output->wlr_output.height;
		return; // Choose the first output in the list
	}

	*sx = *sy = 0;
}

static void touch_handle_down_wls(void *data, struct wl_touch *wl_touch,
		uint32_t serial, uint32_t time, struct wl_surface *surface,
		int32_t id, wl_fixed_t x, wl_fixed_t y) {
	struct wlr_wl_seat *seat = data;
	struct wlr_touch *touch = &seat->wlr_touch;

	struct wlr_wl_touch_points *points = &seat->touch_points;
	assert(points->len != sizeof(points->ids) / sizeof(points->ids[0]));
	points->ids[points->len++] = id;

	struct wlr_touch_down_event event = {
		.touch = touch,
		.time_msec = time,
		.touch_id = id,
	};
	touch_coordinates_to_absolute_wls(seat, x, y, &event.x, &event.y);
	wl_signal_emit_mutable(&touch->events.down, &event);
}

static bool remove_touch_point_wls(struct wlr_wl_touch_points *points, int32_t id) {
	size_t i = 0;
	for (; i < points->len; i++) {
		if (points->ids[i] == id) {
			size_t remaining = points->len - i - 1;
			memmove(&points->ids[i], &points->ids[i + 1], remaining * sizeof(id));
			points->len--;
			return true;
		}
	}
	return false;
}

static void touch_handle_up_wls(void *data, struct wl_touch *wl_touch,
		uint32_t serial, uint32_t time, int32_t id) {
	struct wlr_wl_seat *seat = data;
	struct wlr_touch *touch = &seat->wlr_touch;

	remove_touch_point_wls(&seat->touch_points, id);

	struct wlr_touch_up_event event = {
		.touch = touch,
		.time_msec = time,
		.touch_id = id,
	};
	wl_signal_emit_mutable(&touch->events.up, &event);
}

static void touch_handle_motion_wls(void *data, struct wl_touch *wl_touch,
		uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y) {
	struct wlr_wl_seat *seat = data;
	struct wlr_touch *touch = &seat->wlr_touch;

	struct wlr_touch_motion_event event = {
		.touch = touch,
		.time_msec = time,
		.touch_id = id,
	};

	touch_coordinates_to_absolute_wls(seat, x, y, &event.x, &event.y);
	wl_signal_emit_mutable(&touch->events.motion, &event);
}

static void touch_handle_frame_wls(void *data, struct wl_touch *wl_touch) {
	struct wlr_wl_seat *seat = data;
	wl_signal_emit_mutable(&seat->wlr_touch.events.frame, NULL);
}

static void touch_handle_cancel_wls(void *data, struct wl_touch *wl_touch) {
	struct wlr_wl_seat *seat = data;
	struct wlr_touch *touch = &seat->wlr_touch;

	// wayland's cancel event applies to all active touch points
	for (size_t i = 0; i < seat->touch_points.len; i++) {
		struct wlr_touch_cancel_event event = {
			.touch = touch,
			.time_msec = 0,
			.touch_id = seat->touch_points.ids[i],
		};
		wl_signal_emit_mutable(&touch->events.cancel, &event);
	}
	seat->touch_points.len = 0;
}

static void touch_handle_shape_wls(void *data, struct wl_touch *wl_touch,
		int32_t id, wl_fixed_t major, wl_fixed_t minor) {
	// no-op
}

static void touch_handle_orientation_wls(void *data, struct wl_touch *wl_touch,
		int32_t id, wl_fixed_t orientation) {
	// no-op
}

static const struct wl_touch_listener touch_listener_wls = {
	.down = touch_handle_down_wls,
	.up = touch_handle_up_wls,
	.motion = touch_handle_motion_wls,
	.frame = touch_handle_frame_wls,
	.cancel = touch_handle_cancel_wls,
	.shape = touch_handle_shape_wls,
	.orientation = touch_handle_orientation_wls,
};

static const struct wlr_touch_impl touch_impl_wls = {
	.name = "wl-touch",
};

void init_seat_touch(struct wlr_wl_seat *seat) {
	assert(seat->wl_touch);

	char name[128] = {0};
	snprintf(name, sizeof(name), "wayland-touch-%s", seat->name);

	wyo_touch_init(&seat->wlr_touch, &touch_impl_wls, name);

	struct wlr_wl_output *output;
	wl_list_for_each(output, &seat->backend->outputs, link) {
		/* Multi-output touch not supported */
		seat->wlr_touch.output_name = strdup(output->wlr_output.name);
		break;
	}

	wl_touch_add_listener(seat->wl_touch, &touch_listener_wls, seat);
	wl_signal_emit_mutable(&seat->backend->backend.events.new_input,
		&seat->wlr_touch.base);
}

static const struct wl_seat_listener seat_listener_wls;

bool create_wl_seat(struct wl_seat *wl_seat, struct wlr_wl_backend *wl,
		uint32_t global_name) {
	struct wlr_wl_seat *seat = calloc(1, sizeof(*seat));
	if (!seat) {
		fprintf(stderr, "Allocation failed");
		return false;
	}
	seat->wl_seat = wl_seat;
	seat->backend = wl;
	seat->global_name = global_name;
	wl_list_insert(&wl->seats, &seat->link);
	wl_seat_add_listener(wl_seat, &seat_listener_wls, seat);
	return true;
}

void destroy_wl_seat(struct wlr_wl_seat *seat) {
	if (seat->wl_touch) {
		wl_touch_release(seat->wl_touch);
		wyo_touch_finish(&seat->wlr_touch);
	}
	if (seat->wl_pointer) {
		finish_seat_pointer(seat);
	}
	if (seat->wl_keyboard) {
		wl_keyboard_release(seat->wl_keyboard);

		if (seat->backend->started) {
			wyo_keyboard_finish(&seat->wlr_keyboard);
		}
	}
	if (seat->zwp_tablet_seat_v2) {
		finish_seat_tablet(seat);
	}

	free(seat->name);
	assert(seat->wl_seat);
	wl_seat_destroy(seat->wl_seat);

	wl_list_remove(&seat->link);
	free(seat);
}

bool wlr_input_device_is_wl(struct wlr_input_device *dev) {
	switch (dev->type) {
	case WLR_INPUT_DEVICE_KEYBOARD:
		return wyo_keyboard_from_input_device(dev)->impl == &keyboard_impl_wls;
	case WLR_INPUT_DEVICE_POINTER:
		return wyo_pointer_from_input_device(dev)->impl == &wl_pointer_impl;
	case WLR_INPUT_DEVICE_TOUCH:
		return wyo_touch_from_input_device(dev)->impl == &touch_impl_wls;
	case WLR_INPUT_DEVICE_TABLET:
		return wyo_tablet_from_input_device(dev)-> impl == &wl_tablet_impl;
	case WLR_INPUT_DEVICE_TABLET_PAD:
		return wyo_tablet_pad_from_input_device(dev)->impl == &wl_tablet_pad_impl;
	default:
		return false;
	}
}

static void seat_handle_capabilities_wls(void *data, struct wl_seat *wl_seat,
		enum wl_seat_capability caps) {
	struct wlr_wl_seat *seat = data;
	struct wlr_wl_backend *backend = seat->backend;

	if ((caps & WL_SEAT_CAPABILITY_POINTER) && seat->wl_pointer == NULL) {
		fprintf(stderr, "seat '%s' offering pointer", seat->name);

		seat->wl_pointer = wl_seat_get_pointer(wl_seat);
		init_seat_pointer(seat);
	}
	if (!(caps & WL_SEAT_CAPABILITY_POINTER) && seat->wl_pointer != NULL) {
		fprintf(stderr, "seat '%s' dropping pointer", seat->name);
		finish_seat_pointer(seat);
	}

	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && seat->wl_keyboard == NULL) {
		fprintf(stderr, "seat '%s' offering keyboard", seat->name);

		struct wl_keyboard *wl_keyboard = wl_seat_get_keyboard(wl_seat);
		seat->wl_keyboard = wl_keyboard;

		if (backend->started) {
			init_seat_keyboard(seat);
		}
	}
	if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && seat->wl_keyboard != NULL) {
		fprintf(stderr, "seat '%s' dropping keyboard", seat->name);

		wl_keyboard_release(seat->wl_keyboard);
		wyo_keyboard_finish(&seat->wlr_keyboard);

		seat->wl_keyboard = NULL;
	}

	if ((caps & WL_SEAT_CAPABILITY_TOUCH) && seat->wl_touch == NULL) {
		fprintf(stderr, "seat '%s' offering touch", seat->name);

		seat->wl_touch = wl_seat_get_touch(wl_seat);
		if (backend->started) {
			init_seat_touch(seat);
		}
	}
	if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && seat->wl_touch != NULL) {
		fprintf(stderr, "seat '%s' dropping touch", seat->name);

		wl_touch_release(seat->wl_touch);
		wyo_touch_finish(&seat->wlr_touch);
		seat->wl_touch = NULL;
	}
}

static void seat_handle_name_wls(void *data, struct wl_seat *wl_seat,
		const char *name) {
	struct wlr_wl_seat *seat = data;
	free(seat->name);
	seat->name = strdup(name);
}

static const struct wl_seat_listener seat_listener_wls = {
	.capabilities = seat_handle_capabilities_wls,
	.name = seat_handle_name_wls,
};

struct wl_tablet_tool {
	/* static */
	struct wlr_wl_seat *seat;

	/* semi-static */
	struct wlr_wl_output *output;
	double pre_x, pre_y;

	/* per frame */
	double x, y;

	double pressure;
	double distance;
	double tilt_x, tilt_y;
	double rotation;
	double slider;
	double wheel_delta;

	bool is_in;
	bool is_out;

	bool is_up;
	bool is_down;
};

struct wl_tablet_pad_ring {
	struct wl_list link; // tablet_pad_group.rings
	/* static */
	struct zwp_tablet_pad_ring_v2 *ring;
	struct wl_tablet_pad_group *group;
	size_t index;

	/* per frame */
	enum wlr_tablet_pad_ring_source source;
	double angle;
	bool stopped;
};

struct wl_tablet_pad_strip {
	struct wl_list link; // tablet_pad_group.strips
	struct zwp_tablet_pad_strip_v2 *strip;
	struct wl_tablet_pad_group *group;
	size_t index;

	enum wlr_tablet_pad_strip_source source;
	double position;
	bool stopped;
};

struct wl_tablet_pad_group {
	struct zwp_tablet_pad_group_v2 *pad_group;
	struct wlr_tablet_pad *pad;
	unsigned int mode;

	struct wlr_tablet_pad_group group;

	struct wl_list rings; // tablet_pad_ring.link
	struct wl_list strips; // tablet_pad_strips.link
};

static void handle_tablet_pad_ring_source_wlt(void *data,
		struct zwp_tablet_pad_ring_v2 *zwp_tablet_pad_ring_v2,
		uint32_t source) {
	struct wl_tablet_pad_ring *ring = data;
	ring->source = source;
}

static void handle_tablet_pad_ring_angle_wlt(void *data,
		struct zwp_tablet_pad_ring_v2 *zwp_tablet_pad_ring_v2,
		wl_fixed_t degrees) {
	struct wl_tablet_pad_ring *ring = data;
	ring->angle = wl_fixed_to_double(degrees);
}

static void handle_tablet_pad_ring_stop_wlt(void *data,
		struct zwp_tablet_pad_ring_v2 *zwp_tablet_pad_ring_v2) {
	struct wl_tablet_pad_ring *ring = data;
	ring->stopped = true;
}

static void handle_tablet_pad_ring_frame_wlt(void *data,
		struct zwp_tablet_pad_ring_v2 *zwp_tablet_pad_ring_v2,
		uint32_t time) {
	struct wl_tablet_pad_ring *ring = data;

	struct wlr_tablet_pad_ring_event evt = {
		.time_msec = time,
		.source = ring->source,
		.ring = ring->index,
		.position = ring->angle,
		.mode = ring->group->mode,
	};

	if (ring->angle >= 0) {
		wl_signal_emit_mutable(&ring->group->pad->events.ring, &evt);
	}
	if (ring->stopped) {
		evt.position = -1;
		wl_signal_emit_mutable(&ring->group->pad->events.ring, &evt);
	}

	ring->angle = -1;
	ring->stopped = false;
	ring->source = 0;
}

static const struct zwp_tablet_pad_ring_v2_listener tablet_pad_ring_listener_wlt = {
	.source = handle_tablet_pad_ring_source_wlt,
	.angle = handle_tablet_pad_ring_angle_wlt,
	.stop = handle_tablet_pad_ring_stop_wlt,
	.frame = handle_tablet_pad_ring_frame_wlt,
};

static void handle_tablet_pad_strip_source_wlt(void *data,
		struct zwp_tablet_pad_strip_v2 *zwp_tablet_pad_strip_v2,
		uint32_t source) {
	struct wl_tablet_pad_strip *strip = data;
	strip->source = source;
}

static void handle_tablet_pad_strip_position_wlt(void *data,
		struct zwp_tablet_pad_strip_v2 *zwp_tablet_pad_strip_v2,
		uint32_t position) {
	struct wl_tablet_pad_strip *strip = data;
	strip->position = (double) position / 65536.0;
}

static void handle_tablet_pad_strip_stop_wlt(void *data,
		struct zwp_tablet_pad_strip_v2 *zwp_tablet_pad_strip_v2) {
	struct wl_tablet_pad_strip *strip = data;
	strip->stopped = true;
}

static void handle_tablet_pad_strip_frame_wlt(void *data,
		struct zwp_tablet_pad_strip_v2 *zwp_tablet_pad_strip_v2,
		uint32_t time) {
	struct wl_tablet_pad_strip *strip = data;

	struct wlr_tablet_pad_strip_event evt = {
		.time_msec = time,
		.source = strip->source,
		.strip = strip->index,
		.position = strip->position,
		.mode = strip->group->mode,
	};

	if (strip->position >= 0) {
		wl_signal_emit_mutable(&strip->group->pad->events.strip, &evt);
	}
	if (strip->stopped) {
		evt.position = -1;
		wl_signal_emit_mutable(&strip->group->pad->events.strip, &evt);
	}

	strip->position = -1;
	strip->stopped = false;
	strip->source = 0;
}

static const struct zwp_tablet_pad_strip_v2_listener tablet_pad_strip_listener_wlt = {
	.source = handle_tablet_pad_strip_source_wlt,
	.position = handle_tablet_pad_strip_position_wlt,
	.stop = handle_tablet_pad_strip_stop_wlt,
	.frame = handle_tablet_pad_strip_frame_wlt,
};

static void handle_tablet_pad_group_buttons_wlt(void *data,
		struct zwp_tablet_pad_group_v2 *pad_group,
		struct wl_array *buttons) {
	struct wl_tablet_pad_group *group = data;

	free(group->group.buttons);
	group->group.buttons = calloc(1, buttons->size);
	if (!group->group.buttons) {
		// FIXME: Add actual error handling
		return;
	}

	group->group.button_count = buttons->size / sizeof(int);
	memcpy(group->group.buttons, buttons->data, buttons->size);
}

static void handle_tablet_pad_group_modes_wlt(void *data,
		struct zwp_tablet_pad_group_v2 *pad_group, uint32_t modes) {
	struct wl_tablet_pad_group *group = data;

	group->group.mode_count = modes;
}

static void handle_tablet_pad_group_ring_wlt(void *data,
		struct zwp_tablet_pad_group_v2 *pad_group,
		struct zwp_tablet_pad_ring_v2 *ring) {
	struct wl_tablet_pad_group *group = data;
	struct wl_tablet_pad_ring *tablet_ring = calloc(1, sizeof(*tablet_ring));
	if (!tablet_ring) {
		zwp_tablet_pad_ring_v2_destroy(ring);
		return;
	}
	tablet_ring->index = group->pad->ring_count++;
	tablet_ring->group = group;
	zwp_tablet_pad_ring_v2_add_listener(ring, &tablet_pad_ring_listener_wlt,
		tablet_ring);

	group->group.rings = realloc(group->group.rings,
		++group->group.ring_count * sizeof(unsigned int));
	group->group.rings[group->group.ring_count - 1] =
		tablet_ring->index;
}

static void handle_tablet_pad_group_strip_wlt(void *data,
		struct zwp_tablet_pad_group_v2 *pad_group,
		struct zwp_tablet_pad_strip_v2 *strip) {
	struct wl_tablet_pad_group *group = data;
	struct wl_tablet_pad_strip *tablet_strip = calloc(1, sizeof(*tablet_strip));
	if (!tablet_strip) {
		zwp_tablet_pad_strip_v2_destroy(strip);
		return;
	}
	tablet_strip->index = group->pad->strip_count++;
	tablet_strip->group = group;
	zwp_tablet_pad_strip_v2_add_listener(strip, &tablet_pad_strip_listener_wlt,
		tablet_strip);

	group->group.strips = realloc(group->group.strips,
		++group->group.strip_count * sizeof(unsigned int));
	group->group.strips[group->group.strip_count - 1] =
		tablet_strip->index;
}

static void handle_tablet_pad_group_done_wlt(void *data,
		struct zwp_tablet_pad_group_v2 *pad_group) {
	/* Empty for now */
}

static void handle_tablet_pad_group_mode_switch_wlt(void *data,
		struct zwp_tablet_pad_group_v2 *pad_group,
		uint32_t time, uint32_t serial, uint32_t mode) {
	struct wl_tablet_pad_group *group = data;
	group->mode = mode;
}

static void destroy_tablet_pad_group_wlt(struct wl_tablet_pad_group *group) {
	/* No need to remove the link on strips rings as long as we do *not*
	 * wl_list_remove on the wl_groups ring/strip attributes here */
	struct wl_tablet_pad_ring *ring, *tmp_ring;
	wl_list_for_each_safe(ring, tmp_ring, &group->rings, link) {
		zwp_tablet_pad_ring_v2_destroy(ring->ring);
		free(ring);
	}

	struct wl_tablet_pad_strip *strip, *tmp_strip;
	wl_list_for_each_safe(strip, tmp_strip, &group->strips, link) {
		zwp_tablet_pad_strip_v2_destroy(strip->strip);
		free(strip);
	}

	zwp_tablet_pad_group_v2_destroy(group->pad_group);

	free(group->group.buttons);
	free(group->group.strips);
	free(group->group.rings);
	wl_list_remove(&group->group.link);

	free(group);
}

static const struct zwp_tablet_pad_group_v2_listener tablet_pad_group_listener_wlt = {
	.buttons = handle_tablet_pad_group_buttons_wlt,
	.modes = handle_tablet_pad_group_modes_wlt,
	.ring = handle_tablet_pad_group_ring_wlt,
	.strip = handle_tablet_pad_group_strip_wlt,
	.done = handle_tablet_pad_group_done_wlt,
	.mode_switch = handle_tablet_pad_group_mode_switch_wlt,
};

static void handle_tablet_pad_group_wlt(void *data,
		struct zwp_tablet_pad_v2 *zwp_tablet_pad,
		struct zwp_tablet_pad_group_v2 *pad_group) {
	struct wlr_wl_seat *seat = data;
	struct wlr_tablet_pad *pad = &seat->wlr_tablet_pad;

	struct wl_tablet_pad_group *group = calloc(1, sizeof(*group));
	if (!group) {
		fprintf(stderr, "failed to allocate tablet_pad_group");
		zwp_tablet_pad_group_v2_destroy(pad_group);
		return;
	}
	group->pad_group = pad_group;
	group->pad = pad;

	wl_list_init(&group->rings);
	wl_list_init(&group->strips);

	zwp_tablet_pad_group_v2_add_listener(pad_group,
		&tablet_pad_group_listener_wlt, group);

	wl_list_insert(&pad->groups, &group->group.link);
}

static void handle_tablet_pad_path_wlt(void *data,
		struct zwp_tablet_pad_v2 *zwp_tablet_pad_v2, const char *path) {
	struct wlr_wl_seat *seat = data;
	struct wlr_tablet_pad *tablet_pad = &seat->wlr_tablet_pad;

	char **dst = wl_array_add(&tablet_pad->paths, sizeof(char *));
	*dst = strdup(path);
}

static void handle_tablet_pad_buttons_wlt(void *data,
		struct zwp_tablet_pad_v2 *zwp_tablet_pad_v2, uint32_t buttons) {
	struct wlr_wl_seat *seat = data;
	struct wlr_tablet_pad *tablet_pad = &seat->wlr_tablet_pad;

	tablet_pad->button_count = buttons;
}

static void handle_tablet_pad_button_wlt(void *data,
		struct zwp_tablet_pad_v2 *zwp_tablet_pad_v2,
		uint32_t time, uint32_t button, uint32_t state) {
	struct wlr_wl_seat *seat = data;
	struct wlr_tablet_pad_button_event evt = {
		.time_msec = time,
		.button = button,
		.state = state,
		.mode = 0,
		.group = 0,
	};

	wl_signal_emit_mutable(&seat->wlr_tablet_pad.events.button, &evt);
}

static void handle_tablet_pad_done_wlt(void *data,
		struct zwp_tablet_pad_v2 *zwp_tablet_pad_v2) {
	struct wlr_wl_seat *seat = data;
	wl_signal_emit_mutable(&seat->backend->backend.events.new_input,
		&seat->wlr_tablet_pad.base);
}

static void handle_tablet_pad_enter_wlt(void *data,
		struct zwp_tablet_pad_v2 *zwp_tablet_pad_v2,
		uint32_t serial, struct zwp_tablet_v2 *tablet_p,
		struct wl_surface *surface) {
	struct wlr_wl_seat *seat = data;
	assert(seat->zwp_tablet_v2 == tablet_p);

	wl_signal_emit_mutable(&seat->wlr_tablet_pad.events.attach_tablet,
		&seat->wlr_tablet_tool);
}

static void handle_tablet_pad_leave_wlt(void *data,
		struct zwp_tablet_pad_v2 *zwp_tablet_pad_v2,
		uint32_t serial, struct wl_surface *surface) {
	/* Empty. Probably staying that way, unless we want to create/destroy
	 * tablet on enter/leave events (ehh) */
}

static void handle_tablet_pad_removed_wlt(void *data,
		struct zwp_tablet_pad_v2 *zwp_tablet_pad_v2) {
	struct wlr_wl_seat *seat = data;

	struct wlr_tablet_pad *tablet_pad = &seat->wlr_tablet_pad;
	struct wl_tablet_pad_group *group, *it;
	wl_list_for_each_safe(group, it, &tablet_pad->groups, group.link) {
		destroy_tablet_pad_group_wlt(group);
	}

	wyo_tablet_pad_finish(tablet_pad);
	zwp_tablet_pad_v2_destroy(seat->zwp_tablet_pad_v2);
	seat->zwp_tablet_pad_v2 = NULL;
}

static const struct zwp_tablet_pad_v2_listener tablet_pad_listener_wlt = {
	.group = handle_tablet_pad_group_wlt,
	.path = handle_tablet_pad_path_wlt,
	.buttons = handle_tablet_pad_buttons_wlt,
	.button = handle_tablet_pad_button_wlt,
	.done = handle_tablet_pad_done_wlt,
	.enter = handle_tablet_pad_enter_wlt,
	.leave = handle_tablet_pad_leave_wlt,
	.removed = handle_tablet_pad_removed_wlt,
};

const struct wlr_tablet_pad_impl wl_tablet_pad_impl = {
	.name = "wl-tablet-pad",
};

static void handle_pad_added_wlt(void *data,
		struct zwp_tablet_seat_v2 *zwp_tablet_seat_v2,
		struct zwp_tablet_pad_v2 *zwp_tablet_pad_v2) {
	struct wlr_wl_seat *seat = data;
	if (seat->zwp_tablet_pad_v2 != NULL) {
		fprintf(stderr, "zwp_tablet_pad_v2 is already present");
		zwp_tablet_pad_v2_destroy(zwp_tablet_pad_v2);
		return;
	}

	seat->zwp_tablet_pad_v2 = zwp_tablet_pad_v2;
	zwp_tablet_pad_v2_add_listener(zwp_tablet_pad_v2, &tablet_pad_listener_wlt,
		seat);

	wyo_tablet_pad_init(&seat->wlr_tablet_pad, &wl_tablet_pad_impl,
		"wlr_tablet_v2");
}

static void handle_tablet_tool_done_wlt(void *data,
		struct zwp_tablet_tool_v2 *id) {
	/* empty */
}

static enum wlr_tablet_tool_type tablet_type_to_wlr_type_wlt(
		enum zwp_tablet_tool_v2_type type) {
	switch (type) {
	case ZWP_TABLET_TOOL_V2_TYPE_PEN:
		return WLR_TABLET_TOOL_TYPE_PEN;
	case ZWP_TABLET_TOOL_V2_TYPE_ERASER:
		return WLR_TABLET_TOOL_TYPE_ERASER;
	case ZWP_TABLET_TOOL_V2_TYPE_BRUSH:
		return WLR_TABLET_TOOL_TYPE_BRUSH;
	case ZWP_TABLET_TOOL_V2_TYPE_PENCIL:
		return WLR_TABLET_TOOL_TYPE_PENCIL;
	case ZWP_TABLET_TOOL_V2_TYPE_AIRBRUSH:
		return WLR_TABLET_TOOL_TYPE_AIRBRUSH;
	case ZWP_TABLET_TOOL_V2_TYPE_MOUSE:
		return WLR_TABLET_TOOL_TYPE_MOUSE;
	case ZWP_TABLET_TOOL_V2_TYPE_LENS:
		return WLR_TABLET_TOOL_TYPE_LENS;
	case ZWP_TABLET_TOOL_V2_TYPE_FINGER:
		// unused, see:
		// https://gitlab.freedesktop.org/wayland/wayland-protocols/-/issues/18
		abort();
	}
	abort(); // unreachable
}

static void handle_tablet_tool_type_wlt(void *data,
		struct zwp_tablet_tool_v2 *id, uint32_t tool_type) {
	struct wl_tablet_tool *tool = data;
	struct wlr_tablet_tool *wlr_tool = &tool->seat->wlr_tablet_tool;
	wlr_tool->type = tablet_type_to_wlr_type_wlt(tool_type);
}

static void handle_tablet_tool_serial_wlt(void *data,
		struct zwp_tablet_tool_v2 *id, uint32_t high, uint32_t low) {
	struct wl_tablet_tool *tool = data;
	struct wlr_tablet_tool *wlr_tool = &tool->seat->wlr_tablet_tool;
	wlr_tool->hardware_serial = ((uint64_t) high) << 32 | (uint64_t) low;
}

static void handle_tablet_tool_id_wacom_wlt(void *data,
		struct zwp_tablet_tool_v2 *id, uint32_t high, uint32_t low) {
	struct wl_tablet_tool *tool = data;
	struct wlr_tablet_tool *wlr_tool = &tool->seat->wlr_tablet_tool;
	wlr_tool->hardware_wacom = ((uint64_t) high) << 32 | (uint64_t) low;
}

static void handle_tablet_tool_capability_wlt(void *data,
		struct zwp_tablet_tool_v2 *id, uint32_t capability) {
	struct wl_tablet_tool *tool = data;
	struct wlr_tablet_tool *wlr_tool = &tool->seat->wlr_tablet_tool;

	/* One event is sent for each capability */
	switch (capability) {
	case ZWP_TABLET_TOOL_V2_CAPABILITY_TILT:
		wlr_tool->tilt = true;
		break;
	case ZWP_TABLET_TOOL_V2_CAPABILITY_PRESSURE:
		wlr_tool->pressure = true;
		break;
	case ZWP_TABLET_TOOL_V2_CAPABILITY_DISTANCE:
		wlr_tool->distance = true;
		break;
	case ZWP_TABLET_TOOL_V2_CAPABILITY_ROTATION:
		wlr_tool->rotation = true;
		break;
	case ZWP_TABLET_TOOL_V2_CAPABILITY_SLIDER:
		wlr_tool->slider = true;
		break;
	case ZWP_TABLET_TOOL_V2_CAPABILITY_WHEEL:
		wlr_tool->wheel = true;
		break;
	}
}

static void handle_tablet_tool_proximity_in_wlt(void *data,
		struct zwp_tablet_tool_v2 *id, uint32_t serial,
		struct zwp_tablet_v2 *tablet_id, struct wl_surface *surface) {
	struct wl_tablet_tool *tool = data;
	assert(tablet_id == tool->seat->zwp_tablet_v2);

	struct wlr_wl_output *output = get_wl_output_from_surface(tool->seat->backend, surface);
	if (output == NULL) {
		return;
	}

	tool->is_in = true;
	tool->output = output;
}

static void handle_tablet_tool_proximity_out_wlt(void *data,
		struct zwp_tablet_tool_v2 *id) {
	struct wl_tablet_tool *tool = data;
	tool->is_out = true;
	tool->output = NULL;
}

static void handle_tablet_tool_down_wlt(void *data, struct zwp_tablet_tool_v2 *id,
		unsigned int serial) {
	struct wl_tablet_tool *tool = data;
	tool->is_down = true;
}

static void handle_tablet_tool_up_wlt(void *data, struct zwp_tablet_tool_v2 *id) {
	struct wl_tablet_tool *tool = data;
	tool->is_up = true;
}

static void handle_tablet_tool_motion_wlt(void *data, struct zwp_tablet_tool_v2 *id,
		wl_fixed_t x, wl_fixed_t y) {
	struct wl_tablet_tool *tool = data;
	struct wlr_wl_output *output = tool->output;
	assert(output);

	tool->x = wl_fixed_to_double(x) / output->wlr_output.width;
	tool->y = wl_fixed_to_double(y) / output->wlr_output.height;
}

static void handle_tablet_tool_pressure_wlt(void *data,
		struct zwp_tablet_tool_v2 *id, uint32_t pressure) {
	struct wl_tablet_tool *tool = data;
	tool->pressure = (double) pressure / 65535.0;
}

static void handle_tablet_tool_distance_wlt(void *data,
		struct zwp_tablet_tool_v2 *id, uint32_t distance) {
	struct wl_tablet_tool *tool = data;
	tool->distance = (double) distance / 65535.0;
}

static void handle_tablet_tool_tilt_wlt(void *data, struct zwp_tablet_tool_v2 *id,
		wl_fixed_t x, wl_fixed_t y) {
	struct wl_tablet_tool *tool = data;
	tool->tilt_x = wl_fixed_to_double(x);
	tool->tilt_y = wl_fixed_to_double(y);
}

static void handle_tablet_tool_rotation_wlt(void *data,
		struct zwp_tablet_tool_v2 *id, wl_fixed_t rotation) {
	struct wl_tablet_tool *tool = data;
	tool->rotation = wl_fixed_to_double(rotation);
}

static void handle_tablet_tool_slider_wlt(void *data, struct zwp_tablet_tool_v2 *id,
		int slider) {
	struct wl_tablet_tool *tool = data;
	tool->slider = (double) slider / 65535.0;;
}

// TODO: This looks wrong :/
static void handle_tablet_tool_wheel_wlt(void *data, struct zwp_tablet_tool_v2 *id,
		wl_fixed_t degree, int clicks) {
	struct wl_tablet_tool *tool = data;
	tool->wheel_delta = wl_fixed_to_double(degree);
}

static void handle_tablet_tool_button_wlt(void *data,
		struct zwp_tablet_tool_v2 *id,
		uint32_t serial, uint32_t button, uint32_t state) {
	struct wl_tablet_tool *tool = data;
	struct wlr_wl_seat *seat = tool->seat;
	struct wlr_tablet *tablet = &seat->wlr_tablet;

	struct wlr_tablet_tool_button_event evt = {
		.tablet = tablet,
		.tool = &seat->wlr_tablet_tool,
		.time_msec = get_current_time_msec(),
		.button = button,
		.state = state == ZWP_TABLET_TOOL_V2_BUTTON_STATE_RELEASED ?
			WLR_BUTTON_RELEASED : WLR_BUTTON_PRESSED,
	};

	wl_signal_emit_mutable(&tablet->events.button, &evt);
}

static void clear_tablet_tool_values_wlt(struct wl_tablet_tool *tool) {
	tool->is_out = tool->is_in = false;
	tool->is_up = tool->is_down = false;
	tool->x = tool->y = NAN;
	tool->pressure = NAN;
	tool->distance = NAN;
	tool->tilt_x = tool->tilt_y = NAN;
	tool->rotation = NAN;
	tool->slider = NAN;
	tool->wheel_delta = NAN;
}

static void handle_tablet_tool_frame_wlt(void *data,
		struct zwp_tablet_tool_v2 *id,
		uint32_t time) {
	struct wl_tablet_tool *tool = data;
	struct wlr_wl_seat *seat = tool->seat;

	if (tool->is_out && tool->is_in) {
		/* we got a tablet tool coming in and out of proximity before
		 * we could process it. Just ignore anything it did */
		goto clear_values;
	}
	struct wlr_tablet *tablet = &seat->wlr_tablet;

	if (tool->is_in) {
		struct wlr_tablet_tool_proximity_event evt = {
			.tablet = tablet,
			.tool = &seat->wlr_tablet_tool,
			.time_msec = time,
			.x = tool->x,
			.y = tool->y,
			.state = WLR_TABLET_TOOL_PROXIMITY_IN,
		};

		wl_signal_emit_mutable(&tablet->events.proximity, &evt);
	}

	{
		struct wlr_tablet_tool_axis_event evt = {
			.tablet = tablet,
			.tool = &seat->wlr_tablet_tool,
			.time_msec = time,
			.updated_axes = 0,
		};

		if (!isnan(tool->x) && !tool->is_in) {
			evt.updated_axes |= WLR_TABLET_TOOL_AXIS_X;
			evt.x = tool->x;
		}

		if (!isnan(tool->y) && !tool->is_in) {
			evt.updated_axes |= WLR_TABLET_TOOL_AXIS_Y;
			evt.y = tool->y;
		}

		if (!isnan(tool->pressure)) {
			evt.updated_axes |= WLR_TABLET_TOOL_AXIS_PRESSURE;
			evt.pressure = tool->pressure;
		}

		if (!isnan(tool->distance)) {
			evt.updated_axes |= WLR_TABLET_TOOL_AXIS_DISTANCE;
			evt.distance = tool->distance;
		}

		if (!isnan(tool->tilt_x)) {
			evt.updated_axes |= WLR_TABLET_TOOL_AXIS_TILT_X;
			evt.tilt_x = tool->tilt_x;
		}

		if (!isnan(tool->tilt_y)) {
			evt.updated_axes |= WLR_TABLET_TOOL_AXIS_TILT_Y;
			evt.tilt_y = tool->tilt_y;
		}

		if (!isnan(tool->rotation)) {
			evt.updated_axes |= WLR_TABLET_TOOL_AXIS_ROTATION;
			evt.rotation = tool->rotation;
		}

		if (!isnan(tool->slider)) {
			evt.updated_axes |= WLR_TABLET_TOOL_AXIS_SLIDER;
			evt.slider = tool->slider;
		}

		if (!isnan(tool->wheel_delta)) {
			evt.updated_axes |= WLR_TABLET_TOOL_AXIS_WHEEL;
			evt.wheel_delta = tool->wheel_delta;
		}

		if (evt.updated_axes) {
			wl_signal_emit_mutable(&tablet->events.axis, &evt);
		}
	}

	/* This will always send down then up if we got both.
	 * Maybe we should send them right away, in case we get up then both in
	 * series?
	 * Downside: Here we have the frame time, if we sent right away, we
	 * need to generate the time */
	if (tool->is_down) {
		struct wlr_tablet_tool_tip_event evt = {
			.tablet = tablet,
			.tool = &seat->wlr_tablet_tool,
			.time_msec = time,
			.x = tool->x,
			.y = tool->y,
			.state = WLR_TABLET_TOOL_TIP_DOWN,
		};

		wl_signal_emit_mutable(&tablet->events.tip, &evt);
	}

	if (tool->is_up) {
		struct wlr_tablet_tool_tip_event evt = {
			.tablet = tablet,
			.tool = &seat->wlr_tablet_tool,
			.time_msec = time,
			.x = tool->x,
			.y = tool->y,
			.state = WLR_TABLET_TOOL_TIP_UP,
		};

		wl_signal_emit_mutable(&tablet->events.tip, &evt);
	}

	if (tool->is_out) {
		struct wlr_tablet_tool_proximity_event evt = {
			.tablet = tablet,
			.tool = &seat->wlr_tablet_tool,
			.time_msec = time,
			.x = tool->x,
			.y = tool->y,
			.state = WLR_TABLET_TOOL_PROXIMITY_OUT,
		};

		wl_signal_emit_mutable(&tablet->events.proximity, &evt);
	}

clear_values:
	clear_tablet_tool_values_wlt(tool);
}

static void handle_tablet_tool_removed_wlt(void *data,
		struct zwp_tablet_tool_v2 *id) {
	struct wl_tablet_tool *tool = data;
	struct wlr_wl_seat *seat = tool->seat;

	zwp_tablet_tool_v2_destroy(seat->zwp_tablet_tool_v2);
	seat->zwp_tablet_tool_v2 = NULL;

	free(tool);
}

static const struct zwp_tablet_tool_v2_listener tablet_tool_listener_wlt = {
	.removed = handle_tablet_tool_removed_wlt,
	.done = handle_tablet_tool_done_wlt,
	.type = handle_tablet_tool_type_wlt,
	.hardware_serial = handle_tablet_tool_serial_wlt,
	.hardware_id_wacom = handle_tablet_tool_id_wacom_wlt,
	.capability = handle_tablet_tool_capability_wlt,

	.proximity_in = handle_tablet_tool_proximity_in_wlt,
	.proximity_out = handle_tablet_tool_proximity_out_wlt,
	.down = handle_tablet_tool_down_wlt,
	.up = handle_tablet_tool_up_wlt,

	.motion = handle_tablet_tool_motion_wlt,
	.pressure = handle_tablet_tool_pressure_wlt,
	.distance = handle_tablet_tool_distance_wlt,
	.tilt = handle_tablet_tool_tilt_wlt,
	.rotation = handle_tablet_tool_rotation_wlt,
	.slider = handle_tablet_tool_slider_wlt,
	.wheel = handle_tablet_tool_wheel_wlt,
	.button = handle_tablet_tool_button_wlt,
	.frame = handle_tablet_tool_frame_wlt,
};

static void handle_tool_added_wlt(void *data,
		struct zwp_tablet_seat_v2 *zwp_tablet_seat_v2,
		struct zwp_tablet_tool_v2 *zwp_tablet_tool_v2) {
	struct wlr_wl_seat *seat = data;
	if (seat->zwp_tablet_tool_v2 != NULL) {
		fprintf(stderr, "zwp_tablet_tool_v2 already present");
		zwp_tablet_tool_v2_destroy(zwp_tablet_tool_v2);
		return;
	}

	wl_signal_init(&seat->wlr_tablet_tool.events.destroy);

	struct wl_tablet_tool *tool = calloc(1, sizeof(*tool));
	if (tool == NULL) {
		fprintf(stderr, "failed to allocate tablet_tool");
		zwp_tablet_tool_v2_destroy(zwp_tablet_tool_v2);
		return;
	}

	tool->seat = seat;
	clear_tablet_tool_values_wlt(tool);

	seat->zwp_tablet_tool_v2 = zwp_tablet_tool_v2;
	zwp_tablet_tool_v2_add_listener(seat->zwp_tablet_tool_v2, &tablet_tool_listener_wlt,
		tool);
}

static void handle_tablet_name_wlt(void *data, struct zwp_tablet_v2 *zwp_tablet_v2,
		const char *name) {
	struct wlr_wl_seat *seat = data;
	struct wlr_tablet *tablet = &seat->wlr_tablet;

	free(tablet->base.name);
	tablet->base.name = strdup(name);
}

static void handle_tablet_id_wlt(void *data, struct zwp_tablet_v2 *zwp_tablet_v2,
		uint32_t vid, uint32_t pid) {
	struct wlr_wl_seat *seat = data;
	struct wlr_tablet *tablet = &seat->wlr_tablet;

	tablet->usb_vendor_id = vid;
	tablet->usb_product_id = pid;
}

static void handle_tablet_path_wlt(void *data, struct zwp_tablet_v2 *zwp_tablet_v2,
		const char *path) {
	struct wlr_wl_seat *seat = data;
	struct wlr_tablet *tablet = &seat->wlr_tablet;

	char **dst = wl_array_add(&tablet->paths, sizeof(char *));
	*dst = strdup(path);
}

static void handle_tablet_done_wlt(void *data, struct zwp_tablet_v2 *zwp_tablet_v2) {
	struct wlr_wl_seat *seat = data;

	wl_signal_emit_mutable(&seat->backend->backend.events.new_input,
		&seat->wlr_tablet.base);
}

static void handle_tablet_removed_wlt(void *data,
		struct zwp_tablet_v2 *zwp_tablet_v2) {
	struct wlr_wl_seat *seat = data;

	wyo_tablet_finish(&seat->wlr_tablet);
	zwp_tablet_v2_destroy(seat->zwp_tablet_v2);
	seat->zwp_tablet_v2 = NULL;
}

static const struct zwp_tablet_v2_listener tablet_listener_wlt = {
	.name = handle_tablet_name_wlt,
	.id = handle_tablet_id_wlt,
	.path = handle_tablet_path_wlt,
	.done = handle_tablet_done_wlt,
	.removed = handle_tablet_removed_wlt,
};

const struct wlr_tablet_impl wl_tablet_impl = {
	.name = "wl-tablet-tool",
};

static void handle_tab_added_wlt(void *data,
		struct zwp_tablet_seat_v2 *zwp_tablet_seat_v2,
		struct zwp_tablet_v2 *zwp_tablet_v2) {
	struct wlr_wl_seat *seat = data;
	if (seat->zwp_tablet_v2 != NULL) {
		fprintf(stderr, "zwp_tablet_v2 already present");
		zwp_tablet_v2_destroy(zwp_tablet_v2);
		return;
	}

	seat->zwp_tablet_v2 = zwp_tablet_v2;
	zwp_tablet_v2_add_listener(zwp_tablet_v2, &tablet_listener_wlt, seat);

	wyo_tablet_init(&seat->wlr_tablet, &wl_tablet_impl, "wlr_tablet_v2");
}

static const struct zwp_tablet_seat_v2_listener tablet_seat_listener_wlt = {
	.tablet_added = handle_tab_added_wlt,
	.tool_added = handle_tool_added_wlt,
	.pad_added = handle_pad_added_wlt,
};

void init_seat_tablet(struct wlr_wl_seat *seat) {
	struct zwp_tablet_manager_v2 *manager = seat->backend->tablet_manager;
	assert(manager);

	/**
	 * TODO: multi tablet support
	 * The wlr_wl_seat should support multiple tablet_v2 devices, but for
	 * the sake of simplicity, it supports only one device of each.
	 * If this is a feature you want/need, please open an issue on the wlroots
	 * tracker here https://gitlab.freedesktop.org/wlroots/wlroots/-/issues
	 */

	seat->zwp_tablet_seat_v2 =
		zwp_tablet_manager_v2_get_tablet_seat(manager, seat->wl_seat);
	if (seat->zwp_tablet_seat_v2 == NULL) {
		fprintf(stderr, "failed to get zwp_tablet_manager_v2 from seat '%s'",
			seat->name);
		return;
	}

	zwp_tablet_seat_v2_add_listener(seat->zwp_tablet_seat_v2,
		&tablet_seat_listener_wlt, seat);
}

void finish_seat_tablet(struct wlr_wl_seat *seat) {
	if (seat->zwp_tablet_v2 != NULL) {
		wyo_tablet_finish(&seat->wlr_tablet);
		zwp_tablet_v2_destroy(seat->zwp_tablet_v2);
	}

	if (seat->zwp_tablet_tool_v2 != NULL) {
		struct wl_tablet_tool *tool =
			zwp_tablet_tool_v2_get_user_data(seat->zwp_tablet_tool_v2);
		free(tool);

		zwp_tablet_tool_v2_destroy(seat->zwp_tablet_tool_v2);
	}

	if (seat->zwp_tablet_pad_v2 != NULL) {
		struct wlr_tablet_pad *tablet_pad = &seat->wlr_tablet_pad;
		struct wl_tablet_pad_group *group, *it;
		wl_list_for_each_safe(group, it, &tablet_pad->groups, group.link) {
			destroy_tablet_pad_group_wlt(group);
		}

		wyo_tablet_pad_finish(tablet_pad);
		zwp_tablet_pad_v2_destroy(seat->zwp_tablet_pad_v2);
	}

	zwp_tablet_seat_v2_destroy(seat->zwp_tablet_seat_v2);
	seat->zwp_tablet_seat_v2 = NULL;
}

#pragma GCC diagnostic pop
