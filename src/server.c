#include <sys/socket.h>
#include <poll.h>
#include "server.h"
#include "alpha-modifier-v1-protocol.h"
#include "color-representation-v1-protocol.h"
#include "color-management-v1-protocol.h"
#include "linux-drm-syncobj-v1-protocol.h"
#include "xwayland-shell-v1-protocol.h"
#include "view.h"
#include "input.h"
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_output_power_management_v1.h>
#include <wlr/types/wlr_content_type_v1.h>
#include <wlr/types/wlr_keyboard_shortcuts_inhibit_v1.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_xdg_toplevel_tag_v1.h>
#include <wlr/types/wlr_xdg_system_bell_v1.h>
#include "xdg-toplevel-tag-v1-protocol.h"
#include "xdg-system-bell-v1-protocol.h"
#include <wlr/types/wlr_xdg_dialog_v1.h>
#include "xdg-dialog-v1-protocol.h"
#include "ext-background-effect-v1-protocol.h"
#include "ext-session-lock-v1-protocol.h"
#include <wlr/types/wlr_virtual_keyboard_v1.h>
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
#include <malloc.h>
#ifdef __NetBSD__
#include <sys/param.h>
#include <sys/sysctl.h>
#endif
#include "render.h"
#include "listener.h"
/* Set in server_create(); used by libinput tablet forwarding below. */
static Server *tablet_forward_server;
#ifdef WYO_WS_DEBUG
static void fake_tablet_start(Server *server);
#endif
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
            if (view->minimized) view_set_minimized(view, false);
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

    if (server->locked && view) {
        view = NULL;
    }

    /* Focusing a view on a hidden workspace (bar click, xdg
     * activation) must switch to that workspace first;
     * otherwise view->output is NULL and focus silently drops. */
    if (view && view->mapped && view->workspace) {
        Output *out = view->output ? view->output :
            (view->workspace->last_output ? view->workspace->last_output :
             server->active_output);
        if (out && view->workspace != out->active_workspace) {
            server_switch_workspace(server, out, view->workspace->id);
        }
    }

    if (view && (!view->mapped || !view->output || view->minimized)) {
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
            view->type == VIEW_TYPE_XDG &&
            view->xdg.xdg_surface &&
            view->xdg.xdg_surface->surface) {
            /* Enter even with no keyboard yet (hotplug/virtual
             * keyboards arrive later; set_keyboard re-enters). */
            static const struct wlr_keyboard_modifiers empty_mods = {0};
            wyo_seat_set_keyboard(server->seat, server->active_keyboard);
            wyo_seat_keyboard_notify_enter(
                server->seat,
                view->xdg.xdg_surface->surface,
                server->active_keyboard ? server->active_keyboard->keycodes : NULL,
                server->active_keyboard ? server->active_keyboard->num_keycodes : 0,
                server->active_keyboard ? &server->active_keyboard->modifiers : &empty_mods
            );
#if defined(WYO_HAS_XWAYLAND)
        } else if (server->seat &&
                   view->type == VIEW_TYPE_XWAYLAND &&
                   view->xwayland.xsurface &&
                   view->xwayland.xsurface->surface) {
            static const struct wlr_keyboard_modifiers empty_mods = {0};
            wyo_seat_set_keyboard(server->seat, server->active_keyboard);
            wyo_seat_keyboard_notify_enter(
                server->seat,
                view->xwayland.xsurface->surface,
                server->active_keyboard ? server->active_keyboard->keycodes : NULL,
                server->active_keyboard ? server->active_keyboard->num_keycodes : 0,
                server->active_keyboard ? &server->active_keyboard->modifiers : &empty_mods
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

static void handle_output_power_set_mode(struct wl_listener *listener, void *data) {
    (void)listener;
    struct wlr_output_power_v1_set_mode_event *event = data;
    if (!event || !event->output) return;
    struct wyo_output *output = (struct wyo_output *)event->output;
    struct wyo_output_state state;
    wyo_output_state_init(&state);
    wyo_output_state_set_enabled(&state,
        event->mode == ZWLR_OUTPUT_POWER_V1_MODE_ON);
    wyo_output_commit_state(output, &state);
    wyo_output_state_finish(&state);
}

static void handle_new_virtual_keyboard(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, new_virtual_keyboard);
    struct wlr_virtual_keyboard_v1 *vkbd = data;
    if (!server || !vkbd) return;
    input_handle_virtual_keyboard(server, &vkbd->keyboard.base);
}

static void handle_session_lock_new_lock(struct wl_listener *listener, void *data);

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

    /* Create the listening socket before backend/renderer init so
     * clients and session scripts waiting on the socket file
     * unblock immediately; connections queue until wl_display_run.
     * Do NOT setenv WAYLAND_DISPLAY here: nested backend
     * autocreate still needs the parent compositor's value. */
    const char *socket_name = wl_display_add_socket_auto(server->display);
    if (!socket_name) return false;
    snprintf(server->socket_name, sizeof(server->socket_name), "%s", socket_name);

    server->loop = wl_display_get_event_loop(server->display);
    server->backend = wyo_backend_autocreate(server->loop, &server->session);
    if (!server->backend) return false;

    server->renderer = wyo_renderer_autocreate(server->backend);
    if (!server->renderer) return false;
    wyo_renderer_init_wl_display(server->renderer, server->display);

    server->allocator = wyo_allocator_autocreate(server->backend, server->renderer);
    if (!server->allocator) return false;

    /* zwp_linux_dmabuf_v1 is created by wyo_renderer_init_wl_display above. */
    wyo_tearing_control_manager_create(server->display, 1);
    wyo_primary_selection_v1_device_manager_create(server->display);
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

    input_method_bridge_init(server);
    struct wyo_text_input_manager_v3 *ti_manager =
        wyo_text_input_manager_v3_create(server->display);
    struct wyo_input_method_manager_v2 *im_manager =
        wyo_input_method_manager_v2_create(server->display);
    input_method_bridge_set_managers(im_manager, ti_manager);
    wyo_pointer_gestures_v1_create(server->display);
    wyo_screencopy_manager_v1_create(server->display);
    wyo_image_capture_create(server->display);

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
    server->lock_tree = wyo_scene_tree_create(server->scene_tree);
    wl_list_init(&server->lock_scene_surfaces);

    if (!server->view_tree || !server->tiled_tree || !server->floating_tree ||
        !server->layer_tree || !server->fullscreen_tree || !server->lock_tree) return false;

    wyo_scene_node_raise_to_top(&server->floating_tree->node);

    server->scene_layout = wyo_scene_attach_output_layout(server->scene, server->output_layout);
    if (!server->scene_layout) return false;

    (void)wyo_presentation_create(server->display, server->backend, 1);

    server->xdg_output_manager = wyo_xdg_output_manager_v1_create(server->display, server->output_layout);

#if defined(WYO_HAS_FOREIGN_TOPLEVEL)
    server->foreign_toplevel_manager = wyo_foreign_toplevel_manager_v1_create(server->display);
    server->ext_foreign_toplevel_list = wlr_ext_foreign_toplevel_list_v1_create(server->display, 1);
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

    tablet_forward_server = server;
    server->tablet_manager = wyo_tablet_v2_create(server->display);
    server->virtual_keyboard_manager =
        wlr_virtual_keyboard_manager_v1_create(server->display);
    server->virtual_pointer_manager =
        wlr_virtual_pointer_manager_v1_create(server->display);
    input_set_virtual_pointer_server(server);
    wyo_pointer_warp_v1_create(server->display);
    input_set_pointer_warp_server(server);
    server->ext_data_control_manager =
        wlr_ext_data_control_manager_v1_create(server->display, 1);
    server->output_power_manager =
        wlr_output_power_manager_v1_create(server->display);
    server->session_lock_manager =
        wlr_session_lock_manager_v1_create(server->display);
    wlr_xdg_toplevel_tag_manager_v1_create(server->display, 1);
    wlr_xdg_system_bell_v1_create(server->display, 1);
    wlr_xdg_wm_dialog_v1_create(server->display, 1);
    wyo_background_effect_create(server->display);
    if (server->session_lock_manager) {
        server->session_lock_new_lock.notify = handle_session_lock_new_lock;
        wl_signal_add(&server->session_lock_manager->events.new_lock,
            &server->session_lock_new_lock);
    }
    wlr_content_type_manager_v1_create(server->display, 1);
    wlr_keyboard_shortcuts_inhibit_v1_create(server->display);
    if (server->output_power_manager) {
        server->output_power_set_mode.notify = handle_output_power_set_mode;
        wl_signal_add(&server->output_power_manager->events.set_mode,
            &server->output_power_set_mode);
    }
    wlr_idle_notifier_v1_create(server->display);
    if (server->virtual_keyboard_manager) {
        server->new_virtual_keyboard.notify = handle_new_virtual_keyboard;
        wl_signal_add(&server->virtual_keyboard_manager->events.new_virtual_keyboard,
            &server->new_virtual_keyboard);
    }
#ifdef WYO_WS_DEBUG
    fake_tablet_start(server);
#endif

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
    /* Lazy Xwayland: spawned on first X11 client, terminated 10s after
     * the last one exits. Saves the X server's ~75 MB RSS at idle. */
    server->xwayland = wyo_xwayland_create(server->display, server->compositor, true);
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

/* Periodic memory hygiene (60s): return freed top-of-heap pages to the
 * OS and release idle blur scratch. Cheap; no allocation in the path. */
static int handle_trim_timer(void *data) {
	Server *server = data;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	uint64_t now_ms = (uint64_t)ts.tv_sec * 1000ull +
		(uint64_t)ts.tv_nsec / 1000000ull;
	if (now_ms - server->last_heap_trim_ms >= 60000ull) {
		server->last_heap_trim_ms = now_ms;
		malloc_trim(0);
	}
	render_trim_idle_blur(server, now_ms);
	if (server->trim_timer) {
		wl_event_source_timer_update(server->trim_timer, 10000);
	}
	return 0;
}

void server_run(Server *server) {
    if (!server->socket_name[0]) {
        fprintf(stderr, "wyowm: no listening socket created\n");
        exit(1);
    }

    if (!wyo_backend_start(server->backend)) {
        fprintf(stderr, "wyowm: backend failed to start\n");
        exit(1);
    }

    setenv("WAYLAND_DISPLAY", server->socket_name, 1);

    wl_event_loop_add_idle(server->loop, spawn_exec_once, server);
    wl_event_loop_add_idle(server->loop, spawn_session_portals, server);

    {
        struct timespec ts0;
        clock_gettime(CLOCK_MONOTONIC, &ts0);
        server->last_heap_trim_ms = (uint64_t)ts0.tv_sec * 1000ull +
            (uint64_t)ts0.tv_nsec / 1000000ull;
        server->trim_timer = wl_event_loop_add_timer(server->loop,
            handle_trim_timer, server);
        if (server->trim_timer) {
            wl_event_source_timer_update(server->trim_timer, 10000);
        }
    }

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

    if (server->trim_timer) {
        wl_event_source_remove(server->trim_timer);
        server->trim_timer = NULL;
    }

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

static int bg_blur_surface_count;

bool wyo_bg_blur_any(void) {
	return bg_blur_surface_count > 0;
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

	/* ext-background-effect: apply pending blur region (double-buffered) */
	if (surface->bg_blur_has_pending) {
		pixman_region32_copy(&surface->bg_blur_current,
			&surface->bg_blur_pending);
		pixman_region32_clear(&surface->bg_blur_pending);
		surface->bg_blur_has_pending = false;
		bool now = pixman_region32_not_empty(&surface->bg_blur_current);
		if (now != surface->bg_blur_counted) {
			bg_blur_surface_count += now ? 1 : -1;
			surface->bg_blur_counted = now;
		}
		/* Blur area changed: repaint the whole surface */
		pixman_region32_union_rect(&surface->buffer_damage,
			&surface->buffer_damage, 0, 0,
			surface->current.width, surface->current.height);
	}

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
	if (surface->bg_blur_counted) {
		bg_blur_surface_count--;
		surface->bg_blur_counted = false;
	}
	pixman_region32_fini(&surface->bg_blur_current);
	pixman_region32_fini(&surface->bg_blur_pending);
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
	pixman_region32_init(&surface->bg_blur_current);
	pixman_region32_init(&surface->bg_blur_pending);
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

	wyo_alpha_modifier_v1_create(display);
	wyo_color_representation_manager_v1_create_with_renderer(display, 1 /* WP_COLOR_REPRESENTATION_VERSION */, renderer);
	wyo_linux_drm_syncobj_manager_v1_create(display, 1, wyo_renderer_get_drm_fd(renderer));

	/* Color management: advertised only when the renderer supports
	 * input color transforms (GLES2 does; pixman falls back to an
	 * empty tf/primaries list and the global is skipped). */
	{
		struct wlr_color_manager_v1_options cm_options = {0};
		static const enum wp_color_manager_v1_render_intent cm_intents[] = {
			WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL,
		};
		size_t cm_tf_len = 0, cm_prim_len = 0;
		cm_options.features.parametric = true;
		cm_options.features.set_mastering_display_primaries = true;
		cm_options.render_intents = cm_intents;
		cm_options.render_intents_len = sizeof(cm_intents) / sizeof(cm_intents[0]);
		cm_options.transfer_functions =
			wyo_color_manager_v1_transfer_function_list_from_renderer(renderer, &cm_tf_len);
		cm_options.transfer_functions_len = cm_tf_len;
		cm_options.primaries =
			wyo_color_manager_v1_primaries_list_from_renderer(renderer, &cm_prim_len);
		cm_options.primaries_len = cm_prim_len;
		if (cm_options.transfer_functions != NULL && cm_options.primaries != NULL) {
			wyo_color_manager_v1_create(display, 2, &cm_options);
		}
		free((void *)cm_options.transfer_functions);
		free((void *)cm_options.primaries);
	}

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
	bool was_fullscreen = xsurface->fullscreen;
	bool was_maxv = xsurface->maximized_vert;
	bool was_maxh = xsurface->maximized_horz;
	bool was_minimized = xsurface->minimized;
	bool was_sticky = xsurface->sticky;
	bool was_shaded = xsurface->shaded;
	bool was_skip_taskbar = xsurface->skip_taskbar;
	bool was_skip_pager = xsurface->skip_pager;
	bool was_above = xsurface->above;
	bool was_below = xsurface->below;
	bool was_demands = xsurface->demands_attention;
	/* The property is authoritative: reset every flag before
	 * applying the listed atoms, so clearing the property
	 * also clears state (previously only fullscreen reset). */
	xsurface->fullscreen = false;
	xsurface->maximized_vert = false;
	xsurface->maximized_horz = false;
	xsurface->minimized = false;
	xsurface->sticky = false;
	xsurface->shaded = false;
	xsurface->skip_taskbar = false;
	xsurface->skip_pager = false;
	xsurface->above = false;
	xsurface->below = false;
	xsurface->demands_attention = false;
	xsurface->modal = false;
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

	/* Property-driven state changes must emit the same signals
	 * as _NET_WM_STATE client messages; otherwise state set
	 * before map (or changed via property) races with view
	 * listeners (e.g. skip-taskbar vs foreign creation). */
	if (was_fullscreen != xsurface->fullscreen) {
		wl_signal_emit_mutable(&xsurface->events.request_fullscreen, NULL);
	}
	if (was_maxv != xsurface->maximized_vert || was_maxh != xsurface->maximized_horz) {
		wl_signal_emit_mutable(&xsurface->events.request_maximize, NULL);
	}
	if (was_minimized != xsurface->minimized) {
		struct wyo_xwayland_minimize_event minimize_event = {
			.surface = xsurface,
			.minimize = xsurface->minimized,
		};
		wl_signal_emit_mutable(&xsurface->events.request_minimize, &minimize_event);
	}
	if (was_sticky != xsurface->sticky) {
		wl_signal_emit_mutable(&xsurface->events.request_sticky, NULL);
	}
	if (was_shaded != xsurface->shaded) {
		wl_signal_emit_mutable(&xsurface->events.request_shaded, NULL);
	}
	if (was_skip_taskbar != xsurface->skip_taskbar) {
		wl_signal_emit_mutable(&xsurface->events.request_skip_taskbar, NULL);
	}
	if (was_skip_pager != xsurface->skip_pager) {
		wl_signal_emit_mutable(&xsurface->events.request_skip_pager, NULL);
	}
	if (was_above != xsurface->above) {
		wl_signal_emit_mutable(&xsurface->events.request_above, NULL);
	}
	if (was_below != xsurface->below) {
		wl_signal_emit_mutable(&xsurface->events.request_below, NULL);
	}
	if (was_demands != xsurface->demands_attention) {
		wl_signal_emit_mutable(&xsurface->events.request_demands_attention, NULL);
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
		wlr_log(WLR_DEBUG, "no name for unhandled event: %u",
			ev->response_type);
		return;
	}

	wlr_log(WLR_DEBUG, "unhandled X11 event: %s (%u)", event_name, ev->response_type);
#else
	wlr_log(WLR_DEBUG, "unhandled X11 event: %u", ev->response_type);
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

/* Tablet protocol forwarding: translate device-level tablet tool/pad
 * events to zwp_tablet_* protocol events. The compositor owns mapping
 * normalized tablet coordinates to surfaces via the active output box
 * plus a scene hit test (mirrors surface_at_cursor in input.c). */
static struct wyo_surface *tablet_surface_at(Server *server, double nx, double ny,
		double *sx, double *sy) {
	Output *out = server->active_output;
	if (!out || !server->scene_tree) {
		return NULL;
	}
	double lx = out->x + nx * (double)out->width;
	double ly = out->y + ny * (double)out->height;
	struct wyo_scene_node *node = wyo_scene_node_at(
		&server->scene_tree->node, lx, ly, sx, sy);
	if (!node || node->type != WYO_SCENE_NODE_BUFFER) {
		return NULL;
	}
	struct wyo_scene_buffer *scene_buffer = wyo_scene_buffer_from_node(node);
	struct wyo_scene_surface *scene_surface =
		wyo_scene_surface_try_from_buffer(scene_buffer);
	if (!scene_surface) {
		return NULL;
	}
	return scene_surface->surface;
}

static struct wlr_tablet_v2_tablet_tool *tablet_protocol_tool(Server *server,
		struct wlr_tablet_tool *dev_tool) {
	if (!dev_tool->data) {
		dev_tool->data = wyo_tablet_tool_create(server->tablet_manager,
			server->seat, dev_tool);
	}
	return dev_tool->data;
}

static void tablet_forward_proximity(Server *server,
		struct wlr_tablet_tool_proximity_event *ev,
		struct wlr_tablet_v2_tablet_pad *ppad) {
	if (!server || !server->tablet_manager) {
		return;
	}
	struct wlr_tablet_v2_tablet *ptab = ev->tablet->data;
	if (!ptab) {
		return;
	}
	struct wlr_tablet_v2_tablet_tool *ptool =
		tablet_protocol_tool(server, ev->tool);
	if (!ptool) {
		return;
	}
	if (ev->state == WLR_TABLET_TOOL_PROXIMITY_IN) {
		double sx = 0, sy = 0;
		struct wyo_surface *surf =
			tablet_surface_at(server, ev->x, ev->y, &sx, &sy);
		if (surf) {
			wyo_tablet_v2_tablet_tool_notify_proximity_in(ptool, ptab, surf);
			wyo_tablet_v2_tablet_tool_notify_motion(ptool, sx, sy);
			if (ppad) {
				wyo_tablet_v2_tablet_pad_notify_enter(ppad, ptab, surf);
			}
		}
	} else {
		struct wyo_surface *last =
			(struct wyo_surface *)ptool->focused_surface;
		wyo_tablet_v2_tablet_tool_notify_proximity_out(ptool);
		if (ppad && last) {
			wyo_tablet_v2_tablet_pad_notify_leave(ppad, last);
		}
	}
}

static void tablet_forward_axis(Server *server,
		struct wlr_tablet_tool_axis_event *ev,
		struct wlr_tablet_v2_tablet_pad *ppad) {
	if (!server || !server->tablet_manager) {
		return;
	}
	struct wlr_tablet_v2_tablet *ptab = ev->tablet->data;
	if (!ptab) {
		return;
	}
	struct wlr_tablet_v2_tablet_tool *ptool =
		tablet_protocol_tool(server, ev->tool);
	if (!ptool) {
		return;
	}
	if (ev->updated_axes & (WLR_TABLET_TOOL_AXIS_X | WLR_TABLET_TOOL_AXIS_Y)) {
		double sx = 0, sy = 0;
		struct wyo_surface *surf =
			tablet_surface_at(server, ev->x, ev->y, &sx, &sy);
		if (surf != (struct wyo_surface *)ptool->focused_surface) {
			struct wyo_surface *last =
				(struct wyo_surface *)ptool->focused_surface;
			if (ptool->focused_surface) {
				wyo_tablet_v2_tablet_tool_notify_proximity_out(ptool);
				if (ppad && last) {
					wyo_tablet_v2_tablet_pad_notify_leave(ppad, last);
				}
			}
			if (surf) {
				wyo_tablet_v2_tablet_tool_notify_proximity_in(ptool, ptab, surf);
				if (ppad) {
					wyo_tablet_v2_tablet_pad_notify_enter(ppad, ptab, surf);
				}
			}
		}
		if (surf) {
			wyo_tablet_v2_tablet_tool_notify_motion(ptool, sx, sy);
		}
	}
	if ((ev->updated_axes & WLR_TABLET_TOOL_AXIS_PRESSURE) && !ptool->focused_surface) {
		/* pressure without focus: nothing to send */
	} else if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_PRESSURE) {
		wyo_tablet_v2_tablet_tool_notify_pressure(ptool, ev->pressure);
	}
	if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_DISTANCE) {
		wyo_tablet_v2_tablet_tool_notify_distance(ptool, ev->distance);
	}
	if (ev->updated_axes & (WLR_TABLET_TOOL_AXIS_TILT_X | WLR_TABLET_TOOL_AXIS_TILT_Y)) {
		wyo_tablet_v2_tablet_tool_notify_tilt(ptool, ev->tilt_x, ev->tilt_y);
	}
	if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_ROTATION) {
		wyo_tablet_v2_tablet_tool_notify_rotation(ptool, ev->rotation);
	}
	if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_SLIDER) {
		wyo_tablet_v2_tablet_tool_notify_slider(ptool, ev->slider);
	}
	if (ev->updated_axes & WLR_TABLET_TOOL_AXIS_WHEEL) {
		wyo_tablet_v2_tablet_tool_notify_wheel(ptool, ev->wheel_delta, 0);
	}
}

static void tablet_forward_tip(Server *server,
		struct wlr_tablet_tool_tip_event *ev) {
	if (!server || !server->tablet_manager) {
		return;
	}
	struct wlr_tablet_v2_tablet_tool *ptool =
		tablet_protocol_tool(server, ev->tool);
	if (!ptool) {
		return;
	}
	if (ev->state == WLR_TABLET_TOOL_TIP_DOWN) {
		double sx = 0, sy = 0;
		struct wyo_surface *surf =
			tablet_surface_at(server, ev->x, ev->y, &sx, &sy);
		if (surf) {
			wyo_tablet_v2_tablet_tool_notify_motion(ptool, sx, sy);
		}
		wyo_tablet_v2_tablet_tool_notify_down(ptool);
		wyo_tablet_tool_v2_start_implicit_grab(ptool);
	} else {
		wyo_tablet_v2_tablet_tool_notify_up(ptool);
	}
}

static void tablet_forward_button(Server *server,
		struct wlr_tablet_tool_button_event *ev) {
	if (!server || !server->tablet_manager) {
		return;
	}
	struct wlr_tablet_v2_tablet_tool *ptool =
		tablet_protocol_tool(server, ev->tool);
	if (!ptool) {
		return;
	}
	bool pressed = ev->state == WLR_BUTTON_PRESSED;
	wyo_tablet_v2_tablet_tool_notify_button(ptool, ev->button,
		pressed ? ZWP_TABLET_PAD_V2_BUTTON_STATE_PRESSED
			: ZWP_TABLET_PAD_V2_BUTTON_STATE_RELEASED);
	if (pressed) {
		wyo_tablet_tool_v2_start_implicit_grab(ptool);
	}
}

static void tablet_forward_pad_button(Server *server,
		struct wlr_tablet_pad *dev_pad,
		struct wlr_tablet_pad_button_event *ev) {
	if (!server || !server->tablet_manager) {
		return;
	}
	struct wlr_tablet_v2_tablet_pad *ppad = dev_pad->data;
	if (!ppad) {
		return;
	}
	wyo_tablet_v2_tablet_pad_notify_button(ppad, ev->button, ev->time_msec,
		ev->state == WLR_BUTTON_PRESSED
			? ZWP_TABLET_PAD_V2_BUTTON_STATE_PRESSED
			: ZWP_TABLET_PAD_V2_BUTTON_STATE_RELEASED);
}

static void tablet_forward_pad_ring(Server *server,
		struct wlr_tablet_pad *dev_pad,
		struct wlr_tablet_pad_ring_event *ev) {
	if (!server || !server->tablet_manager) {
		return;
	}
	struct wlr_tablet_v2_tablet_pad *ppad = dev_pad->data;
	if (!ppad) {
		return;
	}
	wyo_tablet_v2_tablet_pad_notify_ring(ppad, ev->ring, ev->position,
		ev->source == WLR_TABLET_PAD_RING_SOURCE_FINGER, ev->time_msec);
}

static void tablet_forward_pad_strip(Server *server,
		struct wlr_tablet_pad *dev_pad,
		struct wlr_tablet_pad_strip_event *ev) {
	if (!server || !server->tablet_manager) {
		return;
	}
	struct wlr_tablet_v2_tablet_pad *ppad = dev_pad->data;
	if (!ppad) {
		return;
	}
	wyo_tablet_v2_tablet_pad_notify_strip(ppad, ev->strip, ev->position,
		ev->source == WLR_TABLET_PAD_STRIP_SOURCE_FINGER, ev->time_msec);
}


#ifdef WYO_WS_DEBUG
/* Debug-only synthetic tablet (WYO_FAKE_TABLET=1): exercises the tablet
 * protocol end-to-end in the sandbox without graphics-tablet hardware.
 * Emits device-level events through the same forwarding helpers the
 * libinput handlers use. */
static const struct wlr_tablet_impl fake_tablet_impl = { .name = "fake-tablet" };
static const struct wlr_tablet_pad_impl fake_tablet_pad_impl = { .name = "fake-tablet-pad" };

struct fake_tablet_state {
	struct wlr_tablet *tablet;
	struct wlr_tablet_tool *tool;
	struct wlr_tablet_pad *pad;
	struct wl_event_source *timer;
	uint32_t tick;
	bool in_proximity;
	bool tip_down;
};

static int fake_tablet_tick(void *data) {
	struct fake_tablet_state *st = data;
	Server *server = tablet_forward_server;
	uint32_t now = (uint32_t)animation_now_ms();
	st->tick++;
	if (!st->in_proximity) {
		struct wlr_tablet_tool_proximity_event ev = {
			.tablet = st->tablet, .tool = st->tool, .time_msec = now,
			.x = 0.1, .y = 0.15, .state = WLR_TABLET_TOOL_PROXIMITY_IN,
		};
		st->in_proximity = true;
		wl_signal_emit_mutable(&st->tablet->events.proximity, &ev);
		tablet_forward_proximity(server, &ev,
			st->pad ? st->pad->data : NULL);
	} else {
		double phase = (double)(st->tick % 10) / 9.0;
		struct wlr_tablet_tool_axis_event ev = {
			.tablet = st->tablet, .tool = st->tool, .time_msec = now,
			.updated_axes = WLR_TABLET_TOOL_AXIS_X | WLR_TABLET_TOOL_AXIS_Y |
				WLR_TABLET_TOOL_AXIS_PRESSURE,
			.x = 0.02 + 0.20 * phase, .y = 0.15, .pressure = 0.5,
		};
		wl_signal_emit_mutable(&st->tablet->events.axis, &ev);
		tablet_forward_axis(server, &ev, st->pad ? st->pad->data : NULL);
		if (st->tick % 6 == 3) {
			struct wlr_tablet_tool_tip_event tev = {
				.tablet = st->tablet, .tool = st->tool, .time_msec = now,
				.x = ev.x, .y = ev.y,
				.state = st->tip_down ? WLR_TABLET_TOOL_TIP_UP : WLR_TABLET_TOOL_TIP_DOWN,
			};
			st->tip_down = !st->tip_down;
			wl_signal_emit_mutable(&st->tablet->events.tip, &tev);
			tablet_forward_tip(server, &tev);
		}
		if (st->pad && (st->tick % 10 == 5 || st->tick % 10 == 6)) {
			struct wlr_tablet_pad_button_event pev = {
				.time_msec = now, .button = 0,
				.state = (st->tick % 10 == 5) ? WLR_BUTTON_PRESSED : WLR_BUTTON_RELEASED,
				.mode = 0, .group = 0,
			};
			wl_signal_emit_mutable(&st->pad->events.button, &pev);
			tablet_forward_pad_button(server, st->pad, &pev);
		}
	}
	wl_event_source_timer_update(st->timer, 500);
	return 0;
}

static void fake_tablet_start(Server *server) {
	if (getenv("WYO_FAKE_TABLET") == NULL || server->tablet_manager == NULL) {
		return;
	}
	struct fake_tablet_state *st = calloc(1, sizeof(*st));
	st->tablet = calloc(1, sizeof(*st->tablet));
	wyo_tablet_init(st->tablet, &fake_tablet_impl, "Fake Tablet");
	st->tablet->usb_vendor_id = 0x256c;
	st->tablet->usb_product_id = 0x006d;
	st->tool = calloc(1, sizeof(*st->tool));
	st->tool->type = WLR_TABLET_TOOL_TYPE_PEN;
	st->tool->hardware_serial = 0x1234;
	st->tool->pressure = true;
	st->tool->distance = true;
	st->tool->tilt = true;
	wl_signal_init(&st->tool->events.destroy);
	st->pad = calloc(1, sizeof(*st->pad));
	wyo_tablet_pad_init(st->pad, &fake_tablet_pad_impl, "Fake Tablet Pad");
	{
		static unsigned int fake_pad_buttons[] = { 0 };
		struct wlr_tablet_pad_group *group = calloc(1, sizeof(*group));
		group->button_count = 1;
		group->buttons = fake_pad_buttons;
		group->mode_count = 1;
		wl_list_insert(&st->pad->groups, &group->link);
	}
	st->tablet->data = wyo_tablet_create(server->tablet_manager,
		server->seat, &st->tablet->base);
	st->pad->data = wyo_tablet_pad_create(server->tablet_manager,
		server->seat, &st->pad->base);
	st->timer = wl_event_loop_add_timer(server->loop, fake_tablet_tick, st);
	wl_event_source_timer_update(st->timer, 1000);
	fprintf(stderr, "wyoWM: fake tablet enabled (WYO_FAKE_TABLET)\n");
}
#endif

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
	tablet_forward_pad_button(tablet_forward_server, tablet_pad, &wlr_event);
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
	tablet_forward_pad_ring(tablet_forward_server, tablet_pad, &wlr_event);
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
	tablet_forward_pad_strip(tablet_forward_server, tablet_pad, &wlr_event);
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
	tablet_forward_axis(tablet_forward_server, &wlr_event, dev->tablet_pad.data);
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
	tablet_forward_proximity(tablet_forward_server, &wlr_event, dev->tablet_pad.data);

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
	tablet_forward_tip(tablet_forward_server, &wlr_event);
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
	tablet_forward_button(tablet_forward_server, &wlr_event);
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
	case WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ:
		return 2;
	case WLR_COLOR_TRANSFER_FUNCTION_SRGB:
	case WLR_COLOR_TRANSFER_FUNCTION_EXT_LINEAR:
	case WLR_COLOR_TRANSFER_FUNCTION_GAMMA22:
	case WLR_COLOR_TRANSFER_FUNCTION_BT1886:
	default:
		// CTA-861 EOTF 0 = traditional SDR gamma. The transfer
		// function is client-supplied via the CM protocol, so
		// never abort on it.
		return 0;
	}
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
	case WLR_COLOR_NAMED_PRIMARIES_BT2020:
		return 9; // BT2020_RGB
	case 0:
	default:
		// sRGB and any client-supplied unknown value: DEFAULT.
		// Never abort on a CM-protocol enum.
		return 0;
	}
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

/* PNP manufacturer table (packed: sorted id hashes + name blob), generated from /usr/share/hwdata/pnp.ids. */
static const uint16_t wyo_pnp_ids[] = {
1057,1061,1069,1070,1076,1089,1091,1092,1093,1103,1107,1108,1110,1121,1122,1123,1124,1125,1127,1128,
1129,1131,1132,1133,1135,1136,1138,1139,1140,1141,1142,1153,1154,1155,1156,1157,1159,1160,1161,1163,
1164,1165,1166,1168,1170,1171,1172,1174,1176,1178,1187,1188,1193,1194,1197,1198,1200,1204,1217,1251,
1257,1260,1261,1263,1268,1283,1297,1299,1315,1317,1321,1323,1324,1325,1330,1331,1335,1336,1345,1378,
1381,1385,1388,1389,1392,1394,1401,1409,1411,1412,1413,1415,1416,1417,1418,1419,1420,1421,1422,1423,
1424,1426,1427,1428,1430,1432,1441,1442,1443,1444,1449,1452,1454,1455,1456,1458,1459,1460,1464,1473,
1475,1476,1481,1483,1484,1487,1488,1490,1491,1492,1494,1495,1496,1505,1509,1516,1524,1539,1540,1541,
1543,1545,1548,1549,1550,1552,1554,1555,1556,1558,1560,1603,1604,1605,1607,1609,1611,1612,1613,1615,
1618,1619,1620,1635,1636,1637,1640,1641,1643,1644,1645,1646,1648,1652,1653,1656,1657,1665,1667,1668,
1669,1672,1673,1674,1675,1676,1677,1678,1679,1680,1684,1685,1686,1688,1700,1703,1705,1711,1714,1715,
1716,1718,1729,1731,1732,1733,1735,1737,1738,1740,1741,1742,1743,1746,1747,1748,1750,1752,1763,1772,
1779,1794,1795,1797,1801,1804,1807,1808,1812,1816,1817,1828,1842,1864,1869,1876,2083,2094,2114,2120,
2124,2134,2136,2147,2148,2153,2155,2157,2161,2163,2191,2194,2195,2211,2217,2219,2220,2223,2245,2260,
2274,2292,2330,2337,2339,2343,2345,2348,2351,2356,2436,2441,2446,2448,2468,2473,2476,2483,2501,2507,
2511,2515,2530,2533,2537,2547,2564,2579,2581,2625,2627,2631,2633,2636,2637,2639,2661,2663,2668,2670,
2676,2691,2693,2694,2697,2703,2726,2727,2730,2732,2738,2739,2740,2795,2821,2852,3105,3107,3111,3113,
3116,3117,3118,3122,3123,3124,3126,3145,3154,3156,3160,3171,3177,3178,3180,3184,3203,3204,3205,3207,
3209,3211,3214,3216,3219,3220,3222,3233,3235,3236,3238,3241,3245,3246,3248,3250,3252,3271,3282,3297,
3315,3316,3329,3332,3333,3335,3337,3340,3341,3343,3344,3346,3347,3348,3353,3363,3364,3365,3369,3372,
3374,3376,3378,3379,3380,3427,3434,3457,3460,3461,3463,3465,3469,3471,3474,3476,3478,3480,3491,3492,
3495,3497,3499,3501,3502,3503,3506,3507,3512,3522,3523,3524,3525,3529,3534,3540,3554,3556,3561,3564,
3565,3566,3567,3570,3571,3572,3575,3576,3587,3588,3593,3596,3597,3600,3601,3604,3608,3649,3651,3652,
3653,3656,3657,3660,3661,3662,3663,3665,3667,3670,3671,3672,3682,3683,3684,3685,3689,3692,3693,3695,
3699,3700,3703,3713,3715,3717,3724,3725,3726,3728,3730,3731,3736,3746,3755,3777,3785,3792,3795,3811,
3826,3860,3874,3875,3876,3884,3888,3892,3894,3895,3896,3907,3909,4131,4133,4137,4139,4140,4142,4147,
4148,4149,4150,4151,4152,4164,4169,4171,4172,4174,4193,4195,4196,4197,4201,4204,4205,4207,4210,4211,
4212,4214,4225,4228,4229,4233,4243,4244,4246,4259,4262,4265,4268,4269,4270,4280,4297,4299,4308,4321,
4323,4329,4331,4336,4339,4340,4356,4368,4369,4372,4385,4391,4393,4397,4398,4403,4404,4421,4432,4473,
4482,4483,4484,4487,4491,4492,4493,4495,4500,4514,4515,4519,4525,4526,4527,4528,4531,4532,4534,4545,
4551,4553,4564,4566,4588,4589,4590,4596,4609,4611,4616,4617,4620,4621,4622,4627,4628,4632,4642,4674,
4675,4676,4681,4691,4705,4708,4711,4713,4714,4717,4720,4737,4739,4741,4745,4747,4748,4749,4750,4751,
4756,4760,4769,4782,4804,4812,4819,4820,4837,4867,4868,4876,4878,4880,4883,4899,4909,4910,4920,5155,
5159,5171,5192,5203,5204,5217,5219,5224,5225,5227,5228,5229,5231,5232,5235,5236,5251,5255,5257,5261,
5268,5285,5288,5289,5296,5299,5345,5348,5356,5358,5359,5386,5390,5411,5422,5473,5475,5491,5505,5507,
5508,5509,5511,5513,5516,5517,5519,5523,5524,5525,5528,5538,5539,5540,5541,5543,5545,5547,5551,5554,
5557,5571,5572,5573,5577,5587,5588,5614,5635,5640,5641,5646,5651,5680,5688,5703,5705,5710,5712,5715,
5716,5729,5730,5731,5732,5735,5737,5739,5740,5742,5747,5748,5753,5763,5764,5767,5768,5769,5771,5772,
5779,5780,5812,5829,5833,5840,5848,5889,5891,5897,5902,5904,5906,5908,5912,5913,5925,5926,5957,5968,
6190,6194,6217,6242,6247,6259,6275,6276,6281,6292,6296,6307,6316,6318,6322,6339,6345,6372,6380,6412,
6435,6444,6446,6450,6451,6452,6467,6483,6484,6533,6537,6553,6561,6563,6569,6572,6586,6595,6601,6625,
6635,6643,6646,6648,6659,6661,6675,6680,6723,6724,6725,6729,6735,6739,6755,6761,6772,6787,6789,6791,
6793,6796,6798,6802,6803,6807,6826,6828,6830,6835,6851,6872,6881,6898,6936,6979,6985,7203,7207,7212,
7221,7252,7267,7273,7283,7299,7305,7315,7316,7331,7332,7334,7336,7341,7342,7343,7346,7347,7348,7373,
7374,7404,7412,7459,7469,7472,7475,7502,7556,7557,7565,7571,7595,7596,7597,7598,7608,7620,7630,7642,
7653,7698,7745,7749,7752,7757,7766,7769,7778,7779,7789,7790,7796,7801,7811,7817,7819,7821,7827,7828,
7844,7856,7866,7875,7884,7891,7913,7915,7929,7948,8005,8229,8233,8236,8238,8242,8249,8289,8293,8300,
8301,8304,8311,8323,8329,8342,8355,8364,8370,8372,8451,8457,8468,8482,8483,8489,8491,8492,8497,8499,
8500,8521,8545,8547,8551,8583,8611,8619,8632,8653,8659,8674,8677,8684,8686,8705,8707,8708,8709,8713,
8715,8718,8721,8722,8771,8773,8777,8780,8787,8788,8803,8804,8813,8814,8816,8820,8835,8841,8843,8844,
8850,8856,8866,8875,8877,8914,8929,8931,8932,8944,8950,8973,8995,8996,9004,9007,9008,9010,9012,9014,
9252,9254,9257,9268,9283,9289,9293,9296,9298,9313,9315,9316,9317,9321,9325,9326,9327,9328,9330,9331,
9334,9336,9347,9349,9355,9358,9359,9360,9363,9364,9368,9379,9381,9385,9427,9428,9432,9434,9443,9453,
9477,9507,9513,9518,9524,9573,9587,9603,9619,9633,9634,9635,9636,9637,9638,9639,9641,9645,9646,9648,
9652,9656,9665,9667,9668,9669,9670,9671,9673,9675,9676,9677,9678,9679,9680,9683,9684,9685,9686,9688,
9690,9697,9699,9700,9709,9710,9715,9716,9731,9732,9737,9741,9742,9744,9745,9746,9747,9748,9751,9769,
9780,9796,9825,9827,9831,9833,9836,9837,9840,9842,9843,9844,9849,9857,9859,9860,9861,9865,9867,9868,
9869,9870,9872,9874,9875,9876,9880,9891,9929,9933,9935,9938,9939,9970,9976,9988,9998,10275,10277,10291,
10292,10298,10341,10377,10380,10413,10414,10420,10456,10468,10531,10595,10635,10676,10755,10775,10789,10852,10857,10859,
10899,10905,10923,10928,10947,10980,10988,10995,11001,11314,11337,11340,11364,11372,11397,11403,11405,11411,11412,11427,
11437,11443,11445,11449,11459,11461,11480,11497,11500,11502,11567,11571,11668,11683,11685,11692,11698,11715,11736,11746,
11748,11749,11756,11757,11760,11765,11767,11779,11796,11852,11853,11865,11875,11879,11884,11896,11907,11908,11909,11911,
11913,11915,11918,11923,11954,11969,11992,12004,12067,12069,12075,12078,12105,12110,12322,12323,12326,12327,12334,12339,
12342,12355,12367,12387,12388,12389,12393,12397,12398,12400,12403,12404,12430,12436,12451,12452,12455,12462,12463,12472,
12515,12516,12521,12531,12536,12545,12547,12549,12564,12590,12592,12595,12596,12632,12653,12684,12692,12711,12713,12720,
12723,12724,12739,12740,12747,12754,12756,12758,12760,12771,12773,12775,12780,12805,12809,12812,12899,12900,12905,12906,
12908,12912,12921,12931,12937,12939,12942,12947,12950,12951,12963,12973,12984,13001,13027,13042,13047,13059,13070,13075,
13144,13347,13348,13349,13351,13353,13356,13358,13363,13364,13368,13369,13370,13379,13380,13389,13398,13409,13411,13412,
13413,13415,13417,13418,13420,13421,13422,13423,13424,13425,13426,13427,13428,13432,13441,13443,13444,13446,13447,13449,
13451,13455,13458,13459,13460,13462,13464,13465,13475,13476,13477,13479,13481,13482,13483,13484,13486,13488,13489,13492,
13493,13496,13511,13513,13522,13537,13539,13541,13548,13556,13585,13603,13604,13609,13612,13613,13614,13616,13618,13619,
13620,13622,13641,13651,13667,13683,13684,13686,13699,13700,13703,13705,13708,13709,13710,13712,13715,13716,13720,13729,
13732,13734,13737,13741,13742,13747,13748,13763,13769,13772,13776,13779,13795,13796,13803,13805,13811,13812,13827,13833,
13834,13836,13838,13843,13846,13848,13872,13889,13891,13892,13895,13899,13900,13903,13908,13921,13923,13924,13926,13927,
13928,13929,13931,13932,13933,13936,13938,13940,13941,13942,13944,13945,13953,13954,13955,13956,13957,13960,13961,13962,
13963,13964,13965,13966,13970,13971,13972,13973,13976,13988,13995,14020,14025,14029,14030,14034,14035,14040,14057,14066,
14073,14084,14089,14092,14093,14096,14100,14102,14113,14130,14136,14371,14372,14374,14379,14380,14388,14390,14392,14412,
14419,14420,14433,14435,14437,14441,14444,14448,14450,14451,14452,14454,14467,14470,14473,14475,14476,14483,14499,14511,
14515,14516,14517,14520,14531,14547,14563,14579,14595,14612,14627,14643,14644,14648,14723,14757,14768,14771,14774,14776,
14787,14820,14821,14825,14827,14834,14836,14849,14857,14921,14924,14932,14934,14945,14947,14953,14960,14963,14964,14979,
14985,14987,14988,14990,14994,14995,14996,14999,15000,15015,15017,15043,15044,15049,15052,15055,15058,15060,15075,15084,
15088,15091,15107,15109,15111,15120,15121,15122,15123,15124,15139,15403,15411,15443,15460,15470,15475,15501,15506,15523,
15529,15561,15639,15651,15661,15662,15721,15747,15748,15753,15764,15766,15769,15779,15783,15790,15794,15813,15819,15820,
15827,15831,15832,15859,15875,15881,15888,15892,15894,15913,15943,15945,15950,15969,15972,15977,15984,15986,16002,16009,
16011,16013,16020,16043,16082,16108,16149,16175,16195,16196,16207,16419,16420,16421,16427,16429,16430,16434,16457,16460,
16462,16470,16481,16482,16483,16487,16489,16491,16492,16493,16495,16496,16499,16500,16503,16504,16525,16526,16530,16531,
16532,16534,16547,16551,16553,16556,16558,16560,16562,16564,16596,16617,16621,16624,16627,16643,16645,16649,16652,16655,
16659,16665,16675,16677,16685,16687,16690,16691,16696,16705,16708,16724,16737,16771,16774,16781,16788,16790,16792,16793,
16803,16804,16813,16819,16820,16824,16839,16844,16848,16850,16851,16852,16856,16876,16878,16882,16883,16884,16899,16900,
16905,16909,16912,16914,16920,16937,16961,16963,16964,16966,16967,16969,16973,16975,16976,16979,16980,16984,16993,16995,
16996,16997,17001,17004,17005,17012,17017,17025,17027,17031,17032,17033,17036,17043,17047,17048,17068,17091,17095,17097,
17101,17102,17104,17106,17155,17157,17164,17165,17166,17167,17507,17512,17513,17515,17516,17520,17545,17548,17549,17555,
17606,17609,17795,17969,18019,18025,18052,18056,18057,18061,18066,18081,18085,18133,18467,18468,18473,18478,18482,18483,
18484,18489,18533,18536,18537,18542,18543,18569,18572,18573,18574,18579,18593,18595,18596,18598,18600,18604,18605,18606,
18611,18612,18614,18616,18633,18648,18658,18668,18692,18701,18708,18723,18729,18735,18740,18742,18753,18771,18787,18820,
18830,18851,18864,18867,18868,18882,18892,18914,18920,18923,18928,18931,18953,18956,18964,19017,19023,19043,19048,19049,
19054,19057,19058,19059,19062,19064,19075,19081,19083,19084,19091,19118,19120,19139,19145,19148,19171,19220,19282,19283,
19489,19493,19495,19497,19499,19501,19502,19507,19508,19523,19524,19529,19539,19540,19553,19554,19555,19556,19557,19559,
19560,19561,19564,19565,19566,19567,19568,19570,19571,19572,19576,19585,19587,19588,19589,19590,19592,19593,19595,19602,
19603,19604,19608,19617,19618,19619,19621,19623,19625,19628,19629,19630,19631,19632,19634,19635,19636,19660,19661,19668,
19683,19684,19685,19689,19692,19693,19694,19695,19700,19703,19704,19706,19715,19719,19721,19728,19730,19732,19733,19745,
19746,19747,19748,19749,19751,19753,19756,19757,19758,19762,19763,19764,19765,19768,19781,19812,19815,19817,19821,19828,
19831,19833,19841,19842,19843,19846,19848,19849,19851,19853,19858,19859,19860,19864,19873,19874,19875,19877,19881,19883,
19884,19885,19886,19887,19888,19890,19891,19892,19907,19913,19915,19918,19919,19920,19923,19924,19926,19927,19928,19929,
19939,19945,19948,19950,19954,19956,19961,19971,19973,19976,19977,19979,19980,19982,19983,19986,19987,19988,19989,19992,
20020,20035,20036,20038,20039,20051,20052,20067,20068,20069,20071,20073,20074,20076,20080,20083,20084,20097,20098,20099,
20100,20101,20102,20103,20104,20105,20107,20108,20109,20110,20111,20112,20113,20114,20115,20116,20117,20118,20119,20120,
20121,20130,20141,20142,20144,20146,20161,20163,20164,20169,20178,20179,20180,20195,20201,20204,20207,20211,20212,20226,
20228,20231,20233,20236,20244,20259,20261,20267,20268,20269,20270,20272,20275,20276,20278,20280,20301,20513,20514,20519,
20521,20525,20531,20532,20534,20536,20546,20547,20563,20579,20580,20581,20582,20584,20585,20586,20588,20589,20590,20591,
20594,20595,20596,20600,20611,20612,20615,20621,20624,20627,20628,20630,20633,20641,20643,20651,20652,20654,20658,20660,
20662,20666,20707,20713,20717,20723,20726,20727,20750,20771,20780,20784,20790,20792,20835,20839,20846,20847,20851,20865,
20868,20869,20870,20873,20875,20876,20878,20883,20884,20886,20888,20889,20897,20899,20901,20905,20909,20911,20914,20915,
20916,20918,20920,20931,20938,20941,20953,20965,20967,20972,20973,20974,20976,20979,20981,20995,20996,20997,21002,21003,
21010,21011,21012,21014,21018,21057,21058,21059,21060,21061,21065,21068,21069,21070,21072,21075,21076,21077,21078,21080,
21090,21091,21092,21093,21094,21095,21096,21097,21100,21104,21108,21110,21111,21113,21121,21122,21123,21125,21129,21131,
21132,21136,21138,21139,21144,21145,21153,21172,21188,21193,21196,21197,21199,21202,21203,21206,21217,21221,21224,21225,
21227,21240,21260,21262,21268,21294,21555,21577,21580,21589,21646,21667,21671,21673,21684,21703,21711,21746,21762,21795,
21842,21908,21923,21927,21933,21940,21953,21954,21955,21956,21957,21958,21961,21965,21967,21968,21971,21972,21977,22032,
22035,22084,22113,22116,22117,22121,22130,22147,22148,22243,22564,22569,22572,22578,22580,22582,22610,22612,22627,22629,
22633,22634,22637,22648,22657,22659,22669,22671,22675,22676,22691,22699,22707,22729,22793,22817,22818,22819,22820,22827,
22829,22830,22831,22834,22835,22836,22842,22914,22915,22923,22925,22932,22934,22953,22956,22967,22979,23000,23010,23049,
23058,23064,23072,23107,23111,23117,23123,23124,23139,23140,23145,23150,23152,23154,23170,23171,23175,23177,23179,23180,
23181,23182,23187,23190,23192,23220,23241,23266,23587,23596,23598,23606,23630,23635,23657,23667,23683,23685,23714,23715,
23724,23737,23817,23849,23852,23854,23856,23912,23940,23942,23977,23980,23983,23988,24009,24022,24024,24065,24073,24131,
24163,24176,24180,24195,24201,24203,24211,24269,24278,24304,24310,24340,24370,24371,24372,24611,24612,24717,24754,24755,
24775,24783,24878,24879,24882,24884,24984,25001,25005,25044,25059,25141,25155,25167,25198,25204,25209,25220,25221,25228,
25230,25379,25381,25764,25873,25879,26024,26103,26670,26680,26682,26706,26712,26740,26771,26798,26868,26915,27043,27060,
27066,27081,27096,27127,27214,27237,27267,27269,27273,27277,27284,27365,27428,27440,27444,27448,27482,
};
static const uint16_t wyo_pnp_offsets[] = {
0,13,37,52,74,97,111,130,152,165,184,204,234,263,281,292,322,331,357,376,
404,429,436,454,490,511,526,544,567,595,605,619,634,645,661,693,708,727,749,765,
798,826,848,882,894,920,939,945,972,981,1002,1032,1066,1089,1115,1127,1136,1167,1199,1208,
1270,1290,1298,1322,1337,1358,1378,1391,1448,1485,1513,1540,1579,1595,1608,1637,1661,1678,1692,1716,
1727,1750,1767,1776,1813,1833,1859,1886,1898,1916,1925,1935,1963,1974,1984,1998,2011,2046,2058,2077,
2091,2113,2128,2145,2151,2165,2181,2218,2245,2268,2286,2310,2358,2370,2426,2434,2462,2476,2503,2511,
2519,2525,2536,2547,2575,2603,2622,2648,2656,2684,2715,2750,2765,2781,2792,2826,2841,2849,2875,2886,
2908,2928,2952,2963,2983,2999,3018,3033,3047,3080,3089,3104,3130,3140,3152,3179,3199,3213,3232,3238,
3262,3280,3292,3322,3354,3389,3407,3431,3445,3453,3479,3491,3507,3532,3549,3569,3582,3617,3661,3683,
3701,3714,3740,3758,3779,3800,3821,3829,3861,3880,3902,3907,3936,3955,3975,3988,4006,4028,4041,4062,
4083,4104,4117,4137,4160,4189,4225,4245,4269,4296,4319,4328,4357,4377,4399,4421,4449,4508,4527,4549,
4586,4599,4632,4651,4669,4688,4693,4709,4726,4750,4777,4807,4822,4834,4905,4934,4953,4982,4989,5009,
5014,5034,5056,5078,5105,5116,5145,5187,5196,5225,5248,5260,5286,5308,5328,5354,5375,5410,5425,5454,
5476,5495,5509,5524,5550,5576,5592,5618,5647,5688,5703,5734,5742,5763,5778,5796,5831,5842,5853,5861,
5882,5897,5923,5937,5941,5982,5986,6008,6020,6031,6047,6052,6080,6098,6110,6122,6146,6163,6181,6211,
6227,6256,6271,6292,6304,6316,6327,6353,6366,6379,6384,6415,6422,6449,6463,6481,6502,6530,6549,6557,
6568,6573,6589,6609,6630,6653,6688,6709,6728,6743,6757,6793,6813,6819,6835,6844,6863,6889,6913,6922,
6951,6975,6995,7026,7034,7062,7078,7101,7134,7166,7198,7219,7246,7267,7294,7300,7308,7324,7333,7349,
7377,7389,7401,7420,7447,7456,7492,7505,7518,7540,7571,7583,7637,7653,7681,7693,7724,7791,7820,7843,
7876,7888,7900,7917,7935,7951,7984,8008,8028,8042,8055,8065,8082,8104,8120,8139,8174,8188,8198,8206,
8234,8259,8279,8290,8303,8330,8360,8391,8407,8428,8454,8476,8503,8512,8530,8540,8565,8591,8607,8618,
8641,8661,8680,8692,8706,8725,8745,8765,8772,8784,8793,8818,8841,8867,8886,8910,8916,8940,8967,8979,
9002,9020,9048,9058,9073,9093,9113,9152,9171,9199,9211,9227,9245,9257,9279,9298,9330,9351,9373,9397,
9432,9449,9458,9505,9519,9561,9588,9612,9634,9653,9685,9706,9731,9754,9772,9787,9798,9819,9848,9871,
9901,9917,9934,9946,9965,9986,9996,10030,10045,10054,10064,10082,10127,10141,10171,10206,10220,10231,10254,10273,
10282,10292,10306,10332,10353,10367,10380,10394,10407,10433,10449,10484,10510,10523,10535,10548,10569,10587,10619,10630,
10659,10679,10706,10735,10754,10784,10800,10812,10838,10869,10899,10908,10926,10936,10959,10983,10997,11001,11014,11053,
11071,11096,11115,11133,11162,11175,11201,11223,11232,11240,11259,11266,11281,11303,11323,11344,11356,11386,11422,11443,
11455,11479,11510,11516,11535,11554,11563,11575,11614,11649,11669,11699,11713,11743,11769,11783,11831,11852,11899,11907,
11929,11958,11986,12021,12027,12057,12078,12090,12120,12136,12158,12180,12190,12217,12236,12272,12299,12303,12314,12327,
12339,12354,12378,12392,12419,12439,12461,12483,12503,12534,12560,12582,12591,12612,12641,12670,12697,12707,12724,12745,
12766,12797,12814,12846,12862,12885,12895,12916,12927,12958,12985,13010,13027,13062,13086,13093,13103,13127,13154,13181,
13201,13221,13251,13274,13315,13343,13361,13389,13410,13431,13477,13495,13519,13543,13562,13602,13623,13645,13668,13693,
13698,13733,13761,13779,13822,13836,13855,13874,13905,13922,13936,13953,13968,13978,14007,14025,14037,14059,14073,14082,
14105,14124,14143,14176,14195,14212,14230,14251,14261,14280,14305,14316,14343,14362,14384,14415,14435,14450,14469,14491,
14522,14541,14564,14588,14608,14627,14647,14680,14706,14712,14733,14759,14771,14776,14800,14820,14832,14866,14881,14895,
14917,14948,14973,14981,15013,15035,15060,15083,15088,15111,15121,15140,15169,15183,15214,15248,15271,15289,15306,15321,
15346,15377,15388,15418,15449,15462,15499,15506,15514,15530,15548,15589,15613,15627,15664,15676,15689,15701,15717,15734,
15751,15772,15791,15813,15843,15876,15901,15915,15944,15965,16000,16013,16039,16058,16075,16090,16111,16132,16154,16179,
16184,16217,16237,16255,16275,16293,16329,16352,16366,16381,16397,16419,16444,16463,16489,16504,16527,16542,16552,16577,
16599,16623,16636,16645,16676,16697,16721,16740,16755,16771,16794,16814,16836,16854,16887,16916,16933,16948,16972,17002,
17019,17048,17068,17094,17105,17133,17169,17181,17212,17230,17261,17287,17303,17320,17341,17352,17379,17412,17430,17456,
17477,17493,17524,17545,17563,17585,17601,17620,17624,17652,17671,17699,17725,17745,17754,17770,17780,17796,17818,17847,
17866,17877,17889,17903,17929,17954,17971,17998,18022,18050,18065,18079,18095,18122,18150,18167,18183,18191,18210,18225,
18235,18258,18270,18288,18316,18327,18348,18364,18384,18405,18435,18450,18477,18502,18527,18548,18558,18577,18603,18635,
18670,18695,18708,18736,18752,18781,18790,18805,18827,18840,18865,18879,18898,18921,18932,18960,18979,19012,19016,19054,
19070,19086,19116,19145,19177,19192,19209,19236,19269,19292,19316,19339,19375,19392,19411,19452,19489,19505,19524,19566,
19596,19616,19638,19659,19680,19694,19722,19755,19785,19801,19824,19847,19867,19887,19908,19919,19940,19960,19976,20003,
20018,20043,20051,20071,20095,20104,20140,20154,20167,20188,20197,20226,20248,20270,20287,20309,20338,20350,20374,20402,
20419,20472,20501,20532,20557,20578,20595,20613,20632,20654,20670,20700,20712,20734,20761,20804,20818,20829,20846,20878,
20898,20916,20963,20992,21009,21037,21051,21062,21083,21092,21100,21123,21131,21143,21169,21181,21192,21203,21246,21252,
21279,21298,21307,21345,21360,21376,21395,21420,21455,21491,21524,21535,21569,21573,21595,21616,21627,21652,21663,21681,
21693,21712,21751,21779,21795,21831,21858,21875,21899,21920,21929,21940,21953,21974,21983,22019,22039,22070,22092,22114,
22121,22150,22178,22199,22212,22216,22251,22268,22290,22309,22326,22354,22368,22391,22407,22430,22440,22463,22479,22492,
22548,22557,22584,22640,22660,22667,22687,22706,22718,22734,22767,22845,22887,22912,22939,22959,22978,23028,23061,23077,
23105,23125,23132,23152,23171,23194,23214,23232,23253,23281,23297,23305,23329,23373,23401,23414,23446,23474,23488,23513,
23523,23532,23546,23584,23609,23616,23629,23663,23668,23683,23704,23755,23780,23803,23822,23841,23858,23908,23918,23963,
23990,24008,24029,24043,24062,24096,24126,24135,24166,24184,24203,24247,24271,24300,24328,24351,24378,24397,24414,24436,
24461,24476,24502,24538,24554,24558,24583,24607,24623,24651,24657,24670,24689,24714,24726,24730,24742,24771,24779,24807,
24838,24868,24885,24905,24918,24927,24942,24963,24982,25005,25029,25042,25062,25073,25093,25121,25146,25184,25203,25224,
25243,25265,25283,25320,25333,25351,25368,25386,25407,25428,25450,25464,25473,25501,25563,25583,25607,25633,25663,25670,
25689,25710,25733,25749,25787,25805,25815,25823,25843,25863,25884,25916,25936,25966,25987,26000,26006,26016,26031,26050,
26066,26088,26111,26120,26124,26171,26196,26222,26237,26245,26275,26305,26325,26348,26377,26397,26425,26439,26460,26493,
26505,26515,26526,26539,26562,26582,26597,26648,26681,26713,26737,26752,26771,26798,26820,26847,26866,26895,26915,26933,
26953,26980,26993,27022,27048,27062,27082,27104,27111,27132,27148,27164,27188,27213,27231,27249,27260,27284,27305,27331,
27353,27371,27395,27411,27422,27441,27473,27486,27500,27537,27552,27572,27586,27607,27639,27658,27687,27704,27725,27732,
27746,27768,27791,27809,27825,27840,27858,27877,27882,27892,27919,27947,27967,27978,27982,27995,28016,28028,28057,28074,
28093,28117,28141,28161,28184,28215,28228,28251,28273,28291,28307,28329,28352,28361,28391,28402,28421,28427,28437,28452,
28469,28490,28500,28510,28536,28552,28572,28588,28602,28631,28657,28699,28715,28742,28762,28784,28816,28851,28867,28881,
28901,28932,28951,28975,28990,29006,29037,29065,29089,29108,29131,29141,29166,29180,29190,29214,29252,29276,29289,29309,
29342,29373,29398,29418,29430,29445,29464,29478,29497,29505,29528,29543,29568,29582,29609,29623,29634,29648,29672,29690,
29704,29731,29766,29775,29799,29811,29827,29841,29864,29880,29893,29902,29939,29966,29985,30012,30034,30052,30065,30076,
30102,30111,30144,30161,30179,30203,30231,30250,30275,30317,30342,30348,30369,30377,30388,30409,30430,30456,30497,30527,
30536,30546,30556,30569,30585,30610,30637,30657,30671,30680,30698,30718,30741,30756,30780,30802,30827,30841,30872,30893,
30916,30944,30962,30969,31004,31024,31043,31073,31097,31104,31130,31147,31162,31179,31191,31204,31222,31234,31240,31269,
31275,31288,31318,31331,31352,31370,31390,31410,31432,31441,31462,31475,31493,31509,31532,31560,31576,31594,31617,31634,
31658,31683,31722,31738,31754,31779,31790,31802,31842,31858,31885,31910,31950,31980,32012,32037,32061,32079,32090,32106,
32127,32133,32148,32212,32235,32254,32275,32291,32305,32334,32345,32378,32402,32426,32448,32474,32487,32507,32528,32579,
32588,32592,32625,32638,32655,32678,32697,32713,32722,32746,32773,32797,32832,32849,32864,32899,32923,32942,32968,32999,
33013,33036,33043,33067,33098,33135,33156,33192,33205,33219,33239,33247,33269,33276,33294,33305,33317,33332,33364,33388,
33413,33438,33452,33465,33474,33481,33504,33529,33551,33591,33613,33645,33658,33683,33705,33727,33733,33756,33766,33772,
33795,33818,33852,33867,33895,33916,33937,33973,33984,33999,34008,34020,34032,34052,34081,34086,34094,34112,34130,34148,
34160,34175,34193,34222,34228,34239,34258,34277,34286,34301,34320,34344,34377,34402,34429,34460,34477,34498,34517,34540,
34558,34566,34585,34598,34614,34630,34660,34679,34694,34709,34720,34745,34774,34812,34839,34865,34895,34913,34931,34944,
34969,34986,34999,35022,35033,35065,35095,35116,35125,35140,35164,35191,35207,35251,35262,35283,35294,35311,35325,35339,
35368,35407,35421,35446,35467,35487,35507,35541,35554,35585,35612,35629,35644,35678,35703,35729,35752,35792,35822,35859,
35882,35912,35934,35949,35987,35998,36029,36050,36067,36082,36091,36111,36138,36151,36171,36202,36229,36257,36275,36293,
36306,36335,36355,36379,36403,36432,36444,36454,36470,36480,36501,36511,36553,36580,36600,36628,36640,36665,36672,36701,
36707,36729,36755,36773,36780,36802,36811,36826,36834,36847,36887,36918,36939,36950,36958,36969,36984,37010,37030,37070,
37093,37111,37142,37171,37193,37200,37215,37235,37249,37275,37294,37319,37342,37353,37376,37406,37421,37437,37467,37491,
37525,37550,37563,37587,37608,37624,37643,37668,37679,37693,37703,37724,37738,37758,37776,37800,37813,37839,37854,37862,
37882,37898,37913,37921,37941,37950,37974,37989,38002,38028,38036,38056,38072,38091,38100,38129,38149,38179,38195,38209,
38220,38232,38252,38282,38303,38320,38338,38355,38378,38412,38443,38458,38469,38476,38482,38519,38538,38561,38595,38612,
38637,38652,38679,38704,38724,38743,38768,38781,38806,38829,38846,38860,38880,38899,38924,38935,38958,38977,38998,39028,
39034,39047,39069,39087,39130,39143,39164,39174,39198,39213,39236,39260,39276,39297,39310,39328,39349,39356,39369,39380,
39400,39426,39436,39489,39520,39535,39558,39577,39593,39623,39657,39674,39694,39719,39735,39750,39771,39792,39824,39846,
39863,39891,39905,39915,39924,39935,39960,39984,40013,40026,40063,40102,40126,40159,40186,40211,40225,40251,40278,40294,
40306,40325,40338,40357,40378,40393,40414,40435,40455,40472,40494,40509,40531,40553,40569,40610,40631,40663,40684,40699,
40711,40732,40743,40768,40791,40814,40838,40859,40889,40912,40936,40968,40976,40985,41006,41047,41067,41087,41101,41117,
41135,41163,41183,41211,41226,41260,41266,41305,41322,41342,41391,41412,41433,41453,41496,41537,41555,41573,41586,41597,
41608,41635,41655,41697,41705,41723,41743,41769,41776,41806,41834,41873,41882,41908,41931,41950,41967,41997,42017,42066,
42104,42113,42128,42153,42169,42194,42203,42224,42242,42262,42293,42327,42356,42382,42392,42419,42432,42466,42482,42504,
42520,42552,42573,42592,42611,42628,42642,42673,42703,42733,42758,42774,42791,42819,42848,42865,42878,42890,42905,42921,
42926,42945,42971,42997,43002,43023,43041,43057,43084,43101,43122,43140,43153,43183,43204,43222,43232,43245,43262,43285,
43311,43340,43368,43375,43408,43433,43449,43475,43500,43527,43550,43566,43585,43611,43649,43681,43688,43711,43751,43767,
43784,43801,43821,43844,43865,43885,43900,43913,43926,43955,43983,44002,44017,44039,44062,44084,44129,44150,44207,44220,
44232,44249,44268,44294,44322,44340,44369,44374,44389,44402,44419,44433,44438,44454,44469,44490,44505,44544,44551,44584,
44600,44623,44637,44650,44665,44707,44714,44733,44756,44783,44821,44835,44848,44863,44887,44897,44917,44939,44948,44969,
44978,45011,45033,45060,45076,45092,45111,45136,45161,45181,45200,45230,45250,45269,45294,45321,45338,45361,45378,45398,
45424,45453,45483,45518,45544,45553,45578,45597,45624,45638,45659,45663,45686,45704,45728,45739,45753,45791,45799,45824,
45844,45859,45876,45916,45936,45957,45975,46001,46018,46048,46065,46090,46100,46117,46131,46156,46165,46188,46202,46228,
46252,46261,46304,46322,46347,46359,46372,46390,46413,46432,46439,46458,46484,46513,46552,46574,46592,46614,46633,46658,
46683,46698,46722,46745,46772,46802,46816,46838,46865,46880,46896,46914,46920,46951,46965,46987,47019,47055,47088,47096,
47114,47135,47163,47175,47222,47240,47279,47298,47307,47331,47342,47358,47376,47406,47433,47447,47465,47486,47510,47536,
47553,47586,47613,47636,47659,47692,47715,47749,47767,47800,47810,47825,47836,47862,47875,47903,47936,47978,47988,48010,
48038,48048,48068,48117,48148,48167,48200,48224,48236,48248,48259,48276,48311,48322,48349,48373,48382,48404,48423,48458,
48469,48495,48511,48522,48540,48563,48589,48615,48634,48649,48664,48683,48714,48754,48780,48814,48826,48842,48860,48867,
48898,48925,48944,48975,48997,49018,49030,49041,49060,49079,49098,49117,49136,49159,49178,49197,49204,49223,49242,49250,
49255,49275,49297,49317,49342,49365,49407,49425,49457,49473,49496,49508,49525,49555,49580,49593,49600,49620,49638,49667,
49674,49687,49720,49742,49749,49769,49789,49795,49832,49855,49869,49892,49900,49942,49955,49981,49994,50008,50021,50046,
50064,50078,50094,50125,50147,50157,50169,50180,50198,50221,50247,50271,50293,50311,50332,50352,50365,50383,50403,50423,
50442,50451,50475,50488,50518,50534,50553,50569,50588,50610,50613,50625,50642,50662,50686,50710,50727,50756,50770,50789,
50814,50834,50850,50870,50889,50908,50924,50930,50941,50952,50964,50994,51004,51018,51040,51052,51088,51104,51137,51149,
51181,51187,51201,51224,51237,51270,51292,51307,51327,51355,51380,51415,51444,51469,51495,51508,51520,51549,51595,51639,
51663,51682,51715,51735,51756,51773,51793,51821,51846,51862,51905,51928,51954,51981,51997,52035,52055,52066,52075,52105,
52141,52160,52193,52212,52232,52243,52257,52270,52289,52299,52321,52351,52389,52400,52435,52446,52466,52471,52490,52499,
52516,52531,52553,52590,52603,52633,52643,52662,52689,52713,52730,52743,52781,52800,52829,52849,52860,52880,52906,52924,
52946,52961,52973,52991,53016,53034,53054,53083,53099,53120,53140,53154,53189,53202,53213,53229,53235,
};
static const char wyo_pnp_names[] =
"Avolites Ltd\0" "Anatek Electronics Inc.\0" "Aava Mobile Oy\0" "AAEON Technology Inc.\0"
"Ann Arbor Technologies\0" "ABBAHOME INC.\0" "AboCom System Inc.\0" "Allen Bradley Company\0"
"Alcatel Bell\0" "D-Link Systems Inc\0" "Abaco Systems, Inc.\0" "Anchor Bay Technologies, Inc.\0"
"Advanced Research Technology\0" "Ariel Corporation\0" "Aculab Ltd\0" "Accton Technology Corporation\0"
"AWETA BV\0" "Actek Engineering Pty Ltd\0" "A&R Cambridge Ltd.\0" "Archtek Telecom Corporation\0"
"Ancor Communications Inc\0" "Acksys\0" "Apricot Computers\0" "Acroloop Motion Control Systems Inc\0"
"Allion Computer Inc.\0" "Aspen Tech Inc\0" "Acer Technologies\0" "Altos Computer Systems\0"
"Applied Creative Technology\0" "Acculogic\0" "ActivCard S.A\0" "Addi-Data GmbH\0"
"Aldebbaron\0" "Acnhor Datacomm\0" "Advanced Peripheral Devices Inc\0" "Arithmos, Inc.\0"
"Airdrop Gaming LLC\0" "Aerodata Holdings Ltd\0" "ADI Systems Inc\0" "Adtek System Science Company Ltd\0"
"ASTRA Security Products Ltd\0" "Ad Lib MultiMedia Inc\0" "Analog & Digital Devices Tel. Inc\0" "Adaptec Inc\0"
"Nasa Ames Research Center\0" "Analog Devices Inc\0" "Adtek\0" "Advanced Micro Devices Inc\0"
"Adax Inc\0" "ADDER TECHNOLOGY LTD\0" "Antex Electronics Corporation\0" "Advanced Electronic Designs, Inc.\0"
"Actiontec Electric Inc\0" "Alpha Electronics Company\0" "ASEM S.p.A.\0" "Avencall\0"
"Aetas Peripheral International\0" "Aethra Telecomunicazioni S.r.l.\0" "Alfa Inc\0" "Beijing Aerospace Golden Card Electronic Engineering Co.,Ltd.\0"
"Artish Graphics Inc\0" "Argolis\0" "Advan Int'l Corporation\0" "AlgolTek, Inc.\0"
"Agilent Technologies\0" "Advantech Co., Ltd.\0" "Astro HQ LLC\0" "Beijing AnHeng SecoTech Information Technology Co., Ltd.\0"
"Arnos Insturments & Computer Systems\0" "Altmann Industrieelektronik\0" "Amptron International Inc.\0" "Dongguan Alllike Electronics Co., Ltd.\0"
"Altos India Ltd\0" "AIMS Lab Inc\0" "Advanced Integ. Research Inc\0" "Alien Internet Services\0"
"Aiwa Company Ltd\0" "ALTINEX, INC.\0" "AJA Video Systems, Inc.\0" "Akebia Ltd\0"
"AKAMI Electric Co.,Ltd\0" "AKIA Corporation\0" "AMiT Ltd\0" "Asahi Kasei Microsystems Company Ltd\0"
"Atom Komplex Prylad\0" "Anker Innovations Limited\0" "Askey Computer Corporation\0" "Alacron Inc\0"
"Altec Corporation\0" "In4S Inc\0" "Alenco BV\0" "Realtek Semiconductor Corp.\0"
"AL Systems\0" "Acer Labs\0" "Altec Lansing\0" "Acrolink Inc\0"
"Alliance Semiconductor Corporation\0" "Acutec Ltd.\0" "Alana Technologies\0" "Algolith Inc.\0"
"ALPS ALPINE CO., LTD.\0" "Advanced Logic\0" "Avance Logic Inc\0" "Altra\0"
"AlphaView LCD\0" "ALEXON Co.,Ltd.\0" "Asia Microelectronic Development Inc\0" "Ambient Technologies, Inc.\0"
"Attachmate Corporation\0" "Amdek Corporation\0" "American Megatrends Inc\0" "Anderson Multimedia Communications (HK) Limited\0"
"Amimon LTD.\0" "Amino Technologies PLC and Amino Communications Limited\0" "AMP Inc\0" "AmTRAN Technology Co., Ltd.\0"
"ARMSTEL, Inc.\0" "AMT International Industry\0" "AMX LLC\0" "Anakron\0"
"Ancot\0" "Adtran Inc\0" "Anigma Inc\0" "Anko Electronic Company Ltd\0"
"Analogix Semiconductor, Inc\0" "Anorad Corporation\0" "Andrew Network Production\0" "ANR Ltd\0"
"Ansel Communication Company\0" "Ace CAD Enterprise Company Ltd\0" "Beijing ANTVR Technology Co., Ltd.\0" "Analog Way SAS\0"
"Acer Netxus Inc\0" "AOpen Inc.\0" "Advanced Optics Electronics, Inc.\0" "America OnLine\0"
"Alcatel\0" "American Power Conversion\0" "AppliAdata\0" "ALPS ALPINE CO., LTD.\0"
"Horner Electric Inc\0" "A Plus Info Corporation\0" "Aplicom Oy\0" "Applied Memory Tech\0"
"Appian Tech Inc\0" "Apple Computer Inc\0" "Aprilia s.p.a.\0" "Autologic Inc\0"
"Audio Processing Technology  Ltd\0" "A+V Link\0" "AP Designs Ltd\0" "Alta Research Corporation\0"
"AREC Inc.\0" "ICET S.p.A.\0" "Argus Electronics Co., LTD\0" "Argosy Research Inc\0"
"Ark Logic Inc\0" "Arlotto Comnet Inc\0" "Arima\0" "Poso International B.V.\0"
"ARRIS Group, Inc.\0" "Arescom Inc\0" "Corion Industrial Corporation\0" "Ascom Strategic Technology Unit\0"
"USC Information Sciences Institute\0" "AseV Display Labs\0" "Ashton Bentley Concepts\0" "Ahead Systems\0"
"Ask A/S\0" "AccuScene Corporation Ltd\0" "ASEM S.p.A.\0" "Asante Tech Inc\0"
"ASP Microelectronics Ltd\0" "AST Research Inc\0" "Asuscom Network Inc\0" "AudioScience\0"
"Rockwell Collins / Airshow Systems\0" "Allied Telesyn International (Asia) Pte Ltd\0" "Ably-Tech Corporation\0" "Alpha Telecom Inc\0"
"Innovate Ltd\0" "Athena Informatica S.R.L.\0" "Allied Telesis KK\0" "ArchiTek Corporation\0"
"Allied Telesyn Int'l\0" "Arcus Technology Ltd\0" "ATM Ltd\0" "Athena Smartcard Solutions Ltd.\0"
"ASTRO DESIGN, INC.\0" "Alpha-Top Corporation\0" "AT&T\0" "Avocor Technologies USA, Inc\0"
"Office Depot, Inc.\0" "Athenix Corporation\0" "AudioControl\0" "August Home, Inc.\0"
"ALPS ALPINE CO., LTD.\0" "AU Optronics\0" "Aureal Semiconductor\0" "ASUSTek COMPUTER INC\0"
"Autotime Corporation\0" "Auvidea GmbH\0" "Avaya Communication\0" "Auravision Corporation\0"
"Avid Electronics Corporation\0" "Add Value Enterpises (Asia) Pte Ltd\0" "Avegant Corporation\0" "Nippon Avionics Co.,Ltd\0"
"Atelier Vision Corporation\0" "Avalue Technology Inc.\0" "AVM GmbH\0" "Advance Computer Corporation\0"
"Avocent Corporation\0" "AVer Information Inc.\0" "Avatron Software Inc.\0" "Avtek (Electronics) Pty Ltd\0"
"SBS Technologies (Canada), Inc. (was Avvida Systems, Inc.)\0" "A/Vaux Electronics\0" "Access Works Comm Inc\0" "Aironet Wireless Communications, Inc\0"
"Wave Systems\0" "Adrienne Electronics Corporation\0" "AXIOMTEK CO., LTD.\0" "Axell Corporation\0"
"American Magnetics\0" "Axel\0" "Axonic Labs LLC\0" "American Express\0"
"Axtend Technologies Inc\0" "Axxon Computer Corporation\0" "AXYZ Automation Services, Inc\0" "Aydin Displays\0"
"Airlib, Inc\0" "Shenzhen three Connaught Information Technology Co., Ltd. (3nod Group)\0" "AZ Middelheim - Radiotherapy\0" "Aztech Systems Ltd\0"
"Biometric Access Corporation\0" "Banyan\0" "an-najah university\0" "B&Bh\0"
"Brain Boxes Limited\0" "BlueBox Video Limited\0" "Black Box Corporation\0" "Beaver Computer Corporaton\0"
"Barco GmbH\0" "Broadata Communications Inc.\0" "Beck GmbH & Co. Elektronik Bauelemente KG\0" "Broadcom\0"
"Deutsche Telekom Berkom GmbH\0" "Booria CAD/CAM systems\0" "Brahler ICS\0" "Blonder Tongue Labs, Inc.\0"
"Barco Display Systems\0" "Beckhoff Automation\0" "Beckworth Enterprises Inc\0" "Beko Elektronik A.S.\0"
"Beltronic Industrieelektronik GmbH\0" "Baug & Olufsen\0" "B.F. Engineering Corporation\0" "Barnfind Technologies\0"
"Barco Graphics N.V\0" "Budzetron Inc\0" "BitHeadz, Inc.\0" "Biamp Systems Corporation\0"
"Big Island Communications\0" "Bigscreen, Inc.\0" "Boeckeler Instruments Inc\0" "Billion Electric Company Ltd\0"
"BioLink Technologies International, Inc.\0" "Bit 3 Computer\0" "BILD INNOVATIVE TECHNOLOGY LLC\0" "Busicom\0"
"BioLink Technologies\0" "Bloomberg L.P.\0" "Blackmagic Design\0" "Benson Medical Instruments Company\0"
"BIOMED Lab\0" "BIOMEDISYS\0" "Bull AB\0" "Banksia Tech Pty Ltd\0"
"Bang & Olufsen\0" "Boulder Nonlinear Systems\0" "Rainy Orchard\0" "BOE\0"
"NINGBO BOIGLE DIGITAL TECHNOLOGY CO.,LTD\0" "BOS\0" "Micro Solutions, Inc.\0" "Barco, N.V.\0"
"Best Power\0" "Braemac Pty Ltd\0" "BARC\0" "Bridge Information Co., Ltd\0"
"Boca Research Inc\0" "Brainlab AG\0" "Braemar Inc\0" "BROTHER INDUSTRIES,LTD.\0"
"Bose Corporation\0" "Robert Bosch GmbH\0" "Biomedical Systems Laboratory\0" "BRIGHTSIGN, LLC\0"
"BodySound Technologies, Inc.\0" "Bit 3 Computer\0" "Brilliant Technology\0" "Bitfield Oy\0"
"BusTech Inc\0" "BioTao Ltd\0" "Yasuhiko Shirai Melco Inc\0" "B.U.G., Inc.\0"
"ATI Tech Inc\0" "Bull\0" "B&R Industrial Automation GmbH\0" "BusTek\0"
"21ST CENTURY ENTERTAINMENT\0" "Bitworks Inc.\0" "Buxco Electronics\0" "byd:sign corporation\0"
"Castles Automation Co., Ltd\0" "CA & F Elettronica\0" "CalComp\0" "Canon Inc.\0"
"Acon\0" "Cambridge Audio\0" "Canopus Company Ltd\0" "Cardinal Company Ltd\0"
"CASIO COMPUTER CO.,LTD\0" "Consultancy in Advanced Technology\0" "Cavium Networks, Inc\0" "ComputerBoards Inc\0"
"Cebra Tech A/S\0" "Cabletime Ltd\0" "Cybex Computer Products Corporation\0" "C-Cube Microsystems\0"
"Cache\0" "CONTEC CO.,LTD.\0" "CCL/ITRI\0" "Capetronic USA Inc\0"
"Core Dynamics Corporation\0" "Convergent Data Devices\0" "Colin.de\0" "Christie Digital Systems Inc\0"
"Concept Development Inc\0" "Cray Communications\0" "Codenoll Technical Corporation\0" "CalComp\0"
"Computer Diagnostic Systems\0" "IBM Corporation\0" "Convergent Design Inc.\0" "Consumer Electronics Association\0"
"Chicony Electronics Company Ltd\0" "Cambridge Electronic Design Ltd\0" "Cefar Digital Vision\0" "Crestron Electronics, Inc.\0"
"MEC Electronics GmbH\0" "Centurion Technologies P/L\0" "C-DAC\0" "Ceronix\0"
"TEC CORPORATION\0" "Atlantis\0" "Meta View, Inc.\0" "Chunghwa Picture Tubes, LTD\0"
"Chyron Corp\0" "congatec AG\0" "Chase Research PLC\0" "ChangHong Electric Co.,Ltd\0"
"Acer Inc\0" "Sichuan Changhong Electric CO, LTD.\0" "Chrontel Inc\0" "Chloride-R&D\0"
"CHIC TECHNOLOGY CORP.\0" "Sichuang Changhong Corporation\0" "CH Products\0" "christmann informationstechnik + medien GmbH & Co. KG\0"
"Agentur Chairos\0" "Chunghwa Picture Tubes,LTD.\0" "Cherry GmbH\0" "Comm. Intelligence Corporation\0"
"Indicates an identity defined by CTS/DID Standards other than EDID\0" "Convergent Engineering, Inc.\0" "Cromack Industries Inc\0" "Citicom Infotech Private Limited\0"
"Citron GmbH\0" "Ciprico Inc\0" "Cirrus Logic Inc\0" "Cisco Systems Inc\0"
"Citifax Limited\0" "The Concept Keyboard Company Ltd\0" "Carina System Co., Ltd.\0" "Clarion Company Ltd\0"
"COMMAT L.t.d.\0" "Classe Audio\0" "CoreLogic\0" "Cirrus Logic Inc\0"
"CrystaLake Multimedia\0" "Clone Computers\0" "Clover Electronics\0" "automated computer control systems\0"
"Clevo Company\0" "CardLogix\0" "CMC Ltd\0" "Colorado MicroDisplay, Inc.\0"
"Chenming Mold Ind. Corp.\0" "C-Media Electronics\0" "Comark LLC\0" "Comtime GmbH\0"
"Chimei Innolux Corporation\0" "Chi Mei Optoelectronics corp.\0" "Cambridge Research Systems Ltd\0" "CompuMaster Srl\0"
"Comex Electronics AB\0" "American Power Conversion\0" "Alvedon Computers Ltd\0" "Micro-Star Int'l Co., Ltd.\0"
"Cine-tal\0" "Connect Int'l A/S\0" "Canon Inc\0" "COINT Multimedia Systems\0"
"COBY Electronics Co., Ltd\0" "CODAN Pty. Ltd.\0" "Codec Inc.\0" "Rockwell Collins, Inc.\0"
"Comtrol Corporation\0" "Contec Company Ltd\0" "coolux GmbH\0" "Corollary Inc\0"
"CoStar Corporation\0" "Core Technology Inc\0" "Polycow Productions\0" "Comrex\0"
"Ciprico Inc\0" "CompuAdd\0" "Computer Peripherals Inc\0" "Compal Electronics Inc\0"
"Capella Microsystems Inc.\0" "Compound Photonics\0" "Compaq Computer Company\0" "cPATH\0"
"Powermatic Data Systems\0" "CRALTECH ELECTRONICA, S.L.\0" "CONRAC GmbH\0" "Cardinal Technical Inc\0"
"Creative Labs Inc\0" "Contemporary Research Corp.\0" "Crio Inc.\0" "Creative Logic\0"
"CORSAIR MEMORY Inc.\0" "Cornerstone Imaging\0" "Extraordinary Technologies PTY Limited\0" "Cirque Corporation\0"
"Crescendo Communication Inc\0" "Cerevo Inc.\0" "Cammegh Limited\0" "Cyrix Corporation\0"
"Transtex SA\0" "Crystal Semiconductor\0" "Cresta Systems Inc\0" "Concept Solutions & Engineering\0"
"Cabletron System Inc\0" "Cloudium Systems Ltd.\0" "Cosmic Engineering Inc.\0" "California Institute of Technology\0"
"CSS Laboratories\0" "CSTI Inc\0" "China Star Optoelectronics Technology Co., Ltd\0" "CoSystems Inc\0"
"CTC Communication Development Company Ltd\0" "Chunghwa Telecom Co., Ltd.\0" "Creative Technology Ltd\0" "Computerm Corporation\0"
"Computone Products\0" "Computer Technology Corporation\0" "Control4 Corporation\0" "Comtec Systems Co., Ltd.\0"
"Creatix Polymedia GmbH\0" "Cubix Corporation\0" "Calibre UK Ltd\0" "Covia Inc.\0"
"Colorado Video, Inc.\0" "Chromatec Video Products Ltd\0" "Clarity Visual Systems\0" "Curtiss-Wright Controls, Inc.\0"
"Connectware Inc\0" "Conexant Systems\0" "CyberVision\0" "Cylink Corporation\0"
"Cyclades Corporation\0" "Cyberlabs\0" "CYPRESS SEMICONDUCTOR CORPORATION\0" "Cytechinfo Inc\0"
"Cyviz AS\0" "Cyberware\0" "Cyrix Corporation\0" "Shenzhen ChuangZhiCheng Technology Co., Ltd.\0"
"Carl Zeiss AG\0" "Digital Acoustics Corporation\0" "Digatron Industrie Elektronik GmbH\0" "DAIS SET Ltd.\0"
"Daktronics\0" "Digital Audio Labs Inc\0" "Danelec Marine A/S\0" "DAVIS AS\0"
"Datel Inc\0" "Daou Tech Inc\0" "Davicom Semiconductor Inc\0" "DA2 Technologies Inc\0"
"Data Apex Ltd\0" "Diebold Inc.\0" "DigiBoard Inc\0" "Databook Inc\0"
"Doble Engineering Company\0" "DB Networks Inc\0" "Digital Communications Association\0" "Dale Computer Corporation\0"
"Datacast LLC\0" "dSPACE GmbH\0" "Concepts Inc\0" "Dynamic Controls Ltd\0"
"DCM Data Products\0" "Dialogue Technology Corporation\0" "Decros Ltd\0" "Diamond Computer Systems Inc\0"
"Dancall Telecom A/S\0" "Datatronics Technology Inc\0" "DA2 Technologies Corporation\0" "Danka Data Devices\0"
"Datasat Digital Entertainment\0" "Data Display AG\0" "Barco, N.V.\0" "Datadesk Technologies Inc\0"
"Delta Information Systems, Inc\0" "Digital Equipment Corporation\0" "DEIF A/S\0" "Deico Electronics\0"
"Dell Inc.\0" "DemoPad Software Ltd\0" "Densitron Computers Ltd\0" "idex displays\0"
"DFI\0" "SharkTec A/S\0" "DEI Holdings dba Definitive Technology\0" "Digiital Arts Inc\0"
"Data General Corporation\0" "DIGI International\0" "DugoTech Co., LTD\0" "Digicorp European sales S.A.\0"
"Diagsoft Inc\0" "Dearborn Group Technology\0" "Dension Audio Systems\0" "DH Print\0"
"Quadram\0" "Projectavision Inc\0" "Diadem\0" "Digicom S.p.A.\0"
"Dataq Instruments Inc\0" "dPict Imaging, Inc.\0" "Daintelecom Co., Ltd\0" "Diseda S.A.\0"
"Dragon Information Technology\0" "Capstone Visual Product Development\0" "Maygay Machines, Ltd\0" "Datakey Inc\0"
"Dolby Laboratories Inc.\0" "Diamond Lane Comm. Corporation\0" "Delem\0" "Digital-Logic GmbH\0"
"D-Link Systems Inc\0" "Dell Inc\0" "DLOGIC Ltd.\0" "Shenzhen Dlodlo Technologies Co., Ltd.\0"
"Digitelec Informatique Park Cadera\0" "Digicom Systems Inc\0" "Dune Microsystems Corporation\0" "Monoprice.Inc\0"
"Dimond Multimedia Systems Inc\0" "Dimension Engineering LLC\0" "Data Modul AG\0" "D&M Holdings Inc, Professional Business Company\0"
"DOME imaging systems\0" "Distributed Management Task Force, Inc. (DMTF)\0" "NDS Ltd\0" "DNA Enterprises, Inc.\0"
"Apache Micro Peripherals Inc\0" "Deterministic Networks Inc.\0" "Dr. Neuhous Telekommunikation GmbH\0" "DiCon\0"
"Dolman Technologies Group Inc\0" "Dome Imaging Systems\0" "DENON, Ltd.\0" "Dotronic Mikroelektronik GmbH\0"
"DigiTalk Pro AV\0" "Delta Electronics Inc\0" "Delphi Automotive LLP\0" "DocuPoint\0"
"Digital Projection Limited\0" "ADPM Synthesis sas\0" "Shanghai Lexiang Technology Limited\0" "Digital Processing Systems\0"
"DPT\0" "DpiX, Inc.\0" "Datacube Inc\0" "Dr. Bott KG\0"
"Data Ray Corp.\0" "DIGITAL REFLECTION INC.\0" "Data Race Inc\0" "DRS Defense Solutions, LLC\0"
"Display Solution AG\0" "DS Multimedia Pte Ltd\0" "Disguise Technologies\0" "Digitan Systems Inc\0"
"VR Technology Holdings Limited\0" "DSM Digital Services GmbH\0" "Domain Technology Inc\0" "DELTATEC\0"
"DTC Tech Corporation\0" "Dimension Technologies, Inc.\0" "Diversified Technology, Inc.\0" "Dynax Electronics (HK) Ltd\0"
"e-Net Inc\0" "Daten Tecnologia\0" "Datang  Telephone Co\0" "Deutsche Thomson OHG\0"
"Design & Test Technology, Inc.\0" "Data Translation\0" "Dosch & Amand GmbH & Company KG\0" "NCR Corporation\0"
"Dictaphone Corporation\0" "Devolo AG\0" "Digital Video System\0" "Data Video\0"
"Daewoo Electronics Company Ltd\0" "Digipronix Control Systems\0" "DECIMATOR DESIGN PTY LTD\0" "Dextera Labs Inc\0"
"Dixon Technologies (India) Limited\0" "Data Expert Corporation\0" "Signet\0" "Dycam Inc\0"
"Dymo-CoStar Corporation\0" "Askey Computer Corporation\0" "Dynax Electronics (HK) Ltd\0" "Emotiva Audio Corp.\0"
"ELTEC Elektronik AG\0" "Evans and Sutherland Computer\0" "Data Price Informatica\0" "EBS Euchner Büro- und Schulsysteme GmbH\0"
"HUALONG TECHNOLOGY CO., LTD\0" "Electro Cam Corp.\0" "ESSential Comm. Corporation\0" "EchoStar Corporation\0"
"Enciris Technologies\0" "Eugene Chukhlomin Sole Proprietorship, d.b.a.\0" "Excel Company Ltd\0" "E-Cmos Tech Corporation\0"
"Echo Speech Corporation\0" "Elecom Company Ltd\0" "Elitegroup Computer Systems Company Ltd\0" "Enciris Technologies\0"
"e.Digital Corporation\0" "Electronic-Design GmbH\0" "Edimax Tech. Company Ltd\0" "EDMI\0"
"Emerging Display Technologies Corp\0" "ET&T Technology Company Ltd\0" "EEH Datalink GmbH\0" "ELARABY COMPANY FOR ENGINEERING INDUSTRIES\0"
"E.E.P.D. GmbH\0" "EE Solutions, Inc.\0" "Elgato Systems LLC\0" "EIZO GmbH Display Technologies\0"
"Eagle Technology\0" "Egenera, Inc.\0" "Ergo Electronics\0" "Epson Research\0"
"Enhansoft\0" "Eicon Technology Corporation\0" "Elegant Invention\0" "MagTek Inc.\0"
"Eastman Kodak Company\0" "EKSEN YAZILIM\0" "ELAD srl\0" "Electro Scientific Ind\0"
"Express Luck, Inc.\0" "Elecom Company Ltd\0" "Elmeg GmbH Kommunikationstechnik\0" "Edsun Laboratories\0"
"Electrosonic Ltd\0" "Elmic Systems Inc\0" "Elo TouchSystems Inc\0" "ELSA GmbH\0"
"Element Labs, Inc.\0" "Express Industrial, Ltd.\0" "Elonex PLC\0" "Embedded computing inc ltd\0"
"eMicro Corporation\0" "Embrionix Design Inc.\0" "EMiNE TECHNOLOGY COMPANY, LTD.\0" "EMG Consultants Inc\0"
"Ex Machina Inc\0" "Emcore Corporation\0" "ELMO COMPANY, LIMITED\0" "ICC Intelligent Platforms GmbH\0"
"Emulex Corporation\0" "Eizo Nanao Corporation\0" "ENIDAN Technologies Ltd\0" "ENE Technology Inc.\0"
"Efficient Networks\0" "Ensoniq Corporation\0" "Enterprise Comm. & Computing Inc\0" "Eon Instrumentation, Inc.\0"
"Empac\0" "Epiphan Systems Inc.\0" "Envision Peripherals, Inc\0" "EPiCON Inc.\0"
"KEPS\0" "Equipe Electronics Ltd.\0" "Equinox Systems Inc\0" "Ergo System\0"
"Ericsson Mobile Communications AB\0" "Ericsson, Inc.\0" "Euraplan GmbH\0" "Eizo Rugged Solutions\0"
"Escort Insturments Corporation\0" "Elbit Systems of America\0" "ScioTeq\0" "Eden Sistemas de Computacao S/A\0"
"Ensemble Designs, Inc\0" "ELCON Systemtechnik GmbH\0" "Extended Systems, Inc.\0" "ES&S\0"
"Esterline Technologies\0" "eSATURNUS\0" "ESS Technology Inc\0" "Embedded Solution Technology\0"
"E-Systems Inc\0" "Everton Technology Company Ltd\0" "ELAN MICROELECTRONICS CORPORATION\0" "Eizo Technologies GmbH\0"
"Etherboot Project\0" "Eclipse Tech Inc\0" "eTEK Labs Inc.\0" "Evertz Microsystems Ltd.\0"
"Electronic Trade Solutions Ltd\0" "E-Tech Inc\0" "Ericsson Mobile Networks B.V.\0" "Advanced Micro Peripherals Ltd\0"
"eviateg GmbH\0" "EverPro Technologies Company Limited\0" "Everex\0" "Exabyte\0"
"Excession Audio\0" "Exide Electronics\0" "RGB Systems, Inc. dba Extron Electronics\0" "Data Export Corporation\0"
"Explorer Inc.\0" "Exatech Computadores & Servicos Ltda\0" "Exxact GmbH\0" "Exterity Ltd\0"
"eyevis GmbH\0" "eyefactive Gmbh\0" "EzE Technologies\0" "Storm Technology\0"
"Fantalooks Co., Ltd.\0" "Farallon Computing\0" "Interface Corporation\0" "Furukawa Electric Company Ltd\0"
"First International Computer Ltd\0" "Focus Enhancements, Inc.\0" "Future Domain\0" "Forth Dimension Displays Ltd\0"
"Future Designs, Inc.\0" "Fujitsu Display Technologies Corp.\0" "Findex, Inc.\0" "FURUNO ELECTRIC CO., LTD.\0"
"Fellowes & Questec\0" "Fen Systems Ltd.\0" "Ferranti Int'L\0" "FUJIFILM Corporation\0"
"Fairfield Industries\0" "Lisa Draexlmaier GmbH\0" "Fujitsu General Limited.\0" "FHLP\0"
"Formosa Industrial Computing Inc\0" "Forefront Int'l Ltd\0" "Finecom Co., Ltd.\0" "Chaplet Systems Inc\0"
"FLY-IT Simulators\0" "Feature Integration Technology Inc.\0" "FCL COMPONENTS LIMITED\0" "Fujitsu Spain\0"
"F.J. Tieman BV\0" "ADTI Media, Inc\0" "Faroudja Laboratories\0" "Butterfly Communications\0"
"Fast Multimedia AG\0" "Ford Microelectronics Inc\0" "Fellowes, Inc.\0" "Fujitsu Microelect Ltd\0"
"Formoza-Altair\0" "Fanuc LTD\0" "Funai Electric Co., Ltd.\0" "FOR-A Company Limited\0"
"Fokus Technologies GmbH\0" "Foss Tecator\0" "FOVE INC\0" "HON HAI PRECISION IND.CO.,LTD.\0"
"Fingerprint Cards AB\0" "Fujitsu Peripherals Ltd\0" "Deltec Corporation\0" "Cirel Systemes\0"
"Force Computers\0" "Freedom Scientific BLV\0" "Forvus Research Inc\0" "Fibernet Research Inc\0"
"FARO Technologies\0" "South Mountain Technologies, LTD\0" "Future Systems Consulting KK\0" "Fore Systems Inc\0"
"Modesto PC Inc\0" "Futuretouch Corporation\0" "Frontline Test Equipment Inc.\0" "FTG Data Systems\0"
"FastPoint Technologies, Inc.\0" "FUJITSU TEN LIMITED\0" "Fountain Technologies Inc\0" "Mediasonic\0"
"FocalTech Systems Co., Ltd.\0" "MindTribe Product Engineering, Inc.\0" "Fujitsu Ltd\0" "Fun Technology Innovation INC.\0"
"sisel muhendislik\0" "Fujitsu Siemens Computers GmbH\0" "First Virtual Corporation\0" "C-C-C Group Plc\0"
"Attero Tech, LLC\0" "Flat Connections Inc\0" "Fuji Xerox\0" "Founder Group Shenzhen Co.\0"
"FZI Forschungszentrum Informatik\0" "GreenArrays, Inc.\0" "Gage Applied Sciences Inc\0" "Galil Motion Control\0"
"Gaudi Co., Ltd.\0" "GIGA-BYTE TECHNOLOGY CO., LTD.\0" "GCC Technologies Inc\0" "Gateway Comm. Inc\0"
"Grey Cell Systems Ltd\0" "General Datacom\0" "G. Diehl ISDN GmbH\0" "GDS\0"
"Vortex Computersysteme GmbH\0" "Gechic Corporation\0" "General Dynamics C4 Systems\0" "GE Fanuc Embedded Systems\0"
"Abaco Systems, Inc.\0" "Gem Plus\0" "Genesys ATE Inc\0" "GEO Sense\0"
"GERMANEERS GmbH\0" "GES Singapore Pte Ltd\0" "Getac Technology Corporation\0" "GFMesstechnik GmbH\0"
"Gefen Inc.\0" "Google Inc.\0" "G2TOUCH KOREA\0" "General Inst. Corporation\0"
"Guillemont International\0" "GI Provision Ltd\0" "AT&T Global Info Solutions\0" "Grand Junction Networks\0"
"Goldmund - Digital Audio SA\0" "AD electronics\0" "Genesys Logic\0" "Gadget Labs LLC\0"
"GMK Electronic Design GmbH\0" "General Information Systems\0" "GMM Research Inc\0" "GEMINI 2000 Ltd\0"
"GMX Inc\0" "Gennum Corporation\0" "GN Nettest Inc\0" "Gunze Ltd\0"
"GOEPEL electronic GmbH\0" "GoPro, Inc.\0" "Graphica Computer\0" "GOLD RAIN ENTERPRISES CORP.\0"
"Granch Ltd\0" "Garmin International\0" "Advanced Gravis\0" "Robert Gray Company\0"
"NIPPONDENCHI CO,.LTD\0" "General Standards Corporation\0" "LG Electronics\0" "Grandstream Networks, Inc.\0"
"Graphic SystemTechnology\0" "Grossenbacher Systeme AG\0" "Graphtec Corporation\0" "Goldtouch\0"
"G-Tech Corporation\0" "Garnet System Company Ltd\0" "Geotest Marvin Test Systems Inc\0" "General Touch Technology Co., Ltd.\0"
"Guntermann & Drunck GmbH\0" "GoUp Co.,Ltd\0" "Guzik Technical Enterprises\0" "GVC Corporation\0"
"Global Village Communication\0" "G.VISION\0" "GW Instruments\0" "Gateworks Corporation\0"
"Gateway 2000\0" "Galaxy Microsystems Ltd.\0" "GUNZE Limited\0" "Haider electronics\0"
"Haivision Systems Inc.\0" "Halberthal\0" "Hanchang System Corporation\0" "Harris Corporation\0"
"Hayes Microcomputer Products Inc\0" "DAT\0" "Hitachi Consumer Electronics Co., Ltd\0" "HCL America Inc\0"
"HCL Peripherals\0" "Hitachi Computer Products Inc\0" "Hauppauge Computer Works Inc\0" "HardCom Elektronik & Datateknik\0"
"HD-INFO d.o.o.\0" "Holografika kft.\0" "Hisense Electric Co., Ltd.\0" "Hitachi Micro Systems Europe Ltd\0"
"Ascom Business Systems\0" "HETEC Datensysteme GmbH\0" "HIRAKAWA HEWTECH CORP.\0" "Fraunhofer Heinrich-Hertz-Institute\0"
"Hitevision Group\0" "Hibino Corporation\0" "Hitachi Information Technology Co., Ltd.\0" "Harman International Industries, Inc\0"
"Hikom Co., Ltd.\0" "Hilevel Technology\0" "Kaohsiung Opto Electronics Americas, Inc.\0" "Hope Industrial Systems, Inc.\0"
"Hitachi America Ltd\0" "Harris & Jeffries Inc\0" "HONKO MFG. CO., LTD.\0" "HKC OVERSEAS LIMITED\0"
"Josef Heim KG\0" "China Hualu Group Co., Ltd.\0" "Hualon Microelectric Corporation\0" "hmk Daten-System-Technik BmbH\0"
"HUMAX Co., Ltd.\0" "HONOR Device Co., Ltd.\0" "Hughes Network Systems\0" "HOB Electronic GmbH\0"
"Hosiden Corporation\0" "Holoeye Photonics AG\0" "Sonitronix\0" "Zytor Communications\0"
"Hewlett-Packard Co.\0" "Hewlett Packard\0" "Hewlett Packard Enterprise\0" "Headplay, Inc.\0"
"HAMAMATSU PHOTONICS K.K.\0" "HP Inc.\0" "Hewlett-Packard Co.\0" "H.P.R. Electronics GmbH\0"
"Hercules\0" "Qingdao Haier Electronics Co., Ltd.\0" "Hall Research\0" "Herolab GmbH\0"
"Harris Semiconductor\0" "HERCULES\0" "Hagiwara Sys-Com Company Ltd\0" "HannStar Display Corp\0"
"AT&T Microelectronics\0" "Hansung Co., Ltd\0" "HannStar Display Corp\0" "Horsent Technology Co., Ltd.\0"
"Hitachi Ltd\0" "Hampshire Company, Inc.\0" "Holtek Microelectronics Inc\0" "HTBLuVA Mödling\0"
"Shenzhen ZhuoYi HengTong Computer Technology Limited\0" "Hitex Systementwicklung GmbH\0" "GAI-Tronics, A Hubbell Company\0" "Hoffmann + Krippner GmbH\0"
"IMP Electronics Ltd.\0" "HTC Corportation\0" "Harris Canada Inc\0" "DBA Hans Wedemeyer\0"
"Highwater Designs Ltd\0" "Hewlett Packard\0" "Huawei Technologies Co., Inc.\0" "Hexium Ltd.\0"
"Hypercope Gmbh Aachen\0" "Hydis Technologies.Co.,LTD\0" "Shanghai Chai Ming Huang Info&Tech Co, Ltd\0" "HYC CO., LTD.\0"
"Hyphen Ltd\0" "Hypertec Pty Ltd\0" "Heng Yu Technology (HK) Limited\0" "Hynix Semiconductor\0"
"IAdea Corporation\0" "Institut f r angewandte Funksystemtechnik GmbH\0" "Integration Associates, Inc.\0" "IAT Germany GmbH\0"
"Integrated Business Systems\0" "INBINE.CO.LTD\0" "IBM Brasil\0" "IBP Instruments GmbH\0"
"IBR GmbH\0" "ICA Inc\0" "BICC Data Networks Ltd\0" "ICD Inc\0"
"IC Ensemble\0" "Infotek Communication Inc\0" "Intracom SA\0" "Sanyo Icon\0"
"Intel Corp\0" "ICP Electronics, Inc./iEi Technology Corp.\0" "Icron\0" "Integrated Circuit Systems\0"
"Inside Contactless\0" "ICCC A/S\0" "International Datacasting Corporation\0" "IDE Associates\0"
"IDK Corporation\0" "Idneo Technologies\0" "IDEO Product Development\0" "Integrated Device Technology, Inc.\0"
"Interdigital Sistemas de Informacao\0" "International Display Technology\0" "IDEXX Labs\0" "Interlace Engineering Corporation\0"
"IEE\0" "Interlink Electronics\0" "In Focus Systems Inc\0" "Informtech\0"
"Infineon Technologies AG\0" "Infinite Z\0" "Intergate Pty Ltd\0" "IGM Communi\0"
"InHand Electronics\0" "ISIC Innoscan Industrial Computers A/S\0" "Intelligent Instrumentation\0" "IINFRA Co., Ltd\0"
"Informatik Information Technologies\0" "Ikegami Tsushinki Co. Ltd.\0" "Ikos Systems Inc\0" "Image Logic Corporation\0"
"Innotech Corporation\0" "Imagraph\0" "ART s.r.l.\0" "IMC Networks\0"
"ImasDe Canarias S.A.\0" "Imagraph\0" "Immersive Audio Technologies France\0" "IMAGENICS Co., Ltd.\0"
"International Microsystems Inc\0" "Immersion Corporation\0" "Impossible Production\0" "Impinj\0"
"Inmax Technology Corporation\0" "arpara Technology Co., Ltd.\0" "Inventec Corporation\0" "Home Row Inc\0"
"ILC\0" "Inventec Electronics (M) Sdn. Bhd.\0" "Inframetrics Inc\0" "Integraph Corporation\0"
"Initio Corporation\0" "Indtek Co., Ltd.\0" "InnoLux Display Corporation\0" "InnoMedia Inc\0"
"Innovent Systems, Inc.\0" "Innolab Pte Ltd\0" "Interphase Corporation\0" "Ines GmbH\0"
"Interphase Corporation\0" "Inovatec S.p.A.\0" "Inviso, Inc.\0" "Communications Supply Corporation (A division of WESCO)\0"
"Best Buy\0" "CRE Technology Corporation\0" "Guangxi Century Innovation Display Electronics Co., Ltd\0" "I-O Data Device Inc\0"
"Iomega\0" "Inside Out Networks\0" "i-O Display System\0" "I/OTech Inc\0"
"IPC Corporation\0" "Industrial Products Design, Inc.\0" "Intelligent Platform Management Interface (IPMI) forum (Intel, HP, NEC, Dell)\0" "IPM Industria Politecnica Meridionale SpA\0"
"Performance Technologies\0" "IP Power Technologies GmbH\0" "IP3 Technology Ltd.\0" "Ithaca Peripherals\0"
"IPS, Inc. (Intellectual Property Solutions, Inc.)\0" "International Power Technologies\0" "IPWireless, Inc\0" "IneoQuest Technologies, Inc\0"
"IMAGEQUEST Co., Ltd\0" "Irdata\0" "Symbol Technologies\0" "Id3 Semiconductors\0"
"Insignia Solutions Inc\0" "Interface Solutions\0" "Isolation Systems\0" "Image Stream Medical\0"
"IntreSource Systems Pte Ltd\0" "INSIS Co., LTD.\0" "ISS Inc\0" "Intersolve Technologies\0"
"International Integrated Systems,Inc.(IISI)\0" "Itausa Export North America\0" "Intercom Inc\0" "Internet Technology Corporation\0"
"Integrated Tech Express Inc\0" "VanErum Group\0" "ITK Telekommunikation AG\0" "Inter-Tel\0"
"ITM inc.\0" "The NTI Group\0" "IT-PRO Consulting und Systemhaus GmbH\0" "Infotronic America, Inc.\0"
"IDTECH\0" "I&T Telecom.\0" "integrated Technology Express Inc\0" "ICSL\0"
"Intervoice Inc\0" "Iiyama North America\0" "InfoVision Optoelectronics (Kunshan) Co.,Ltd China\0" "Inlife-Handnet Co., Ltd.\0"
"Intevac Photonics Inc.\0" "Icuiti Corporation\0" "Intelliworxx, Inc.\0" "Intertex Data AB\0"
"Shenzhen Inet Mobile Internet Technology Co., LTD\0" "Astec Inc\0" "Japan Aviation Electronics Industry, Limited\0" "Janz Automationssysteme AG\0"
"Jaton Corporation\0" "Carrera Computer Inc\0" "Jace Tech Inc\0" "Japan Display Inc.\0"
"Japan Digital Laboratory Co.,Ltd.\0" "Japan E.M.Solutions Co., Ltd.\0" "N-Vision\0" "JET POWER TECHNOLOGY CO., LTD.\0"
"Jones Futurex Inc\0" "University College\0" "Jaeik Information & Communication Co., Ltd.\0" "JVC KENWOOD Corporation\0"
"UNIONMAN TECHNOLOGY CO., LTD\0" "Micro Technical Company Ltd\0" "JPC Technology Limited\0" "Wallis Hamilton Industries\0"
"CNet Technical Inc\0" "JS DigiTech, Inc\0" "Jupiter Systems, Inc.\0" "SANKEN ELECTRIC CO., LTD\0"
"JS Motorsports\0" "jetway security micro,inc\0" "Janich & Klass Computertechnik GmbH\0" "Jupiter Systems\0"
"JVC\0" "Video International Inc.\0" "Jewell Instruments, LLC\0" "JWSpencer & Co.\0"
"Jetway Information Co., Ltd\0" "Karna\0" "Kidboard Inc\0" "Kobil Systems GmbH\0"
"Chunichi Denshi Co.,LTD.\0" "Keycorp Ltd\0" "KDE\0" "Kodiak Tech\0"
"Korea Data Systems Co., Ltd.\0" "KDS USA\0" "KDDI Technology Corporation\0" "Kyushu Electronics Systems Inc\0"
"Kontron Embedded Modules GmbH\0" "Kesa Corporation\0" "Kontron Europe GmbH\0" "Key Tech Inc\0"
"SCD Tech\0" "Komatsu Forest\0" "Kofax Image Products\0" "Klipsch Group, Inc\0"
"KEISOKU GIKEN Co.,Ltd.\0" "KOGAN AUSTRALIA PTY LTD\0" "Kionix, Inc.\0" "KiSS Technology A/S\0"
"Colorlight\0" "Mitsumi Company Ltd\0" "KIMIN Electronics Co., Ltd.\0" "Kensington Microware Ltd\0"
"Kramer Electronics Ltd. International\0" "Konica corporation\0" "Nutech Marketing PTL\0" "Kobil Systems GmbH\0"
"Eastman Kodak Company\0" "KOLTER ELECTRONIC\0" "Kollmorgen Motion Technologies Group\0" "Kontron GmbH\0"
"Kopin Corporation\0" "KOUZIRO Co.,Ltd.\0" "KOWA Company,LTD.\0" "King Phoenix Company\0"
"TPK Holding Co., Ltd\0" "Krell Industries Inc.\0" "Kroma Telecom\0" "Kroy LLC\0"
"Kinetic Systems Corporation\0" "KUPA China Shenzhen Micro Technology Co., Ltd. Gold Institute\0" "Karn Solutions Ltd.\0" "King Tester Corporation\0"
"Kingston Tech Corporation\0" "Takahata Electronics Co.,Ltd.\0" "K-Tech\0" "Kayser-Threde GmbH\0"
"Konica Technical Inc\0" "Key Tronic Corporation\0" "Katron Tech Inc\0" "Kyokko Communication System Co., Ltd.\0"
"Kurta Corporation\0" "Kvaser AB\0" "KeyView\0" "Kenwood Corporation\0"
"Kyocera Corporation\0" "KYE Syst Corporation\0" "Samsung Electronics America Inc\0" "KEYENCE CORPORATION\0"
"K-Zone International co. Ltd.\0" "K-Zone International\0" "ACT Labs Ltd\0" "LaCie\0"
"Microline\0" "Laguna Systems\0" "Sodeman Lancom Inc\0" "LASAT Comm. A/S\0"
"Lava Computer MFG Inc\0" "LABAU Technology Corp.\0" "Lubosoft\0" "LCI\0"
"Toshiba Matsushita Display Technology Co., Ltd\0" "La Commande Electronique\0" "Lite-On Communication Inc\0" "Latitude Comm.\0"
"LEXICON\0" "Silent Power Electronics GmbH\0" "Longshine Electronics Company\0" "Labcal Technologies\0"
"Laserdyne Technologies\0" "LogiDataTech Electronic GmbH\0" "Lectron Company Ltd\0" "Long Engineering Design Inc\0"
"Legerity, Inc\0" "Lenovo Group Limited\0" "First International Computer Inc\0" "Lexical Ltd\0"
"Logic Ltd\0" "LG Display\0" "Logitech Inc\0" "LG Semicom Company Ltd\0"
"Lasergraphics, Inc.\0" "Lars Haagh ApS\0" "Beihai Century Joint Innovation Technology Co.,Ltd\0" "Lung Hwa Electronics Company Ltd\0"
"Lighthouse Technologies Limited\0" "Lenovo Beijing Co. Ltd.\0" "Linked IP GmbH\0" "Life is Style Inc.\0"
"Lithics Silicon Technology\0" "Datalogic Corporation\0" "Likom Technology Sdn. Bhd.\0" "L-3 Communications\0"
"LUMINO Licht Elektronik GmbH\0" "Lucent Technologies\0" "Lexmark Int'l Inc\0" "Leda Media Products\0"
"Lumens Digital Optics Inc.\0" "Laser Master\0" "Lincoln Technology Solutions\0" "Land Computer Company Ltd\0"
"Link Tech Inc\0" "Linear Systems Ltd.\0" "LANETCO International\0" "Lenovo\0"
"The Linux Foundation\0" "Locamation B.V.\0" "Loewe Opta GmbH\0" "Logicode Technology Inc\0"
"Litelogic Operations Ltd\0" "El-PUSK Co., Ltd.\0" "Design Technology\0" "LG Philips\0"
"LifeSize Communications\0" "Intersil Corporation\0" "Loughborough Sound Images\0" "LSI Japan Company Ltd\0"
"Logical Solutions\0" "Lightspace Technologies\0" "LSI Systems Inc\0" "Labtec Inc\0"
"Jongshine Tech Inc\0" "Lucidity Technology Company Ltd\0" "Litronic Inc\0" "LTS Scale LLC\0"
"Leitch Technology International Inc.\0" "Lightware, Inc\0" "Lucent Technologies\0" "Lumagen, Inc.\0"
"Luxxell Research Inc\0" "LVI Low Vision International AB\0" "Labway Corporation\0" "Lightware Visual Engineering\0"
"Lanier Worldwide\0" "LXCO Technologies AG\0" "Luxeon\0" "ELEA CardWare\0"
"Lightwell Company Ltd\0" "MAC System Company Ltd\0" "Xedia Corporation\0" "Maestro Pty Ltd\0"
"MAG InnoVision\0" "Mutoh America Inc\0" "Meridian Audio Ltd\0" "LGIC\0"
"Mass Inc.\0" "Panasonic Connect Co.,Ltd.\0" "Rogen Tech Distribution Inc\0" "Maynard Electronics\0"
"MAZeT GmbH\0" "MBC\0" "Microbus PLC\0" "Marshall Electronics\0"
"Moreton Bay\0" "American Nuclear Systems Inc\0" "Micro Industries\0" "McDATA Corporation\0"
"Metz-Werke GmbH & Co KG\0" "Motorola Computer Group\0" "Micronics Computers\0" "Medicaroid Corporation\0"
"Motorola Communications Israel\0" "Metricom Inc\0" "Micron Electronics Inc\0" "Motion Computing Inc.\0"
"Magni Systems Inc\0" "Mat's Computers\0" "Marina Communicaitons\0" "Micro Computer Systems\0"
"Microtec\0" "Millson Custom Solutions Inc.\0" "Media4 Inc\0" "Midori Electronics\0"
"MODIS\0" "MILDEF AB\0" "Madge Networks\0" "Micro Design Inc\0"
"Mediatek Corporation\0" "Panasonic\0" "Medar Inc\0" "Micro Display Systems Inc\0"
"Magus Data Tech\0" "MET Development Inc\0" "MicroDatec GmbH\0" "Microdyne Inc\0"
"Mega System Technologies Inc\0" "Messeltronik Dresden GmbH\0" "Mitsubishi Electric Engineering Co., Ltd.\0" "Abeam Tech Ltd.\0"
"Panasonic Industry Company\0" "Mac-Eight Co., LTD.\0" "Mediaedge Corporation\0" "Mitsubishi Electric Corporation\0"
"MEN Mikroelectronik Nueruberg GmbH\0" "Meld Technology\0" "Matelect Ltd.\0" "Metheus Corporation\0"
"MPL AG, Elektronik-Unternehmen\0" "MSC Vertriebs GmbH\0" "MicroField Graphics Inc\0" "Micro Firmware\0"
"MediaFire Corp.\0" "Mega System Technologies, Inc.\0" "Mentor Graphics Corporation\0" "Schneider Electric S.A.\0"
"M-G Technology Ltd\0" "Megatech R & D Company\0" "Moxa Inc.\0" "Micom Communications Inc\0"
"miro Displays\0" "Mitec Inc\0" "Marconi Instruments Ltd\0" "Mimio – A Newell Rubbermaid Company\0"
"Minicom Digital Signage\0" "micronpc.com\0" "Miro Computer Prod.\0" "Modular Industrial Solutions Inc\0"
"MCM Industrial Technology GmbH\0" "MicroImage Video Systems\0" "MARANTZ JAPAN, INC.\0" "MJS Designs\0"
"Media Tek Inc.\0" "MK Seiko Co., Ltd.\0" "MICROTEK Inc.\0" "Trtheim Technology\0"
"MILCOTS\0" "Deep Video Imaging Ltd\0" "Micrologica AG\0" "McIntosh Laboratory Inc.\0"
"Millogic Ltd.\0" "Millennium Engineering Inc\0" "Mark Levinson\0" "Magic Leap\0"
"Milestone EPE\0" "Wanlida Group Co., Ltd.\0" "Mylex Corporation\0" "Micromedia AG\0"
"Micromed Biotecnologia Ltd\0" "Minnesota Mining and Manufacturing\0" "Multimax\0" "Electronic Measurements\0"
"MiniMan Inc\0" "MMS Electronics\0" "MIMO Monitors\0" "Mini Micro Methods Ltd\0"
"Marseille, Inc.\0" "Monorail Inc\0" "Microcom\0" "Maxnerva Technology Services Limited\0"
"Matrix Orbital Corporation\0" "Modular Technology\0" "Moka International limited\0" "Momentum Data Systems\0"
"Moses Corporation\0" "Motorola UDS\0" "M-Pact Inc\0" "Mediatrix Peripherals Inc\0"
"Microlab\0" "Maple Research Inst. Company Ltd\0" "Mainpine Limited\0" "mps Software GmbH\0"
"Megapixel Visual Realty\0" "Micropix Technologies, Ltd.\0" "MultiQ Products AB\0" "Miranda Technologies Inc\0"
"Marconi Simulation & Ty-Coch Way Training\0" "MicroDisplay Corporation\0" "Nreal\0" "Maruko & Company Ltd\0"
"Miratel\0" "Medikro Oy\0" "Merging Technologies\0" "Micro Systemation AB\0"
"Mouse Systems Corporation\0" "Datenerfassungs- und Informationssysteme\0" "M-Systems Flash Disk Pioneers\0" "MSI GmbH\0"
"Microsoft\0" "Microstep\0" "Megasoft Inc\0" "MicroSlate Inc.\0"
"Advanced Digital Systems\0" "Mistral Solutions [P] Ltd.\0" "MASPRO DENKOH Corp.\0" "MS Telematica\0"
"motorola\0" "Mosgi Corporation\0" "Micomsoft Co., Ltd.\0" "MicroTouch Systems Inc\0"
"Meta Watch Ltd\0" "Media Technologies Ltd.\0" "Mars-Tech Corporation\0" "MindTech Display Co. Ltd\0"
"MediaTec GmbH\0" "Micro-Tech Hearing Instruments\0" "MaxCom Technical Inc\0" "MicroTechnica Co.,Ltd.\0"
"Microtek International Inc.\0" "Mitel Corporation\0" "Motium\0" "Mtron Storage Technology Co., Ltd.\0"
"Mitron computer Inc\0" "Multi-Tech Systems\0" "Moore Threads Virtual Display\0" "Mark of the Unicorn Inc\0"
"Matrox\0" "Multi-Dimension Institute\0" "Mainpine Limited\0" "Microvitec PLC\0"
"Media Vision Inc\0" "SOBO VISION\0" "Meta Company\0" "MediCapture, Inc.\0"
"Microvision\0" "COM 1\0" "Multiwave Innovation Pte Ltd\0" "mware\0"
"Microway Inc\0" "MaxData Computer GmbH & Co.KG\0" "Macronix Inc\0" "Hitachi Maxell, Ltd.\0"
"C&T Solution Inc.\0" "Maxpeed Corporation\0" "Maxtech Corporation\0" "MaxVision Corporation\0"
"Monydata\0" "Myriad Solutions Ltd\0" "Micronyx Inc\0" "Ncast Corporation\0"
"NAD Electronics\0" "NAFASAE INDIA Pvt. Ltd\0" "Nakano Engineering Co.,Ltd.\0" "Network Alchemy\0"
"NaturalPoint Inc.\0" "Navigation Corporation\0" "Naxos Tecnologia\0" "N*Able Technologies Inc\0"
"National Key Lab. on ISN\0" "NingBo Bestwinning Technology CO., Ltd\0" "Nixdorf Company\0" "NCR Corporation\0"
"Norcent Technology, Inc.\0" "NewCom Inc\0" "NetComm Ltd\0" "Najing CEC Panda FPD Technology CO. ltd\0"
"NCR Electronics\0" "Northgate Computer Systems\0" "NEC CustomTechnica, Ltd.\0" "NewCoSemi (Beijing) Technology CO.,Ltd.\0"
"National DataComm Corporaiton\0" "NDF Special Light Products B.V.\0" "National Display Systems\0" "Naitoh Densei CO., LTD.\0"
"Network Designers\0" "Nokia Data\0" "NEC Corporation\0" "NEO TELECOM CO.,LTD.\0"
"INNES\0" "Mettler Toledo\0" "NEUROTEC - EMPRESA DE PESQUISA E DESENVOLVIMENTO EM BIOMEDICINA\0" "Nexgen Mediatech Inc.,\0"
"BTC Korea Co., Ltd\0" "Number Five Software\0" "Network General\0" "A D S Exports\0"
"New H3C Technology Co., Ltd.\0" "Vinci Labs\0" "National Instruments Corporation\0" "Nissei Electric Company\0"
"Network Info Technology\0" "Seanix Technology Inc\0" "Next Level Communications\0" "Navico, Inc.\0"
"Nokia Mobile Phones\0" "Natural Micro System\0" "NEC-Mitsubishi Electric Visual Systems Corporation\0" "Neomagic\0"
"NNC\0" "3NOD Digital Technology Co. Ltd.\0" "NordicEye AB\0" "North Invent A/S\0"
"Nokia Display Products\0" "Norand Corporation\0" "Not Limited Inc\0" "Arvanics\0"
"Network Peripherals Inc\0" "Noritake Itron Corporation\0" "U.S. Naval Research Lab\0" "Beijing Northern Radiantelecom Co.\0"
"Taugagreining hf\0" "NeuroSky, Inc.\0" "National Semiconductor Corporation\0" "NISSEI ELECTRIC CO.,LTD\0"
"Nspire System Inc.\0" "Newport Systems Solutions\0" "Network Security Technology Co\0" "NeoTech S.R.L\0"
"New Tech Int'l Company\0" "NewTek\0" "National Transcomm. Ltd\0" "Nuvoton Technology Corporation\0"
"N-trig Innovative Technologies, Inc.\0" "Nits Technology Inc.\0" "NTT Advanced Technology Corporation\0" "Networth Inc\0"
"Netaccess Inc\0" "NU Technology, Inc.\0" "NU Inc.\0" "NetVision Corporation\0"
"Nvidia\0" "NuVision US, Inc.\0" "Novell Inc\0" "Netvio Ltd.\0"
"NOLO CO., LTD.\0" "Navatek Engineering Corporation\0" "NW Computer Engineering\0" "Newline Interactive Inc.\0"
"NovaWeb Technologies Inc\0" "Newisys, Inc.\0" "NextCom K.K.\0" "Norxe AS\0"
"Nexgen\0" "NXP Semiconductors bv.\0" "Nexiq Technologies, Inc.\0" "Nextorage Corporation\0"
"Technology Nexus Secure Open Systems AB\0" "NZXT (PNP same EDID)_\0" "Nakayo Relecommunications, Inc.\0" "Oak Tech Inc\0"
"Oasys Technology Company\0" "Optibase Technologies\0" "Macraigor Systems Inc\0" "Olfan\0"
"Open Connect Solutions\0" "ODME Inc.\0" "Odrac\0" "ORION ELECTRIC CO.,LTD\0"
"Optum Engineering Inc.\0" "Jiangxi Jinghao Optical Co., Ltd.\0" "M-Labs Limited\0" "Option Industrial Computers\0"
"Option International\0" "Option International\0" "OKI Electric Industrial Company Ltd\0" "Olicom A/S\0"
"Olidata S.p.A.\0" "Olivetti\0" "Olitec S.A.\0" "Olitec S.A.\0"
"OLYMPUS CORPORATION\0" "OBJIX Multimedia Corporation\0" "RODE\0" "Omnitel\0"
"Omron Corporation\0" "Oneac Corporation\0" "ONKYO Corporation\0" "OnLive, Inc\0"
"On Systems Inc\0" "OPEN Networks Ltd\0" "SOMELEC Z.I. Du Vert Galanta\0" "OSRAM\0"
"Opcode Inc\0" "D.N.S. Corporation\0" "OPPO Digital, Inc.\0" "OPTi Inc\0"
"Optivision Inc\0" "Oksori Company Ltd\0" "ORGA Kartensysteme GmbH\0" "OSR Open Systems Resources, Inc.\0"
"ORION ELECTRIC CO., LTD.\0" "OSAKA Micro Computer, Inc.\0" "Optical Systems Design Pty Ltd\0" "Open Stack, Inc.\0"
"OPTI-UPS Corporation\0" "Oksori Company Ltd\0" "outsidetheboxstuff.com\0" "Orchid Technology\0"
"OmniTek\0" "Optoma Corporation\0" "OPTO22, Inc.\0" "OUK Company Ltd\0"
"Oculus VR, Inc.\0" "Mediacom Technologies Pte Ltd\0" "Oxus Research S.A.\0" "Shadow Systems\0"
"OZ Corporation\0" "OZO Co.Ltd\0" "Tribe Computer Works Inc\0" "Pacific Avionics Corporation\0"
"Promotion and Display Technology Ltd.\0" "PreSonus Audio Electronics\0" "Many CNC System Co., Ltd.\0" "Peter Antesberger Messtechnik\0"
"The Panda Project\0" "Parallan Comp Inc\0" "Pitney Bowes\0" "Packard Bell Electronics\0"
"Packard Bell NEC\0" "Pitney Bowes\0" "Philips BU Add On Card\0" "OCTAL S.A.\0"
"PowerCom Technology Company Ltd\0" "First Industrial Computer Inc\0" "Pioneer Computer Inc\0" "PCBANK21\0"
"pentel.co.,ltd\0" "PCM Systems Corporation\0" "Performance Concepts Inc.,\0" "Procomp USA Inc\0"
"TOSHIBA PERSONAL COMPUTER SYSTEM CORPRATION\0" "PC-Tel Inc\0" "Pacific CommWare Inc\0" "PC Xperten\0"
"Psion Dacom Plc.\0" "AT&T Paradyne\0" "Pure Data Inc\0" "PD Systems International Ltd\0"
"PDTS - Prozessdatentechnik und Systeme\0" "Prodrive B.V.\0" "POTRANS Electrical Corp.\0" "Pegatron Corporation\0"
"PEI Electronics Inc\0" "Primax Electric Ltd\0" "Interactive Computer Products Inc\0" "Peppercon AG\0"
"Perceptive Signal Technologies\0" "Practical Electronic Tools\0" "Telia ProSoft AB\0" "PACSGEAR, Inc.\0"
"Paradigm Advanced Research Centre\0" "propagamma kommunikation\0" "Princeton Graphic Systems\0" "Pijnenburg Beheer N.V.\0"
"Philips Medical Systems Boeblingen GmbH\0" "Invalid Vendor Codename - PHI\0" "Philips Consumer Electronics Company\0" "Photonics Systems Inc.\0"
"Philips Communication Systems\0" "Phylon Communications\0" "Picturall Ltd.\0" "Pacific Image Electronics Company Ltd\0"
"Prism, LLC\0" "Pioneer Electronic Corporation\0" "Pico Technology Inc.\0" "TECNART CO.,LTD.\0"
"Pixie Tech Inc\0" "Projecta\0" "Projectiondesign AS\0" "Pan Jit International Inc.\0"
"Acco UK Ltd.\0" "Pro-Log Corporation\0" "Panasonic Avionics Corporation\0" "PROLINK Microsystems Corp.\0"
"PT Hartono Istana Teknologi\0" "PLUS Vision Corp.\0" "Parallax Graphics\0" "Polycom Inc.\0"
"PMC Consumer Electronics Ltd\0" "TDK USA Corporation\0" "Point Multimedia System\0" "Pabian Embedded Systems\0"
"Promate Electronic Co., Ltd.\0" "Photomatrix\0" "Microsoft\0" "Panelview, Inc.\0"
"Microsoft\0" "Planar Systems, Inc.\0" "PanaScope\0" "HOYA Corporation PENTAX Lifecare Division\0"
"Phoenix Technologies, Ltd.\0" "PolyComp (PTY) Ltd.\0" "Perpetual Technologies, LLC\0" "Portalis LC\0"
"Positivo Tecnologia S.A.\0" "Parrot\0" "Phoenixtec Power Company Ltd\0" "MEPhI\0"
"Practical Peripherals\0" "Clinton Electronics Corp.\0" "Purup Prepress AS\0" "PicPro\0"
"Perceptive Pixel Inc.\0" "Pixel Qi\0" "PRO/AUTOMATION\0" "PerComm\0"
"Praim S.R.L.\0" "Schneider Electric Japan Holdings, Ltd.\0" "The Phoenix Research Group Inc\0" "Priva Hortimation BV\0"
"Prometheus\0" "Proteon\0" "UEFI Forum\0" "Leutron Vision\0"
"Parade Technologies, Ltd.\0" "Proxima Corporation\0" "Advanced Signal Processing Technologies\0" "Philips Semiconductors\0"
"Peus-Systems GmbH\0" "Practical Solutions Pte., Ltd.\0" "PSI-Perceptive Solutions Inc\0" "Perle Systems Limited\0"
"Prosum\0" "Global Data SA\0" "Prodea Systems Inc.\0" "PAR Tech Inc.\0"
"PS Technology Corporation\0" "Cipher Systems Inc\0" "Pathlight Technology Inc\0" "Promise Technology Inc\0"
"Pantel Inc\0" "Plain Tree Systems Inc\0" "Invalid Vendor Codename - PTW\0" "Printronix LLC\0"
"Pulse-Eight Ltd\0" "Invalid Vendor Codename - PVC\0" "Proview Global Co., Ltd\0" "Prime view international Co., Ltd\0"
"Penta Studiotechnik GmbH\0" "Pixel Vision\0" "Klos Technologies, Inc.\0" "Pimax Tech. CO., LTD\0"
"Phoenix Contact\0" "PIXELA CORPORATION\0" "The Moving Pixel Company\0" "Proxim Inc\0"
"PixelNext Inc\0" "Pixio USA\0" "QuakeCom Company Ltd\0" "Metronics Inc\0"
"Quanta Computer Inc\0" "Quick Corporation\0" "Quadrant Components Inc\0" "Qualcomm Inc\0"
"Quantum Data Incorporated\0" "QD Laser, Inc.\0" "Quadram\0" "Quanta Display Inc.\0"
"Padix Co., Inc.\0" "Quickflex, Inc\0" "Q-Logic\0" "Chuomusen Co., Ltd.\0"
"QSC, LLC\0" "Quantum Solutions, Inc.\0" "Quantum 3D Inc\0" "Questech Ltd\0"
"Quicknet Technologies Inc\0" "Quantum\0" "Qtronix Corporation\0" "Quatographic AG\0"
"Questra Consulting\0" "Quartics\0" "Racore Computer Products Inc\0" "Radisys Corporation\0"
"Rockwell Automation/Intecolor\0" "Rancho Tech Inc\0" "Raritan, Inc.\0" "RAScom Inc\0"
"Rent-A-Tech\0" "Raylar Design, Inc.\0" "Parc d'Activite des Bellevues\0" "Reach Technology Inc\0"
"RC International\0" "Radio Consult SRL\0" "Rockwell Collins\0" "Rainbow Displays, Inc.\0"
"Riedel Communications Canada Inc.\0" "Tremon Enterprises Company Ltd\0" "RADIODATA GmbH\0" "Radius Inc\0"
"Real D\0" "ReCom\0" "Research Electronics Development Inc\0" "Reflectivity, Inc.\0"
"Rehan Electronics Ltd.\0" "Reliance Electric Ind Corporation\0" "SCI Systems Inc.\0" "Renesas Technology Corp.\0"
"ResMed Pty Ltd\0" "Resonance Technology, Inc.\0" "Revolution Display, Inc.\0" "RATOC Systems, Inc.\0"
"RAFI GmbH & Co. KG\0" "Redfox Technologies Inc.\0" "RGB Spectrum\0" "Robertson Geologging Ltd\0"
"RightHand Technologies\0" "Rohm Company Ltd\0" "Red Hat, Inc.\0" "RICOH COMPANY, LTD.\0"
"Racal Interlan Inc\0" "Rios Systems Company Ltd\0" "Ritech Inc\0" "Rivulet Communications\0"
"Roland Corporation\0" "Advanced Engineering\0" "Reakin Technolohy Corporation\0" "MEPCO\0"
"RadioLAN Inc\0" "Raritan Computer, Inc\0" "Research Machines\0" "Shenzhen Ramos Digital Technology Co., Ltd\0"
"Roper Mobile\0" "Rainbow Technologies\0" "Reonel Oy\0" "Robust Electronics GmbH\0"
"Rohm Co., Ltd.\0" "Rockwell International\0" "Roper International Ltd\0" "Rohde & Schwarz\0"
"RoomPro Technologies\0" "Raspberry PI\0" "R.P.T.Intergroups\0" "Radicom Research Inc\0"
"AVARRO\0" "PhotoTelesis\0" "ADC-Centre\0" "Rampage Systems Inc\0"
"Radiospire Networks, Inc.\0" "R Squared\0" "Zhong Shan City Richsound Electronic Industrial Ltd.\0" "Rockwell Semiconductor Systems\0"
"Ross Video Ltd\0" "Rapid Tech Corporation\0" "Relia Technologies\0" "Rancho Tech Inc\0"
"Invalid Vendor Codename - RTK\0" "Realtek Semiconductor Company Ltd\0" "Raintree Systems\0" "RUNCO International\0"
"Ups Manufactoring s.r.l.\0" "RSI Systems Inc\0" "Realvision Inc\0" "Reveal Computer Prod\0"
"Red Wing Corporation\0" "Tectona SoftSolutions (P) Ltd.,\0" "Razer Taiwan Co. Ltd.\0" "Rozsnyó, s.r.o.\0"
"Sanritz Automation Co.,Ltd.\0" "Saab Aerotech\0" "Sedlbauer\0" "Sage Inc\0"
"Saitek Ltd\0" "Samsung Electric Company\0" "Sanyo Electric Co.,Ltd.\0" "Stores Automated Systems Inc\0"
"Shuttle Tech\0" "Shanghai Bell Telephone Equip Mfg Co\0" "Softbed - Consulting & Development Ltd\0" "SMART Technologies Inc.\0"
"SBS-or Industrial Computers GmbH\0" "Senseboard Technologies AB\0" "Schneider Consumer Group\0" "SeeCubic B.V.\0"
"SORD Computer Corporation\0" "Sanyo Electric Company Ltd\0" "Sun Corporation\0" "Seco S.p.A.\0"
"Schlumberger Cards\0" "System Craft\0" "Sigmacom Co., Ltd.\0" "SCM Microsystems Inc\0"
"Scanport, Inc.\0" "SORCUS Computer GmbH\0" "Scriptel Corporation\0" "Systran Corporation\0"
"Nanomach Anstalt\0" "Smart Card Technology\0" "Socionext Inc.\0" "SAT (Societe Anonyme)\0"
"Samsung Display Corp.\0" "Intrada-SDD Ltd\0" "Sherwood Digital Electronics Corporation\0" "SODIFF E&T CO., Ltd.\0"
"Communications Specialies, Inc.\0" "Samtron Displays Inc\0" "SAIT-Devlonics\0" "SDR Systems\0"
"SunRiver Data System\0" "Siemens AG\0" "SDX Business Systems Ltd\0" "Seanix Technology Inc.\0"
"system elektronik GmbH\0" "Seiko Epson Corporation\0" "SeeColor Corporation\0" "Invalid Vendor Codename - SEG\0"
"Seitz & Associates Inc\0" "Way2Call Communications\0" "Samsung Electronics Company Ltd\0" "Sencore\0"
"SEOS Ltd\0" "SEP Eletronica Ltda.\0" "Sony Ericsson Mobile Communications Inc.\0" "Session Control LLC\0"
"SendTek Corporation\0" "Shiftall Inc.\0" "TORNADO Company\0" "Mikroforum Ring 3\0"
"Spectragraphics Corporation\0" "Sigma Designs, Inc.\0" "Kansai Electric Company Ltd\0" "Scan Group Ltd\0"
"Super Gate Technology Company Ltd\0" "SAGEM\0" "Shenzhen Soogeen Electronics Co., LTD.\0" "Logos Design A/S\0"
"Stargate Technology\0" "Shanghai Guowei Science and Technology Co., Ltd.\0" "Silicon Graphics Inc\0" "Systec Computer GmbH\0"
"ShibaSoku Co., Ltd.\0" "Soft & Hardware development Goldammer GmbH\0" "Jiangsu Shinco Electronic Group Co., Ltd\0" "Sharp Corporation\0"
"Digital Discovery\0" "Shin Ho Tech\0" "Shure Inc.\0" "SIEMENS AG\0"
"Sanyo Electric Company Ltd\0" "Sysmate Corporation\0" "Seiko Instruments Information Devices Inc\0" "Siemens\0"
"Sigma Designs Inc\0" "Silicon Image, Inc.\0" "Silicon Laboratories, Inc\0" "S3 Inc\0"
"Singular Technology Co., Ltd.\0" "Sirius Technologies Pty Ltd\0" "Silicon Integrated Systems Corporation\0" "Sitintel\0"
"Seiko Instruments USA Inc\0" "Zuniq Data Corporation\0" "Sejin Electron Inc\0" "Schneider & Koch\0"
"Shenzhen KTC Technology Group\0" "LLC SKTB “SKIT”\0" "Guangzhou Teclast Information Technology Limited\0" "Samsung Electro-Mechanics Company Ltd\0"
"Skyworth\0" "SKYDATA S.P.A.\0" "Systeme Lauer GmbH&Co KG\0" "Shlumberger Ltd\0"
"Syslogic Datentechnik AG\0" "StarLeaf\0" "Silicon Library Inc.\0" "Symbios Logic Inc\0"
"Silitek Corporation\0" "Solomon Technology Corporation\0" "Schlumberger Technology Corporate\0" "Schnick-Schnack-Systems GmbH\0"
"Salt Internatioinal Corp.\0" "Specialix\0" "SMART Modular Technologies\0" "Schlumberger\0"
"Standard Microsystems Corporation\0" "Sysmate Company\0" "SpaceLabs Medical Inc\0" "SMK CORPORATION\0"
"Sumitomo Metal Industries, Ltd.\0" "Shark Multimedia Inc\0" "Somnium Space Ltd.\0" "STMicroelectronics\0"
"Simple Computing\0" "B.& V. s.r.l.\0" "Silicom Multimedia Systems Inc\0" "Silcom Manufacturing Tech Inc\0"
"Sentronic International Corp.\0" "Siemens Microdesign GmbH\0" "S&K Electronics\0" "SUNNY ELEKTRONIK\0"
"SINOSUN TECHNOLOGY CO., LTD\0" "Siemens Nixdorf Info Systems\0" "Cirtech (UK) Ltd\0" "SuperNet Inc\0"
"SONOVE GmbH\0" "Snell & Wilcox\0" "Sonix Comm. Ltd\0" "Sony\0"
"Santec Corporation\0" "Silicon Optix Corporation\0" "Solitron Technologies Inc\0" "Sony\0"
"Sorcus Computer GmbH\0" "Sotec Company Ltd\0" "SOYO Group, Inc\0" "SpinCore Technologies, Inc\0"
"SPEA Software AG\0" "G&W Instruments GmbH\0" "SPACE-I Co., Ltd.\0" "SpeakerCraft\0"
"Smart Silicon Systems Pty Ltd\0" "Sapience Corporation\0" "SAMPO CORPORATION\0" "pmns GmbH\0"
"Synopsys Inc\0" "Sceptre Tech Inc\0" "SIM2 Multimedia S.P.A.\0" "Simplex Time Recorder Co.\0"
"Sequent Computer Systems Inc\0" "Integrated Tech Express Inc\0" "Setred\0" "Surf Communication Solutions Ltd\0"
"Intuitive Surgical, Inc.\0" "SR-Systems e.K.\0" "SeeReal Technologies GmbH\0" "Sierra Semiconductor Inc\0"
"FlightSafety International\0" "Samsung Electronic Co.\0" "Steelseries ApS\0" "S-S Technology Inc\0"
"Sankyo Seiki Mfg.co., Ltd\0" "Shenzhen South-Top Computer Co., Ltd.\0" "Spectrum Signal Proecessing Inc\0" "S3 Inc\0"
"SystemSoft Corporation\0" "ST Electronics Systems Assembly Pte Ltd\0" "STB Systems Inc\0" "STAC Electronics\0"
"STD Computer Inc\0" "SII Ido-Tsushin Inc\0" "Starflight Electronics\0" "StereoGraphics Corp.\0"
"Semtech Corporation\0" "Smart Tech Inc\0" "SANTAK CORP.\0" "SigmaTel Inc\0"
"SGS Thomson Microelectronics\0" "Samsung Electronics America\0" "Stollmann E+V GmbH\0" "StreamPlay Ltd\0"
"Synthetel Corporation\0" "Starlight Networks Inc\0" "SITECSYSTEM CO., LTD.\0" "Star Paging Telecom Tech (Shenzhen) Co. Ltd.\0"
"Sentelic Corporation\0" "Beijing Guochengwantong Information Technology Co., Ltd.\0" "Starwin Inc.\0" "ST-Ericsson\0"
"SDS Technologies\0" "Subspace Comm. Inc\0" "Summagraphics Corporation\0" "Sun Electronics Corporation\0"
"Supra Corporation\0" "Surenam Computer Corporation\0" "SGEG\0" "Intellix Corp.\0"
"SVD Computer\0" "Sun Microsystems\0" "Sensics, Inc.\0" "SVSI\0"
"SEVIT Co., Ltd.\0" "Software Café\0" "Sierra Wireless Inc.\0" "Sharedware Ltd\0"
"Guangzhou Shirui Electronics Co., Ltd.\0" "Static\0" "Software Technologies Group,Inc.\0" "Syntax-Brillian\0"
"Silex technology, Inc.\0" "SELEX GALILEO\0" "Silex Inside\0" "SolutionInside\0"
"SHARP TAKAYA ELECTRONIC INDUSTRY CO.,LTD.\0" "Sysmic\0" "SY Electronics Ltd\0" "Stryker Communications\0"
"Sylvania Computer Products\0" "Symicron Computer Communications Ltd.\0" "Synaptics Inc\0" "SYPRO Co Ltd\0"
"Sysgration Ltd\0" "Seyeon Tech Company Ltd\0" "SYVAX Inc\0" "Prime Systems, Inc.\0"
"Shenzhen MTC Co., Ltd\0" "Tandberg\0" "Todos Data System AB\0" "Teles AG\0"
"Toshiba America Info Systems Inc\0" "Tamura Seisakusyo Ltd\0" "Taskit Rechnertechnik GmbH\0" "Teleliaison Inc\0"
"Thales Avionics\0" "Taxan (Europe) Ltd\0" "Triple S Engineering Inc\0" "Turbo Communication, Inc\0"
"Turtle Beach System\0" "Tandon Corporation\0" "Taicom Data Systems Co., Ltd.\0" "Century Corporation\0"
"Televic Conference\0" "Interaction Systems, Inc\0" "Tulip Computers Int'l B.V.\0" "TEAC America Inc\0"
"Technical Concepts Ltd\0" "3Com Corporation\0" "Tecnetics (PTY) Ltd\0" "Thomas-Conrad Corporation\0"
"Thomson Consumer Electronics\0" "Tatung Company of America Inc\0" "Telecom Technology Centre Co. Ltd.\0" "FREEMARS Heavy Industries\0"
"Teradici\0" "Tandberg Data Display AS\0" "Six15 Technologies\0" "Tandem Computer Europe Inc\0"
"3D Perception\0" "Tri-Data Systems Inc\0" "TDT\0" "TDVision Systems, Inc.\0"
"Tandy Electronics\0" "TEAC System Corporation\0" "Tecmar Inc\0" "Tektronix Inc\0"
"Promotion and Display Technology Ltd.\0" "Tencent\0" "TerraTec Electronic GmbH\0" "TETRADYNE CO., LTD.\0"
"Televés, S.A.\0" "Tech Source Inc.\0" "Toshiba Global Commerce Solutions, Inc.\0" "TriGem Computer Inc\0"
"TriGem Computer,Inc.\0" "Torus Systems Ltd\0" "Grass Valley Germany GmbH\0" "TECHNOGYM S.p.A.\0"
"Thundercom Holdings Sdn. Bhd.\0" "Trigem KinfoComm\0" "Technical Illusions Inc.\0" "TIPTEL AG\0"
"OOO Technoinvest\0" "Tixi.Com GmbH\0" "Taiko Electric Works.LTD\0" "Tek Gear\0"
"Teknor Microsystem Inc\0" "TouchKo, Inc.\0" "TimeKeeping Systems, Inc.\0" "Ferrari Electronic GmbH\0"
"Telindus\0" "Zhejiang Tianle Digital Electric Co., Ltd.\0" "Teleforce.,co,ltd\0" "TOSHIBA TELI CORPORATION\0"
"Telelink AG\0" "Thinklogical\0" "Techlogix Networx\0" "Teleste Educational OY\0"
"Dai Telecom S.p.A.\0" "S3 Inc\0" "Telxon Corporation\0" "Truly Semiconductors Ltd.\0"
"Tianma Microelectronics Ltd.\0" "Techmedia Computer Systems Corporation\0" "AT&T Microelectronics\0" "Texas Microsystem\0"
"Time Management, Inc.\0" "Terumo Corporation\0" "Taicom International Inc\0" "Trident Microsystems Ltd\0"
"T-Metrics Inc.\0" "TeamViewer Germany GmbH\0" "Thermotrex Corporation\0" "TNC Industrial Company Ltd\0"
"Invalid Vendor Codename - TNJ\0" "TECNIMAGEN SA\0" "Tennyson Tech Pty Ltd\0" "TOEI Electronics Co., Ltd.\0"
"The OPEN Group\0" "TCL Corporation\0" "Ceton Corporation\0" "TONNA\0"
"Orion Communications Co., Ltd.\0" "Dynabook Inc.\0" "Touchstone Technology\0" "Touch Panel Systems Corporation\0"
"Times (Shanghai) Computer Co., Ltd.\0" "Technology Power Enterprises Inc\0" "Junnila\0" "TOPRE CORPORATION\0"
"Topro Technology Inc\0" "Teleprocessing Systeme GmbH\0" "Thruput Ltd\0" "Top Victory Electronics ( Fujian ) Company Ltd\0"
"Ypoaz Systems Inc\0" "TriTech Microelectronics International\0" "Triumph Board a.s.\0" "Trioc AB\0"
"Trident Microsystem Inc\0" "Tremetrics\0" "Tricord Systems\0" "Royal Information\0"
"Tekram Technology Company Ltd\0" "Datacommunicatie Tron B.V.\0" "TRAPEZE GROUP\0" "Torus Systems Ltd\0"
"Tritec Electronic AG\0" "Aashima Technology B.V.\0" "Trivisio Prototyping GmbH\0" "Trex Enterprises\0"
"Toshiba America Info Systems Inc\0" "Sanyo Electric Company Ltd\0" "TechniSat Digital GmbH\0" "Tottori Sanyo Electric\0"
"Racal-Airtech Software Forge Ltd\0" "The Software Group Ltd\0" "ELAN MICROELECTRONICS CORPORATION\0" "TeleVideo Systems\0"
"Tottori SANYO Electric Co., Ltd.\0" "U.S. Navy\0" "Transtream Inc\0" "TRANSVIDEO\0"
"VRSHOW Technology Limited\0" "TouchSystems\0" "Topson Technology Co., Ltd.\0" "National Semiconductor Japan Ltd\0"
"Telecommunications Techniques Corporation\0" "TTE, Inc.\0" "Trenton Terminals Inc\0" "Totoku Electric Company Ltd\0"
"2-Tel B.V\0" "Toshiba Corporation\0" "Hubei Century Joint Innovation Technology Co.Ltd\0" "TechnoTrend Systemtechnik GmbH\0"
"Taitex Corporation\0" "TRIDELITY Display Solutions GmbH\0" "T+A elektroakustik GmbH\0" "Tut Systems\0"
"Tecnovision\0" "Truevision\0" "Total Vision LTD\0" "Taiwan Video & Monitor Corporation\0"
"TV One Ltd\0" "TV Interactive Corporation\0" "TVS Electronics Limited\0" "TV1 GmbH\0"
"Tidewater Association\0" "Kontron Electronik\0" "Twinhead International Corporation\0" "Easytel oy\0"
"TOWITOKO electronics GmbH\0" "TEKWorx Limited\0" "Trixel Ltd\0" "Texas Insturments\0"
"Textron Defense System\0" "Tyan Computer Corporation\0" "Ultima Associates Pte Ltd\0" "Ungermann-Bass Inc\0"
"Ubinetics Ltd.\0" "Canonical Ltd.\0" "Uniden Corporation\0" "Ultima Electronics Corporation\0"
"Elitegroup Computer Systems Company Ltd\0" "Universal Electronics Inc\0" "Universal Empowering Technologies\0" "UNIGRAF-USA\0"
"UFO Systems Inc\0" "Ugreen Group Ltd.\0" "XOCECO\0" "Uniform Industrial Corporation\0"
"Ueda Japan Radio Co., Ltd.\0" "Ultra Network Tech\0" "United Microelectr Corporation\0" "Umezawa Giken Co.,Ltd\0"
"Universal Multimedia\0" "UltiMachine\0" "Unisys DSD\0" "Unisys Corporation\0"
"Unisys Corporation\0" "Unisys Corporation\0" "Unisys Corporation\0" "Unisys Corporation\0"
"Uniform Industry Corp.\0" "Unisys Corporation\0" "Unisys Corporation\0" "Unitop\0"
"Unisys Corporation\0" "Unisys Corporation\0" "Unicate\0" "UPPI\0"
"Systems Enhancement\0" "Video Computer S.p.A.\0" "Utimaco Safeware AG\0" "U.S. Digital Corporation\0"
"U. S. Electronics Inc.\0" "Universal Scientific Industrial Co., Ltd.\0" "U.S. Robotics Inc\0" "Unicompute Technology Co., Ltd.\0"
"Up to Date Tech\0" "Uniwill Computer Corp.\0" "Vaddio, LLC\0" "VAIO Corporation\0"
"Valence Computing Corporation\0" "Varian Australia Pty Ltd\0" "VADATECH INC\0" "aviica\0"
"VBrick Systems Inc.\0" "Valley Board Ltda\0" "Virtual Computer Corporation\0" "VARCem\0"
"VistaCom Inc\0" "Victor Company of Japan, Limited\0" "Vector Magnetics, LLC\0" "VCONEX\0"
"Victor Data Systems\0" "VDC Display Systems\0" "Vadem\0" "Video & Display Oriented Corporation\0"
"Vidisys GmbH & Company\0" "Viditec, Inc.\0" "Vector Informatik GmbH\0" "Vektrex\0"
"Vestel Elektronik Sanayi ve Ticaret A. S.\0" "VeriFone Inc\0" "Macrocad Development Inc.\0" "VIA Tech Inc\0"
"Tatung UK Ltd\0" "Victron B.V.\0" "Ingram Macrotron Germany\0" "Viking Connectors\0"
"Via Mons Ltd.\0" "Vine Micros Ltd\0" "Zake IP Holdings LLC (3B tech)\0" "Visual Interface, Inc\0"
"Visioneer\0" "Visitech AS\0" "VIZIO, Inc\0" "ValleyBoard Ltda.\0"
"VersaLogic Corporation\0" "Vislink International Ltd\0" "LENOVO BEIJING CO. LTD.\0" "VideoLan Technologies\0"
"Valve Corporation\0" "Vermont Microsystems\0" "Vine Micros Limited\0" "VMware Inc.,\0"
"Vinca Corporation\0" "Venetex Corporation\0" "MaxData Computer AG\0" "Video Products Inc\0"
"Best Buy\0" "VPixx Technologies Inc.\0" "Vision Quest\0" "Virtual Resources Corporation\0"
"VRgineers, Inc.\0" "VRmagic Holding AG\0" "VRstudios, Inc.\0" "Varjo Technologies\0"
"ViewSonic Corporation\0" "3M\0" "VideoServer\0" "Ingram Macrotron\0"
"Vision Systems GmbH\0" "V-Star Electronics Inc.\0" "Videotechnik Breithaupt\0" "VTel Corporation\0"
"Voice Technologies Group Inc\0" "VLSI Tech Inc\0" "Viewteck Co., Ltd.\0" "Vivid Technology Pte Ltd\0"
"Miltope Corporation\0" "VIDEOTRON CORP.\0" "VTech Computers Ltd\0" "VATIV Technologies\0"
"Vestax Corporation\0" "Vutrix (UK) Ltd\0" "VITEC\0" "Vweb Corp.\0"
"Wacom Tech\0" "Wave Access\0" "Invalid Vendor Codename - WAN\0" "Wavephore\0"
"MicroSoftWare\0" "WB Systemtechnik GmbH\0" "Wisecom Inc\0" "Woodwind Communications Systems Inc\0"
"Western Digital\0" "Westinghouse Digital Electronics\0" "WebGear Inc\0" "Winbond Electronics Corporation\0"
"W-DEV\0" "WEY Design AG\0" "Whistle Communications\0" "Innoware Inc\0"
"WIPRO Information Technology Ltd\0" "Wintop Technology Inc\0" "Wipro Infotech\0" "Uni-Take Int'l Inc.\0"
"Wildfire Communications Inc\0" "WOLF Advanced Technology\0" "Weidmuller Interface GmbH & Co. KG\0" "Wolfson Microelectronics Ltd\0"
"Westermo Teleindustri AB\0" "Winmate Communication Inc\0" "WillNet Inc.\0" "Winnov L.P.\0"
"Diebold Nixdorf Systems GmbH\0" "Matsushita Communication Industrial Co., Ltd.\0" "Wearnes Peripherals International (Pte) Ltd\0" "WiNRADiO Communications\0"
"CIS Technology Inc\0" "Wireless And Smart Products Inc.\0" "Wistron Corporation\0" "ACC Microelectronics\0"
"WorkStation Tech\0" "Wearnes Thakral Pte\0" "Restek Electric Company Ltd\0" "Wave Systems Corporation\0"
"WolfVision GmbH\0" "Wipotec Wiege- und Positioniersysteme GmbH\0" "World Wide Video, Inc.\0" "Woxter Technology Co. Ltd\0"
"WyreStorm Technologies LLC\0" "Wyse Technology\0" "Wooyoung Image & Information Co.,Ltd.\0" "XAC Automation Corp\0"
"Alpha Data\0" "XDM Ltd.\0" "Invalid Vendor Codename - XER\0" "Extreme Engineering Solutions, Inc.\0"
"Jan Strapko - FOTO\0" "EXFO Electro Optical Engineering\0" "Xinex Networks Inc\0" "Xiotech Corporation\0"
"Xirocm Inc\0" "Xitel Pty ltd\0" "Xilinx, Inc.\0" "Xiaomi Corporation\0"
"C3PO S.L.\0" "XN Technologies, Inc.\0" "Invalid Vendor Codename - XOC\0" "SHANGHAI SVA-DAV ELECTRONICS CO., LTD\0"
"Xircom Inc\0" "XORO ELECTRONICS (CHENGDU) LIMITED\0" "Xscreen AS\0" "XS Technologies Inc\0"
"XSYS\0" "Icuiti Corporation\0" "X2E GmbH\0" "Crystal Computer\0"
"X-10 (USA) Inc\0" "Xycotec Computer GmbH\0" "Shenzhen Zhuona Technology Co., Ltd.\0" "Y-E Data Inc\0"
"Yokogawa Electric Corporation\0" "Exacom SA\0" "Yamaha Corporation\0" "American Biometric Company\0"
"Zandar Technologies plc\0" "Zefiro Acoustics\0" "ZeeVee, Inc.\0" "Zebra Technologies International, LLC\0"
"Zebax Technologies\0" "ZeitControl cardsystems GmbH\0" "Zenith Data Systems\0" "ZENIC Inc.\0"
"Zenith Data Systems\0" "Nationz Technologies Inc.\0" "HangZhou ZMCHIVIN\0" "Zalman Tech Co., Ltd.\0"
"Z Microsystems\0" "Zetinet Inc\0" "Znyx Adv. Systems\0" "Zowie Intertainment, Inc\0"
"Zoran Corporation\0" "Zenith Data Systems\0" "ZyDAS Technology Corporation\0" "ZTE Corporation\0"
"Zoom Telephonics Inc\0" "ZT Group Int'l Inc.\0" "Z3 Technology\0" "Shenzhen Zowee Technology Co., LTD\0"
"Zydacron Inc\0" "Zypcom Inc\0" "Zytex Computers\0" "Zyxel\0"
"Boca Research Inc\0";
const char *get_pnp_manufacturer(const char code[static 3]) {
	uint32_t id = ((code[0] & 0x1f) << 10) | ((code[1] & 0x1f) << 5) | (code[2] & 0x1f);
	size_t lo = 0, hi = sizeof(wyo_pnp_ids) / sizeof(wyo_pnp_ids[0]);
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (wyo_pnp_ids[mid] < id) lo = mid + 1;
		else if (wyo_pnp_ids[mid] > id) hi = mid;
		else return wyo_pnp_names + wyo_pnp_offsets[mid];
	}
	return NULL;
}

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
		// Fall through to PEN instead of aborting the compositor.
	default:
		return WLR_TABLET_TOOL_TYPE_PEN;
	}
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

/* Alpha modifier, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define ALPHA_MODIFIER_VERSION 1

struct wlr_alpha_modifier_surface_v1 {
	struct wl_resource *resource;
	struct wyo_surface *surface;
	struct wlr_addon addon;
	struct wyo_surface_synced synced;
	struct wlr_alpha_modifier_surface_v1_state pending, current;
};

static const struct wp_alpha_modifier_surface_v1_interface surface_impl_amod;

// Returns NULL if the wl_surface was destroyed
static struct wlr_alpha_modifier_surface_v1 *surface_from_resource_amod(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wp_alpha_modifier_surface_v1_interface,
		&surface_impl_amod));
	return wl_resource_get_user_data(resource);
}

static void surface_destroy_amod(struct wlr_alpha_modifier_surface_v1 *surface) {
	if (surface == NULL) {
		return;
	}
	wyo_surface_synced_finish(&surface->synced);
	wyo_addon_finish(&surface->addon);
	wl_resource_set_user_data(surface->resource, NULL);
	free(surface);
}

static void surface_handle_resource_destroy_amod(struct wl_resource *resource) {
	struct wlr_alpha_modifier_surface_v1 *surface = surface_from_resource_amod(resource);
	surface_destroy_amod(surface);
}

static void surface_handle_destroy_amod(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void surface_handle_set_multiplier_amod(struct wl_client *client,
		struct wl_resource *resource, uint32_t multiplier) {
	struct wlr_alpha_modifier_surface_v1 *surface = surface_from_resource_amod(resource);
	if (surface == NULL) {
		wl_resource_post_error(resource,
			WP_ALPHA_MODIFIER_SURFACE_V1_ERROR_NO_SURFACE,
			"The wl_surface object has been destroyed");
		return;
	}
	surface->pending.multiplier = (double)multiplier / UINT32_MAX;
}

static const struct wp_alpha_modifier_surface_v1_interface surface_impl_amod = {
	.destroy = surface_handle_destroy_amod,
	.set_multiplier = surface_handle_set_multiplier_amod,
};

static void surface_synced_init_state_amod(void *_state) {
	struct wlr_alpha_modifier_surface_v1_state *state = _state;
	state->multiplier = 1;
}

static const struct wyo_surface_synced_impl surface_synced_impl_amod = {
	.state_size = sizeof(struct wlr_alpha_modifier_surface_v1_state),
	.init_state = surface_synced_init_state_amod,
};

static void surface_addon_destroy_amod(struct wlr_addon *addon) {
	struct wlr_alpha_modifier_surface_v1 *surface = wl_container_of(addon, surface, addon);
	surface_destroy_amod(surface);
}

static const struct wlr_addon_interface surface_addon_impl_amod = {
	.name = "wp_alpha_modifier_surface_v1",
	.destroy = surface_addon_destroy_amod,
};

static struct wlr_alpha_modifier_surface_v1 *surface_from_wlr_surface_amod(
		struct wyo_surface *wlr_surface) {
	struct wlr_addon *addon = wyo_addon_find(&wlr_surface->addons, NULL, &surface_addon_impl_amod);
	if (addon == NULL) {
		return NULL;
	}
	struct wlr_alpha_modifier_surface_v1 *surface = wl_container_of(addon, surface, addon);
	return surface;
}

static void manager_handle_destroy_amod(struct wl_client *client, struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void manager_handle_get_surface_amod(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id,
		struct wl_resource *surface_resource) {
	struct wyo_surface *wlr_surface = wyo_surface_from_resource(surface_resource);

	if (surface_from_wlr_surface_amod(wlr_surface) != NULL) {
		wl_resource_post_error(manager_resource,
			WP_ALPHA_MODIFIER_V1_ERROR_ALREADY_CONSTRUCTED,
			"The wl_surface object already has a wp_alpha_modifier_surface_v1 object");
		return;
	}

	struct wlr_alpha_modifier_surface_v1 *surface = calloc(1, sizeof(*surface));
	if (surface == NULL) {
		wl_resource_post_no_memory(manager_resource);
		return;
	}

	if (!wyo_surface_synced_init(&surface->synced, wlr_surface,
			&surface_synced_impl_amod, &surface->pending, &surface->current)) {
		free(surface);
		wl_resource_post_no_memory(manager_resource);
		return;
	}

	uint32_t version = wl_resource_get_version(manager_resource);
	surface->resource = wl_resource_create(client,
		&wp_alpha_modifier_surface_v1_interface, version, id);
	if (surface->resource == NULL) {
		wyo_surface_synced_finish(&surface->synced);
		free(surface);
		wl_resource_post_no_memory(manager_resource);
		return;
	}
	wl_resource_set_implementation(surface->resource, &surface_impl_amod,
		surface, surface_handle_resource_destroy_amod);

	surface->surface = wlr_surface;
	wyo_addon_init(&surface->addon, &wlr_surface->addons, NULL, &surface_addon_impl_amod);
}

static const struct wp_alpha_modifier_v1_interface manager_impl_amod = {
	.destroy = manager_handle_destroy_amod,
	.get_surface = manager_handle_get_surface_amod,
};

static void manager_bind_amod(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wl_resource *resource = wl_resource_create(client,
		&wp_alpha_modifier_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &manager_impl_amod, NULL, NULL);
}

static void handle_display_destroy_amod(struct wl_listener *listener, void *data) {
	struct wlr_alpha_modifier_v1 *manager = wl_container_of(listener, manager, display_destroy);
	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

struct wlr_alpha_modifier_v1 *wyo_alpha_modifier_v1_create(struct wl_display *display) {
	struct wlr_alpha_modifier_v1 *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		return NULL;
	}

	manager->global = wl_global_create(display, &wp_alpha_modifier_v1_interface,
		ALPHA_MODIFIER_VERSION, NULL, manager_bind_amod);
	if (manager->global == NULL) {
		free(manager);
		return NULL;
	}

	manager->display_destroy.notify = handle_display_destroy_amod;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

const struct wlr_alpha_modifier_surface_v1_state *wyo_alpha_modifier_v1_get_surface_state(
		struct wyo_surface *wlr_surface) {
	struct wlr_alpha_modifier_surface_v1 *surface = surface_from_wlr_surface_amod(wlr_surface);
	if (surface == NULL) {
		return NULL;
	}
	return &surface->current;
}

#pragma GCC diagnostic pop

/* Color representation, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"


static bool memdup_crep(void **dst, const void *src, size_t n) {
	void *p = malloc(n ? n : 1);
	if (!p) return false;
	memcpy(p, src, n);
	*dst = p;
	return true;
}
#define WP_COLOR_REPRESENTATION_VERSION 1

enum wlr_alpha_mode wlr_color_representation_v1_alpha_mode_to_wlr(
		enum wp_color_representation_surface_v1_alpha_mode wp_val) {
	switch (wp_val) {
	case WP_COLOR_REPRESENTATION_SURFACE_V1_ALPHA_MODE_PREMULTIPLIED_ELECTRICAL:
		return WLR_COLOR_ALPHA_MODE_PREMULTIPLIED_ELECTRICAL;
	case WP_COLOR_REPRESENTATION_SURFACE_V1_ALPHA_MODE_PREMULTIPLIED_OPTICAL:
		return WLR_COLOR_ALPHA_MODE_PREMULTIPLIED_OPTICAL;
	case WP_COLOR_REPRESENTATION_SURFACE_V1_ALPHA_MODE_STRAIGHT:
		return WLR_COLOR_ALPHA_MODE_STRAIGHT;
	}
	abort(); // unreachable
}





enum wlr_color_chroma_location wyo_color_representation_v1_chroma_location_to_wlr(
		enum wp_color_representation_surface_v1_chroma_location wp_val) {
	switch (wp_val) {
	case WP_COLOR_REPRESENTATION_SURFACE_V1_CHROMA_LOCATION_TYPE_0:
		return WLR_COLOR_CHROMA_LOCATION_TYPE0;
	case WP_COLOR_REPRESENTATION_SURFACE_V1_CHROMA_LOCATION_TYPE_1:
		return WLR_COLOR_CHROMA_LOCATION_TYPE1;
	case WP_COLOR_REPRESENTATION_SURFACE_V1_CHROMA_LOCATION_TYPE_2:
		return WLR_COLOR_CHROMA_LOCATION_TYPE2;
	case WP_COLOR_REPRESENTATION_SURFACE_V1_CHROMA_LOCATION_TYPE_3:
		return WLR_COLOR_CHROMA_LOCATION_TYPE3;
	case WP_COLOR_REPRESENTATION_SURFACE_V1_CHROMA_LOCATION_TYPE_4:
		return WLR_COLOR_CHROMA_LOCATION_TYPE4;
	case WP_COLOR_REPRESENTATION_SURFACE_V1_CHROMA_LOCATION_TYPE_5:
		return WLR_COLOR_CHROMA_LOCATION_TYPE5;
	}
	abort(); // unreachable
}

struct wlr_color_representation_v1 {
	struct wl_resource *resource;
	struct wyo_surface *surface;

	struct wlr_color_representation_manager_v1 *manager;

	// Associate the wlr_color_representation_v1 with a wlr_surface
	struct wlr_addon addon;

	struct wyo_surface_synced synced;
	struct wlr_color_representation_v1_surface_state pending, current;
};

static const struct wp_color_representation_surface_v1_interface color_repr_impl_crep;

static struct wlr_color_representation_v1 *color_repr_from_resource_crep(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&wp_color_representation_surface_v1_interface,
		&color_repr_impl_crep));
	return wl_resource_get_user_data(resource);
}

static void color_repr_handle_destroy_crep(struct wl_client *client,
		struct wl_resource *resource) {
	// Actual destroying is done by the resource-destroy handler
	wl_resource_destroy(resource);
}

static void color_repr_handle_set_alpha_mode_crep(struct wl_client *client,
		struct wl_resource *resource, uint32_t alpha_mode) {
	struct wlr_color_representation_v1 *color_repr =
		color_repr_from_resource_crep(resource);
	if (color_repr == NULL) {
		wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_INERT,
			"Associated surface has been destroyed, object is inert");
		return;
	}

	bool found = false;
	for (size_t i = 0; i < color_repr->manager->supported_alpha_modes_len; i++) {
		if (color_repr->manager->supported_alpha_modes[i] == alpha_mode) {
			found = true;
			break;
		}
	}
	if (!found) {
		wl_resource_post_error(resource,
			WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_ALPHA_MODE,
			"Unsupported alpha mode");
		return;
	}

	color_repr->pending.alpha_mode = alpha_mode;
}

static void color_repr_handle_set_coefficients_and_range_crep(struct wl_client *client,
		struct wl_resource *resource, uint32_t coefficients,
		uint32_t range) {
	struct wlr_color_representation_v1 *color_repr =
		color_repr_from_resource_crep(resource);
	if (color_repr == NULL) {
		wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_INERT,
			"Associated surface has been destroyed, object is inert");
		return;
	}

	bool found = false;
	for (size_t i = 0; i < color_repr->manager->supported_coeffs_and_ranges_len; i++) {
		struct wlr_color_representation_v1_coeffs_and_range *supported =
			&color_repr->manager->supported_coeffs_and_ranges[i];
		if (supported->coeffs == coefficients && supported->range == range) {
			found = true;
			break;
		}
	}
	if (!found) {
		wl_resource_post_error(resource,
			WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_COEFFICIENTS,
			"Unsupported coefficients/range pair");
		return;
	}

	color_repr->pending.coefficients = coefficients;
	color_repr->pending.range = range;
}

static void color_repr_handle_set_chroma_location_crep(struct wl_client *client,
		struct wl_resource *resource, uint32_t chroma_location) {
	struct wlr_color_representation_v1 *color_repr =
		color_repr_from_resource_crep(resource);
	if (color_repr == NULL) {
		wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_INERT,
			"Associated surface has been destroyed, object is inert");
		return;
	}

	uint32_t version = wl_resource_get_version(resource);
	if (!wp_color_representation_surface_v1_chroma_location_is_valid(
			version, chroma_location)) {
		wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_CHROMA_LOCATION,
			"Chroma location is not a valid enum value");
		return;
	}

	// In this protocol there's no concept of supported chroma locations
	// from a client point-of-view. The compositor should just ignore any
	// chroma locations it doesn't know what to do with.

	color_repr->pending.chroma_location = chroma_location;
}

static const struct wp_color_representation_surface_v1_interface color_repr_impl_crep = {
	.destroy = color_repr_handle_destroy_crep,
	.set_alpha_mode = color_repr_handle_set_alpha_mode_crep,
	.set_coefficients_and_range = color_repr_handle_set_coefficients_and_range_crep,
	.set_chroma_location = color_repr_handle_set_chroma_location_crep,
};

static void color_repr_destroy_crep(struct wlr_color_representation_v1 *color_repr) {
	if (color_repr == NULL) {
		return;
	}
	wyo_surface_synced_finish(&color_repr->synced);
	wyo_addon_finish(&color_repr->addon);
	wl_resource_set_user_data(color_repr->resource, NULL);
	free(color_repr);
}

static void color_repr_addon_destroy_crep(struct wlr_addon *addon) {
	struct wlr_color_representation_v1 *color_repr =
		wl_container_of(addon, color_repr, addon);
	color_repr_destroy_crep(color_repr);
}

static const struct wlr_addon_interface surface_addon_impl_crep = {
	.name = "wlr_color_representation_v1",
	.destroy = color_repr_addon_destroy_crep,
};

static void color_repr_handle_resource_destroy_crep(struct wl_resource *resource) {
	struct wlr_color_representation_v1 *color_repr =
		color_repr_from_resource_crep(resource);
	color_repr_destroy_crep(color_repr);
}

static void color_repr_manager_handle_destroy_crep(struct wl_client *client,
		struct wl_resource *resource) {
	// Actual destroying is done by the resource-destroy handler
	wl_resource_destroy(resource);
}

static void surface_synced_commit_crep(struct wyo_surface_synced *synced) {
	struct wlr_color_representation_v1 *color_repr = wl_container_of(synced, color_repr, synced);

	if (color_repr->current.coefficients == 0 && color_repr->current.range == 0) {
		return;
	}

	uint32_t drm_format = DRM_FORMAT_INVALID;
	if (color_repr->surface->buffer){
		drm_format = buffer_get_drm_format(&color_repr->surface->buffer->base);
	}
	if (drm_format == DRM_FORMAT_INVALID) {
		return;
	}
	bool is_ycbcr = pixel_format_is_ycbcr(drm_format);

	bool is_identity_full =
		color_repr->current.coefficients == WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_IDENTITY &&
		color_repr->current.range == WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_FULL;

	if (is_ycbcr) {
		if (is_identity_full) {
			wl_resource_post_error(color_repr->resource,
				WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_PIXEL_FORMAT,
				"unexpected encoding/range for yuv");
		}
	} else /* rgb */ {
		if (!is_identity_full) {
			wl_resource_post_error(color_repr->resource,
				WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_PIXEL_FORMAT,
				"unexpected encoding/range for rgb");
		}
	}
}

static const struct wyo_surface_synced_impl surface_synced_impl_crep = {
	.state_size = sizeof(struct wlr_color_representation_v1_surface_state),
	.commit = surface_synced_commit_crep
};

static struct wlr_color_representation_v1 *color_repr_from_surface_crep(
		struct wyo_surface *surface) {
	struct wlr_addon *addon = wyo_addon_find(&surface->addons, NULL, &surface_addon_impl_crep);
	if (addon == NULL) {
		return NULL;
	}
	struct wlr_color_representation_v1 *color_repr = wl_container_of(addon, color_repr, addon);
	return color_repr;
}

static const struct wp_color_representation_manager_v1_interface color_repr_manager_impl_crep;

static struct wlr_color_representation_manager_v1 *manager_from_resource_crep(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&wp_color_representation_manager_v1_interface,
		&color_repr_manager_impl_crep));
	return wl_resource_get_user_data(resource);
}

static void color_repr_manager_handle_get_surface_crep(struct wl_client *client,
		struct wl_resource *manager_resource,
		uint32_t color_repr_id,
		struct wl_resource *surface_resource) {
	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);

	// Check if there's already a color-representation attached to
	// this surface
	if (color_repr_from_surface_crep(surface) != NULL) {
		wl_resource_post_error(manager_resource,
			WP_COLOR_REPRESENTATION_MANAGER_V1_ERROR_SURFACE_EXISTS,
			"wp_color_representation_surface_v1 already exists for this surface");
		return;
	}

	struct wlr_color_representation_v1 *color_repr = calloc(1, sizeof(*color_repr));
	if (!color_repr) {
		wl_resource_post_no_memory(manager_resource);
		return;
	}

	color_repr->manager = manager_from_resource_crep(manager_resource);
	color_repr->surface = surface;

	if (!wyo_surface_synced_init(&color_repr->synced, surface,
			&surface_synced_impl_crep, &color_repr->pending, &color_repr->current)) {
		free(color_repr);
		wl_resource_post_no_memory(manager_resource);
		return;
	}

	uint32_t version = wl_resource_get_version(manager_resource);
	color_repr->resource = wl_resource_create(client,
		&wp_color_representation_surface_v1_interface, version, color_repr_id);
	if (color_repr->resource == NULL) {
		wyo_surface_synced_finish(&color_repr->synced);
		free(color_repr);
		wl_resource_post_no_memory(manager_resource);
		return;
	}
	wl_resource_set_implementation(color_repr->resource,
		&color_repr_impl_crep, color_repr, color_repr_handle_resource_destroy_crep);

	wyo_addon_init(&color_repr->addon, &surface->addons, NULL, &surface_addon_impl_crep);
}

static const struct wp_color_representation_manager_v1_interface color_repr_manager_impl_crep = {
	.destroy = color_repr_manager_handle_destroy_crep,
	.get_surface = color_repr_manager_handle_get_surface_crep,
};

static void send_supported_crep(struct wlr_color_representation_manager_v1 *manager,
		struct wl_resource *resource) {
	for (size_t i = 0; i < manager->supported_alpha_modes_len; i++) {
		wp_color_representation_manager_v1_send_supported_alpha_mode(
			resource, manager->supported_alpha_modes[i]);
	}

	for (size_t i = 0; i < manager->supported_coeffs_and_ranges_len; i++) {
		struct wlr_color_representation_v1_coeffs_and_range *supported =
			&manager->supported_coeffs_and_ranges[i];
		wp_color_representation_manager_v1_send_supported_coefficients_and_ranges(
			resource, supported->coeffs, supported->range);
	}

	// Note that there is no event for supported chroma locations in the
	// v1 protocol.

	wp_color_representation_manager_v1_send_done(resource);
}

static void manager_bind_crep(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_color_representation_manager_v1 *manager = data;

	struct wl_resource *resource = wl_resource_create(client,
		&wp_color_representation_manager_v1_interface,
		version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &color_repr_manager_impl_crep, manager, NULL);

	send_supported_crep(manager, resource);
}

static void handle_display_destroy_crep(struct wl_listener *listener, void *data) {
	struct wlr_color_representation_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);

	wl_signal_emit_mutable(&manager->events.destroy, NULL);

	assert(wl_list_empty(&manager->events.destroy.listener_list));

	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager->supported_alpha_modes);
	free(manager->supported_coeffs_and_ranges);
	free(manager);
}

struct wlr_color_representation_manager_v1 *wyo_color_representation_manager_v1_create(
		struct wl_display *display, uint32_t version,
		const struct wlr_color_representation_v1_options *options) {
	assert(version <= WP_COLOR_REPRESENTATION_VERSION);

	struct wlr_color_representation_manager_v1 *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		return NULL;
	}

	bool ok = true;
	ok &= memdup_crep((void **)&manager->supported_alpha_modes,
		options->supported_alpha_modes,
		sizeof(options->supported_alpha_modes[0]) * options->supported_alpha_modes_len);
	manager->supported_alpha_modes_len = options->supported_alpha_modes_len;
	ok &= memdup_crep((void **)&manager->supported_coeffs_and_ranges,
		options->supported_coeffs_and_ranges,
		sizeof(options->supported_coeffs_and_ranges[0]) * options->supported_coeffs_and_ranges_len);
	manager->supported_coeffs_and_ranges_len = options->supported_coeffs_and_ranges_len;
	if (!ok) {
		goto err_options;
	}

	manager->global = wl_global_create(display,
		&wp_color_representation_manager_v1_interface,
		version, manager, manager_bind_crep);
	if (manager->global == NULL) {
		goto err_options;
	}

	wl_signal_init(&manager->events.destroy);

	manager->display_destroy.notify = handle_display_destroy_crep;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;

err_options:
	free(manager->supported_alpha_modes);
	free(manager->supported_coeffs_and_ranges);
	free(manager);
	return NULL;
}

static const enum wp_color_representation_surface_v1_coefficients coefficients[] = {
	WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_IDENTITY,
	WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT709,
	WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_FCC,
	WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT601,
	WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_SMPTE240,
	WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT2020,
	WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT2020_CL,
	WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_ICTCP,
};

#define COEFFICIENTS_LEN (sizeof(coefficients) / sizeof(coefficients[0]))

static const enum wp_color_representation_surface_v1_range ranges[] = {
	WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_LIMITED,
	WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_FULL,
};

#define RANGES_LEN (sizeof(ranges) / sizeof(ranges[0]))

struct wlr_color_representation_manager_v1 *wyo_color_representation_manager_v1_create_with_renderer(
		struct wl_display *display, uint32_t version, struct wlr_renderer *renderer) {
	const enum wp_color_representation_surface_v1_alpha_mode alpha_modes[] = {
		WP_COLOR_REPRESENTATION_SURFACE_V1_ALPHA_MODE_PREMULTIPLIED_ELECTRICAL,
	};

	struct wlr_color_representation_v1_coeffs_and_range coeffs_and_ranges[COEFFICIENTS_LEN * RANGES_LEN];
	size_t coeffs_and_ranges_len = 0;
	coeffs_and_ranges[coeffs_and_ranges_len++] = (struct wlr_color_representation_v1_coeffs_and_range){
		.coeffs = WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_IDENTITY,
		.range = WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_FULL,
	};
	for (size_t i = 0; i < COEFFICIENTS_LEN; i++) {
		enum wp_color_representation_surface_v1_coefficients coeffs = coefficients[i];
		enum wlr_color_encoding enc = wyo_color_representation_v1_color_encoding_to_wlr(coeffs);
		if (!(renderer->color_encodings & enc)) {
			continue;
		}
		for (size_t j = 0; j < RANGES_LEN; j++) {
			coeffs_and_ranges[coeffs_and_ranges_len] = (struct wlr_color_representation_v1_coeffs_and_range){
				.coeffs = coeffs,
				.range = ranges[j],
			};
			coeffs_and_ranges_len++;
		}
	}

	const struct wlr_color_representation_v1_options options = {
		.supported_alpha_modes = alpha_modes,
		.supported_alpha_modes_len = sizeof(alpha_modes) / sizeof(alpha_modes[0]),
		.supported_coeffs_and_ranges = coeffs_and_ranges,
		.supported_coeffs_and_ranges_len = coeffs_and_ranges_len,
	};
	return wyo_color_representation_manager_v1_create(display, version, &options);
}

const struct wlr_color_representation_v1_surface_state *wyo_color_representation_v1_get_surface_state(
		struct wyo_surface *surface) {
	struct wlr_color_representation_v1 *color_repr = color_repr_from_surface_crep(surface);
	if (color_repr == NULL) {
		return NULL;
	}
	return &color_repr->current;
}

#pragma GCC diagnostic pop

/* linux-drm-syncobj-v1, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"


/* linux-drm-syncobj-v1 needs eventfd support detection (see
 * check_syncobj_eventfd_syncobj below). */
#include <sys/eventfd.h>
#define HAVE_EVENTFD 1
#define HAVE_LINUX_SYNC_FILE 1
#define LINUX_DRM_SYNCOBJ_V1_VERSION 1

struct wlr_linux_drm_syncobj_surface_v1 {
	struct wl_resource *resource;
	struct wyo_surface *surface;
	struct wlr_linux_drm_syncobj_surface_v1_state pending, current;

	struct wlr_addon addon;
	struct wyo_surface_synced synced;

	struct wl_listener client_commit;
};

struct wlr_linux_drm_syncobj_surface_v1_commit {
	struct wyo_surface *surface;
	struct wlr_drm_syncobj_timeline_waiter waiter;
	uint32_t cached_seq;

	struct wl_listener surface_destroy_syncobj;
};

static const struct wp_linux_drm_syncobj_manager_v1_interface manager_impl_syncobj;
static const struct wp_linux_drm_syncobj_timeline_v1_interface timeline_impl_syncobj;
static const struct wp_linux_drm_syncobj_surface_v1_interface surface_impl_syncobj;

static struct wlr_linux_drm_syncobj_manager_v1 *manager_from_resource_syncobj(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&wp_linux_drm_syncobj_manager_v1_interface, &manager_impl_syncobj));
	return wl_resource_get_user_data(resource);
}

static struct wlr_drm_syncobj_timeline *timeline_from_resource_syncobj(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&wp_linux_drm_syncobj_timeline_v1_interface, &timeline_impl_syncobj));
	return wl_resource_get_user_data(resource);
}

// Returns NULL if the syncobj surface is inert
static struct wlr_linux_drm_syncobj_surface_v1 *surface_from_resource_syncobj(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&wp_linux_drm_syncobj_surface_v1_interface, &surface_impl_syncobj));
	return wl_resource_get_user_data(resource);
}

static void timeline_handle_resource_destroy_syncobj(struct wl_resource *resource) {
	struct wlr_drm_syncobj_timeline *timeline = timeline_from_resource_syncobj(resource);
	wyo_drm_syncobj_timeline_unref(timeline);
}

static void timeline_handle_destroy_syncobj(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wp_linux_drm_syncobj_timeline_v1_interface timeline_impl_syncobj = {
	.destroy = timeline_handle_destroy_syncobj,
};

static void surface_destroy_syncobj(struct wlr_linux_drm_syncobj_surface_v1 *surface) {
	if (surface == NULL) {
		return;
	}
	wl_list_remove(&surface->client_commit.link);
	wyo_addon_finish(&surface->addon);
	wyo_surface_synced_finish(&surface->synced);
	wl_resource_set_user_data(surface->resource, NULL);
	free(surface);
}

static void surface_handle_destroy_syncobj(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void surface_handle_set_acquire_point_syncobj(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *timeline_resource,
		uint32_t point_hi, uint32_t point_lo) {
	struct wlr_linux_drm_syncobj_surface_v1 *surface =
		surface_from_resource_syncobj(resource);
	if (surface == NULL) {
		wl_resource_post_error(resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_SURFACE,
			"The surface has been destroyed");
		return;
	}

	struct wlr_drm_syncobj_timeline *timeline =
		timeline_from_resource_syncobj(timeline_resource);
	uint64_t point = (uint64_t)point_hi << 32 | point_lo;

	wyo_drm_syncobj_timeline_unref(surface->pending.acquire_timeline);
	surface->pending.acquire_timeline = wyo_drm_syncobj_timeline_ref(timeline);
	surface->pending.acquire_point = point;
}

static void surface_handle_set_release_point_syncobj(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *timeline_resource,
		uint32_t point_hi, uint32_t point_lo) {
	struct wlr_linux_drm_syncobj_surface_v1 *surface =
		surface_from_resource_syncobj(resource);
	if (surface == NULL) {
		wl_resource_post_error(resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_SURFACE,
			"The surface has been destroyed");
		return;
	}

	struct wlr_drm_syncobj_timeline *timeline =
		timeline_from_resource_syncobj(timeline_resource);
	uint64_t point = (uint64_t)point_hi << 32 | point_lo;

	wyo_drm_syncobj_timeline_unref(surface->pending.release_timeline);
	surface->pending.release_timeline = wyo_drm_syncobj_timeline_ref(timeline);
	surface->pending.release_point = point;
}

static const struct wp_linux_drm_syncobj_surface_v1_interface surface_impl_syncobj = {
	.destroy = surface_handle_destroy_syncobj,
	.set_acquire_point = surface_handle_set_acquire_point_syncobj,
	.set_release_point = surface_handle_set_release_point_syncobj,
};

static void surface_handle_resource_destroy_syncobj(struct wl_resource *resource) {
	struct wlr_linux_drm_syncobj_surface_v1 *surface =
		surface_from_resource_syncobj(resource);
	surface_destroy_syncobj(surface);
}

static void surface_addon_handle_surface_destroy_syncobj(struct wlr_addon *addon) {
	struct wlr_linux_drm_syncobj_surface_v1 *surface =
		wl_container_of(addon, surface, addon);
	surface_destroy_syncobj(surface);
}

static const struct wlr_addon_interface surface_addon_impl_syncobj = {
	.name = "wp_linux_drm_syncobj_surface_v1",
	.destroy = surface_addon_handle_surface_destroy_syncobj,
};

static void surface_synced_finish_state_syncobj(void *_state) {
	struct wlr_linux_drm_syncobj_surface_v1_state *state = _state;
	wyo_drm_syncobj_timeline_unref(state->acquire_timeline);
	wyo_drm_syncobj_timeline_unref(state->release_timeline);
	wyo_drm_syncobj_merger_unref(state->release_merger);
}

static void surface_synced_move_state_syncobj(void *_dst, void *_src) {
	struct wlr_linux_drm_syncobj_surface_v1_state *dst = _dst, *src = _src;
	if (src->acquire_timeline == NULL) {
		// ignore commits that did not attach a buffer
		return;
	}
	surface_synced_finish_state_syncobj(dst);
	*dst = *src;
	dst->committed = true;
	*src = (struct wlr_linux_drm_syncobj_surface_v1_state){0};
}

static void surface_synced_commit_syncobj(struct wyo_surface_synced *synced) {
	struct wlr_linux_drm_syncobj_surface_v1 *surface = wl_container_of(synced, surface, synced);

	if (!surface->current.committed) {
		return;
	}

	surface->current.release_merger = wyo_drm_syncobj_merger_create(
		surface->current.release_timeline, surface->current.release_point);
	surface->current.committed = false;
}


static const struct wyo_surface_synced_impl surface_synced_impl_syncobj = {
	.state_size = sizeof(struct wlr_linux_drm_syncobj_surface_v1_state),
	.finish_state = surface_synced_finish_state_syncobj,
	.move_state = surface_synced_move_state_syncobj,
	.commit = surface_synced_commit_syncobj,
};

static void manager_handle_destroy_syncobj(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static struct wlr_linux_drm_syncobj_surface_v1 *surface_from_wlr_surface_syncobj(
		struct wyo_surface *wlr_surface) {
	struct wlr_addon *addon =
		wyo_addon_find(&wlr_surface->addons, NULL, &surface_addon_impl_syncobj);
	if (addon == NULL) {
		return NULL;
	}
	struct wlr_linux_drm_syncobj_surface_v1 *surface =
		wl_container_of(addon, surface, addon);
	return surface;
}

static void surface_commit_destroy_syncobj(struct wlr_linux_drm_syncobj_surface_v1_commit *commit) {
	wyo_surface_unlock_cached(commit->surface, commit->cached_seq);
	wl_list_remove(&commit->surface_destroy_syncobj.link);
	wyo_drm_syncobj_timeline_waiter_finish(&commit->waiter);
	free(commit);
}

static void surface_commit_handle_waiter_ready_syncobj(struct wlr_drm_syncobj_timeline_waiter *waiter) {
	struct wlr_linux_drm_syncobj_surface_v1_commit *commit =
		wl_container_of(waiter, commit, waiter);
	surface_commit_destroy_syncobj(commit);
}

static void surface_commit_handle_surface_destroy_syncobj(struct wl_listener *listener,
		void *data) {
	struct wlr_linux_drm_syncobj_surface_v1_commit *commit =
		wl_container_of(listener, commit, surface_destroy_syncobj);
	surface_commit_destroy_syncobj(commit);
}

// Block the surface commit until the fence materializes
static bool lock_surface_commit_syncobj(struct wlr_linux_drm_syncobj_surface_v1 *surface,
		struct wlr_drm_syncobj_timeline *timeline, uint64_t point) {
	uint32_t flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE;

	bool already_materialized = false;
	if (!wyo_drm_syncobj_timeline_check(timeline, point, flags, &already_materialized)) {
		return false;
	} else if (already_materialized) {
		return true;
	}

	struct wlr_linux_drm_syncobj_surface_v1_commit *commit = calloc(1, sizeof(*commit));
	if (commit == NULL) {
		return false;
	}

	struct wl_client *client = wl_resource_get_client(surface->resource);
	struct wl_display *display = wl_client_get_display(client);
	struct wl_event_loop *loop = wl_display_get_event_loop(display);
	if (!wyo_drm_syncobj_timeline_waiter_init(&commit->waiter, timeline, point,
			flags, loop, surface_commit_handle_waiter_ready_syncobj)) {
		free(commit);
		return false;
	}

	commit->surface = surface->surface;
	commit->cached_seq = wyo_surface_lock_pending(surface->surface);

	commit->surface_destroy_syncobj.notify = surface_commit_handle_surface_destroy_syncobj;
	wl_signal_add(&surface->surface->events.destroy, &commit->surface_destroy_syncobj);

	return true;
}

static void surface_handle_client_commit_syncobj(struct wl_listener *listener,
		void *data) {
	struct wlr_linux_drm_syncobj_surface_v1 *surface =
		wl_container_of(listener, surface, client_commit);

	if (surface->pending.acquire_timeline != NULL &&
			surface->surface->pending.buffer == NULL) {
		wyo_surface_reject_pending(surface->surface, surface->resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_BUFFER,
			"Acquire point set but no buffer attached");
		return;
	}
	if (surface->pending.release_timeline != NULL &&
			surface->surface->pending.buffer == NULL) {
		wyo_surface_reject_pending(surface->surface, surface->resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_BUFFER,
			"Release point set but no buffer attached");
		return;
	}

	if (surface->pending.acquire_timeline == NULL &&
			surface->surface->pending.buffer != NULL) {
		wyo_surface_reject_pending(surface->surface, surface->resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_ACQUIRE_POINT,
			"Buffer attached but no acquire point set");
		return;
	}
	if (surface->pending.release_timeline == NULL &&
			surface->surface->pending.buffer != NULL) {
		wyo_surface_reject_pending(surface->surface, surface->resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_RELEASE_POINT,
			"Buffer attached but no release point set");
		return;
	}

	if (surface->pending.acquire_timeline != NULL &&
			surface->pending.release_timeline != NULL &&
			surface->pending.acquire_timeline == surface->pending.release_timeline &&
			surface->pending.acquire_point >= surface->pending.release_point) {
		wyo_surface_reject_pending(surface->surface, surface->resource,
			WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_CONFLICTING_POINTS,
			"Acquire and release points conflict");
		return;
	}

	if (surface->pending.acquire_timeline != NULL && !lock_surface_commit_syncobj(
			surface, surface->pending.acquire_timeline, surface->pending.acquire_point)) {
		wl_resource_post_no_memory(surface->resource);
		return;
	}
}

static void manager_handle_get_surface_syncobj(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *surface_resource) {
	struct wyo_surface *wlr_surface = wyo_surface_from_resource(surface_resource);

	if (surface_from_wlr_surface_syncobj(wlr_surface) != NULL) {
		wl_resource_post_error(resource,
			WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_SURFACE_EXISTS,
			"wp_linux_drm_syncobj_surface_v1 already created for this surface");
		return;
	}

	struct wlr_linux_drm_syncobj_surface_v1 *surface = calloc(1, sizeof(*surface));
	if (surface == NULL) {
		wl_resource_post_no_memory(resource);
		return;
	}

	if (!wyo_surface_synced_init(&surface->synced, wlr_surface,
			&surface_synced_impl_syncobj, &surface->pending, &surface->current)) {
		goto error_surface;
	}

	uint32_t version = wl_resource_get_version(resource);
	surface->resource = wl_resource_create(client,
		&wp_linux_drm_syncobj_surface_v1_interface, version, id);
	if (surface->resource == NULL) {
		goto error_surface_synced;
	}
	wl_resource_set_implementation(surface->resource,
		&surface_impl_syncobj, surface, surface_handle_resource_destroy_syncobj);

	surface->surface = wlr_surface;

	surface->client_commit.notify = surface_handle_client_commit_syncobj;
	wl_signal_add(&wlr_surface->events.client_commit, &surface->client_commit);

	wyo_addon_init(&surface->addon, &wlr_surface->addons, NULL, &surface_addon_impl_syncobj);

	return;

error_surface_synced:
	wyo_surface_synced_finish(&surface->synced);
error_surface:
	free(surface);
	wl_resource_post_no_memory(resource);
}

static void manager_handle_import_timeline_syncobj(struct wl_client *client,
		struct wl_resource *resource, uint32_t id, int drm_syncobj_fd) {
	struct wlr_linux_drm_syncobj_manager_v1 *manager =
		manager_from_resource_syncobj(resource);

	struct wlr_drm_syncobj_timeline *timeline =
		wyo_drm_syncobj_timeline_import(manager->drm_fd, drm_syncobj_fd);
	close(drm_syncobj_fd);
	if (timeline == NULL) {
		wl_resource_post_error(resource,
			WP_LINUX_DRM_SYNCOBJ_MANAGER_V1_ERROR_INVALID_TIMELINE,
			"Failed to import drm_syncobj timeline");
		return;
	}

	uint32_t version = wl_resource_get_version(resource);
	struct wl_resource *timeline_resource = wl_resource_create(client,
		&wp_linux_drm_syncobj_timeline_v1_interface, version, id);
	if (timeline_resource == NULL) {
		wyo_drm_syncobj_timeline_unref(timeline);
		wl_resource_post_no_memory(resource);
		return;
	}
	wl_resource_set_implementation(timeline_resource,
		&timeline_impl_syncobj, timeline, timeline_handle_resource_destroy_syncobj);
}

static const struct wp_linux_drm_syncobj_manager_v1_interface manager_impl_syncobj = {
	.destroy = manager_handle_destroy_syncobj,
	.get_surface = manager_handle_get_surface_syncobj,
	.import_timeline = manager_handle_import_timeline_syncobj,
};

static void manager_bind_syncobj(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_linux_drm_syncobj_manager_v1 *manager = data;

	struct wl_resource *resource = wl_resource_create(client,
		&wp_linux_drm_syncobj_manager_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &manager_impl_syncobj, manager, NULL);
}

static void handle_display_destroy_syncobj(struct wl_listener *listener, void *data) {
	struct wlr_linux_drm_syncobj_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	close(manager->drm_fd);
	free(manager);
}

static bool check_syncobj_eventfd_syncobj(int drm_fd) {
	if (!HAVE_EVENTFD) {
		return false;
	}

	uint64_t value = 0;
	if (drmGetCap(drm_fd, DRM_CAP_SYNCOBJ_TIMELINE, &value) != 0 || value == 0) {
		return false;
	}

	// Try waiting with invalid syncobj should fail with ENOENT
	struct drm_syncobj_eventfd syncobj_eventfd = {
		.handle = 0,
		.fd = -1,
	};
	return drmIoctl(drm_fd, DRM_IOCTL_SYNCOBJ_EVENTFD, &syncobj_eventfd) != 0 && errno == ENOENT;
}

struct wlr_linux_drm_syncobj_manager_v1 *wyo_linux_drm_syncobj_manager_v1_create(
		struct wl_display *display, uint32_t version, int drm_fd) {
	assert(version <= LINUX_DRM_SYNCOBJ_V1_VERSION);

	if (!HAVE_LINUX_SYNC_FILE) {
		fprintf(stderr, "Linux sync_file unavailable, disabling linux-drm-syncobj-v1");
		return NULL;
	}

	if (!check_syncobj_eventfd_syncobj(drm_fd)) {
		fprintf(stderr, "DRM syncobj eventfd unavailable, disabling linux-drm-syncobj-v1");
		return NULL;
	}

	struct wlr_linux_drm_syncobj_manager_v1 *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		return NULL;
	}

	manager->drm_fd = fcntl(drm_fd, F_DUPFD_CLOEXEC, 0);
	if (manager->drm_fd < 0) {
		goto error_manager;
	}

	manager->global = wl_global_create(display,
		&wp_linux_drm_syncobj_manager_v1_interface,
		version, manager, manager_bind_syncobj);
	if (manager->global == NULL) {
		goto error_drm_fd;
	}

	manager->display_destroy.notify = handle_display_destroy_syncobj;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;

error_drm_fd:
	close(manager->drm_fd);
error_manager:
	free(manager);
	return NULL;
}

struct wlr_linux_drm_syncobj_surface_v1_state *
wyo_linux_drm_syncobj_v1_get_surface_state(struct wyo_surface *wlr_surface) {
	struct wlr_linux_drm_syncobj_surface_v1 *surface =
		surface_from_wlr_surface_syncobj(wlr_surface);
	if (surface == NULL) {
		return NULL;
	}
	return &surface->current;
}

struct release_signaller {
	struct wlr_drm_syncobj_merger *merger;
	struct wl_listener buffer_release;
};

static void release_signaller_handle_buffer_release_syncobj(struct wl_listener *listener, void *data) {
	struct release_signaller *signaller = wl_container_of(listener, signaller, buffer_release);

	wyo_drm_syncobj_merger_unref(signaller->merger);
	wl_list_remove(&signaller->buffer_release.link);
	free(signaller);
}

bool wyo_linux_drm_syncobj_v1_state_signal_release_with_buffer(
		struct wlr_linux_drm_syncobj_surface_v1_state *state, struct wlr_buffer *buffer) {
	assert(buffer->n_locks > 0);
	if (state->release_merger == NULL) {
		// This can happen if an existing surface with a buffer has a
		// syncobj_surface_v1_state created but no new buffer with release
		// timeline committed.
		return true;
	}

	struct release_signaller *signaller = calloc(1, sizeof(*signaller));
	if (signaller == NULL) {
		return false;
	}

	signaller->merger = wyo_drm_syncobj_merger_ref(state->release_merger);
	signaller->buffer_release.notify = release_signaller_handle_buffer_release_syncobj;
	wl_signal_add(&buffer->events.release, &signaller->buffer_release);

	return true;
}

bool wyo_linux_drm_syncobj_v1_state_add_release_point(
		struct wlr_linux_drm_syncobj_surface_v1_state *state,
		struct wlr_drm_syncobj_timeline *release_timeline, uint64_t release_point,
		struct wl_event_loop *event_loop) {
	if (state->release_merger == NULL) {
		// This can happen if an existing surface with a buffer has a
		// syncobj_surface_v1_state created but no new buffer with release
		// timeline committed.
		return true;
	}
	return wyo_drm_syncobj_merger_add(state->release_merger,
		release_timeline, release_point, event_loop);
}

#pragma GCC diagnostic pop

/* Color management (wp_color_manager_v1), ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#define COLOR_MANAGEMENT_V1_VERSION 2

struct wyo_color_management_output_v1 {
	struct wl_resource *resource;
	struct wyo_output *output;
	struct wlr_color_manager_v1 *manager;
	struct wl_list link;

	struct wl_listener output_destroy;
};

struct wyo_color_management_surface_v1_state {
	bool has_image_desc_data;
	struct wlr_image_description_v1_data image_desc_data;
};

struct wyo_color_management_surface_v1 {
	struct wl_resource *resource;
	struct wyo_surface *surface;
	struct wlr_color_manager_v1 *manager;

	struct wlr_addon addon;
	struct wyo_surface_synced synced;

	struct wyo_color_management_surface_v1_state current, pending;
};

struct wyo_color_management_surface_feedback_v1 {
	struct wl_resource *resource;
	struct wyo_surface *surface;
	struct wlr_color_manager_v1 *manager;
	struct wl_list link;

	struct wlr_image_description_v1_data data;

	struct wl_listener surface_destroy;
};

struct wyo_image_description_v1 {
	struct wl_resource *resource;
	bool get_info_allowed;
	struct wlr_image_description_v1_data data; // immutable
};

struct wyo_image_description_creator_params_v1 {
	struct wl_resource *resource;
	struct wlr_color_manager_v1 *manager;
	struct wlr_image_description_v1_data data;
};

static void resource_handle_destroy_cm(struct wl_client *client, struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static int32_t encode_cie1931_coord_cm(float value) {
	return round(value * 1000 * 1000);
}

static float decode_cie1931_coord_cm(int32_t raw) {
	return (float)raw / (1000 * 1000);
}

static bool cie1931_xy_equal_cm(const struct wlr_color_cie1931_xy *a,
		const struct wlr_color_cie1931_xy *b) {
	return a->x == b->x && a->y == b->y;
}

static bool primaries_equal_cm(const struct wlr_color_primaries *a,
		const struct wlr_color_primaries *b) {
	return cie1931_xy_equal_cm(&a->red, &b->red) &&
		cie1931_xy_equal_cm(&a->green, &b->green) &&
		cie1931_xy_equal_cm(&a->blue, &b->blue) &&
		cie1931_xy_equal_cm(&a->white, &b->white);
}

static bool img_desc_data_equal_cm(const struct wlr_image_description_v1_data *a,
		const struct wlr_image_description_v1_data *b) {
	if (a->tf_named != b->tf_named ||
			a->primaries_named != b->primaries_named ||
			a->has_mastering_display_primaries != b->has_mastering_display_primaries ||
			a->has_mastering_luminance != b->has_mastering_luminance ||
			a->max_cll != b->max_cll ||
			a->max_fall != b->max_fall) {
		return false;
	}
	if (a->has_mastering_display_primaries &&
			!primaries_equal_cm(&a->mastering_display_primaries, &b->mastering_display_primaries)) {
		return false;
	}
	if (a->has_mastering_luminance &&
			(a->mastering_luminance.min != b->mastering_luminance.min ||
				a->mastering_luminance.max != b->mastering_luminance.max)) {
		return false;
	}
	return true;
}

static const struct wp_image_description_v1_interface image_desc_impl_cm;

static struct wyo_image_description_v1 *image_desc_from_resource_cm(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wp_image_description_v1_interface, &image_desc_impl_cm));
	return wl_resource_get_user_data(resource);
}

static void image_desc_handle_get_information_cm(struct wl_client *client,
		struct wl_resource *image_desc_resource, uint32_t id) {
	struct wyo_image_description_v1 *image_desc = image_desc_from_resource_cm(image_desc_resource);
	if (image_desc == NULL) {
		wl_resource_post_error(image_desc_resource,
			WP_IMAGE_DESCRIPTION_V1_ERROR_NOT_READY,
			"image description is in failed state");
		return;
	}

	if (!image_desc->get_info_allowed) {
		wl_resource_post_error(image_desc_resource,
			WP_IMAGE_DESCRIPTION_V1_ERROR_NO_INFORMATION,
			"get_information not allowed");
		return;
	}

	uint32_t version = wl_resource_get_version(image_desc_resource);
	struct wl_resource *resource = wl_resource_create(client,
		&wp_image_description_info_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}

	struct wlr_color_primaries primaries;
	wyo_color_primaries_from_named(&primaries,
		wyo_color_manager_v1_primaries_to_wlr(image_desc->data.primaries_named));

	struct wlr_color_luminances luminances;
	wyo_color_transfer_function_get_default_luminance(
		wyo_color_manager_v1_transfer_function_to_wlr(image_desc->data.tf_named), &luminances);

	wp_image_description_info_v1_send_primaries_named(resource, image_desc->data.primaries_named);
	wp_image_description_info_v1_send_primaries(resource,
		encode_cie1931_coord_cm(primaries.red.x), encode_cie1931_coord_cm(primaries.red.y),
		encode_cie1931_coord_cm(primaries.green.x), encode_cie1931_coord_cm(primaries.green.y),
		encode_cie1931_coord_cm(primaries.blue.x), encode_cie1931_coord_cm(primaries.blue.y),
		encode_cie1931_coord_cm(primaries.white.x), encode_cie1931_coord_cm(primaries.white.y));
	wp_image_description_info_v1_send_tf_named(resource, image_desc->data.tf_named);
	wp_image_description_info_v1_send_luminances(resource,
		round(luminances.min * 10000), round(luminances.max),
		round(luminances.reference));
	// TODO: send mastering display primaries and luminances here when we add
	// support for features.set_mastering_display_primaries
	wp_image_description_info_v1_send_target_primaries(resource,
		encode_cie1931_coord_cm(primaries.red.x), encode_cie1931_coord_cm(primaries.red.y),
		encode_cie1931_coord_cm(primaries.green.x), encode_cie1931_coord_cm(primaries.green.y),
		encode_cie1931_coord_cm(primaries.blue.x), encode_cie1931_coord_cm(primaries.blue.y),
		encode_cie1931_coord_cm(primaries.white.x), encode_cie1931_coord_cm(primaries.white.y));
	wp_image_description_info_v1_send_target_luminance(resource,
		round(luminances.min * 10000), round(luminances.max));
	// TODO: send target_max_cll and target_max_fall
	wp_image_description_info_v1_send_done(resource);
	wl_resource_destroy(resource);
}

static const struct wp_image_description_v1_interface image_desc_impl_cm = {
	.destroy = resource_handle_destroy_cm,
	.get_information = image_desc_handle_get_information_cm,
};

static void image_desc_handle_resource_destroy_cm(struct wl_resource *resource) {
	struct wyo_image_description_v1 *image_desc = image_desc_from_resource_cm(resource);
	free(image_desc);
}

static struct wl_resource *image_desc_create_resource_cm(
		struct wl_resource *parent_resource, uint32_t id) {
	struct wl_client *client = wl_resource_get_client(parent_resource);
	uint32_t version = wl_resource_get_version(parent_resource);
	return wl_resource_create(client, &wp_image_description_v1_interface,
		version, id);
}

static void image_desc_create_ready_cm(struct wlr_color_manager_v1 *manager,
		struct wl_resource *parent_resource, uint32_t id,
		const struct wlr_image_description_v1_data *data,
		bool get_info_allowed) {
	struct wyo_image_description_v1 *image_desc = calloc(1, sizeof(*image_desc));
	if (image_desc == NULL) {
		wl_resource_post_no_memory(parent_resource);
		return;
	}

	image_desc->data = *data;
	image_desc->get_info_allowed = get_info_allowed;

	image_desc->resource = image_desc_create_resource_cm(parent_resource, id);
	if (!image_desc->resource) {
		wl_resource_post_no_memory(parent_resource);
		free(image_desc);
		return;
	}
	wl_resource_set_implementation(image_desc->resource, &image_desc_impl_cm,
		image_desc, image_desc_handle_resource_destroy_cm);

	uint32_t version = wl_resource_get_version(image_desc->resource);
	if (!wp_color_manager_v1_transfer_function_is_valid(data->tf_named, version)) {
		wp_image_description_v1_send_failed(image_desc->resource,
			WP_IMAGE_DESCRIPTION_V1_CAUSE_LOW_VERSION, "unhandled value for tf_named");
		return;
	}

	// TODO: de-duplicate identity
	uint64_t identity = ++manager->last_image_desc_identity;
	uint32_t identity_hi = identity >> 32;
	uint32_t identity_lo = (uint32_t)identity;

	if (version >= WP_IMAGE_DESCRIPTION_V1_READY2_SINCE_VERSION) {
		wp_image_description_v1_send_ready2(image_desc->resource, identity_hi, identity_lo);
	} else {
		wp_image_description_v1_send_ready(image_desc->resource, identity_lo);
	}
}

static void image_desc_create_failed_cm(struct wl_resource *parent_resource, uint32_t id,
		enum wp_image_description_v1_cause cause, const char *msg) {
	struct wl_resource *resource = image_desc_create_resource_cm(parent_resource, id);
	if (resource == NULL) {
		wl_resource_post_no_memory(parent_resource);
		return;
	}
	wl_resource_set_implementation(resource, &image_desc_impl_cm, NULL, NULL);

	wp_image_description_v1_send_failed(resource, cause, msg);
}

static const struct wp_color_management_output_v1_interface cm_output_impl_cm;

static struct wyo_color_management_output_v1 *cm_output_from_resource_cm(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wp_color_management_output_v1_interface, &cm_output_impl_cm));
	return wl_resource_get_user_data(resource);
}

static void cm_output_handle_get_image_description_cm(struct wl_client *client,
		struct wl_resource *cm_output_resource, uint32_t id) {
	struct wyo_color_management_output_v1 *cm_output = cm_output_from_resource_cm(cm_output_resource);
	if (cm_output == NULL) {
		image_desc_create_failed_cm(cm_output_resource, id,
			WP_IMAGE_DESCRIPTION_V1_CAUSE_NO_OUTPUT,
			"output has been destroyed");
		return;
	}

	struct wlr_image_description_v1_data data = {
		.tf_named = WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22,
		.primaries_named = WP_COLOR_MANAGER_V1_PRIMARIES_SRGB,
	};
	const struct wyo_output_image_description *image_desc = cm_output->output->image_description;
	if (image_desc != NULL) {
		data.tf_named = wyo_color_manager_v1_transfer_function_from_wlr(image_desc->transfer_function);
		data.primaries_named = wyo_color_manager_v1_primaries_from_wlr(image_desc->primaries);
	}
	image_desc_create_ready_cm(cm_output->manager, cm_output_resource, id, &data, true);
}

static const struct wp_color_management_output_v1_interface cm_output_impl_cm = {
	.destroy = resource_handle_destroy_cm,
	.get_image_description = cm_output_handle_get_image_description_cm,
};

static void cm_output_destroy_cm(struct wyo_color_management_output_v1 *cm_output) {
	if (cm_output == NULL) {
		return;
	}
	wl_resource_set_user_data(cm_output->resource, NULL); // make inert
	wl_list_remove(&cm_output->output_destroy.link);
	wl_list_remove(&cm_output->link);
	free(cm_output);
}

static void cm_output_handle_output_destroy_cm(struct wl_listener *listener, void *data) {
	struct wyo_color_management_output_v1 *cm_output = wl_container_of(listener, cm_output, output_destroy);
	cm_output_destroy_cm(cm_output);
}

static void cm_output_handle_resource_destroy_cm(struct wl_resource *resource) {
	struct wyo_color_management_output_v1 *cm_output = cm_output_from_resource_cm(resource);
	cm_output_destroy_cm(cm_output);
}

static void cm_surface_destroy_cm(struct wyo_color_management_surface_v1 *cm_surface) {
	if (cm_surface == NULL) {
		return;
	}
	wl_resource_set_user_data(cm_surface->resource, NULL); // make inert
	wyo_surface_synced_finish(&cm_surface->synced);
	wyo_addon_finish(&cm_surface->addon);
	free(cm_surface);
}

static const struct wyo_surface_synced_impl cm_surface_synced_impl_cm = {
	.state_size = sizeof(struct wyo_color_management_surface_v1_state),
};

static void cm_surface_handle_addon_destroy_cm(struct wlr_addon *addon) {
	struct wyo_color_management_surface_v1 *cm_surface = wl_container_of(addon, cm_surface, addon);
	cm_surface_destroy_cm(cm_surface);
}

static const struct wlr_addon_interface cm_surface_addon_impl_cm = {
	.name = "wlr_color_management_surface_v1",
	.destroy = cm_surface_handle_addon_destroy_cm,
};

static const struct wp_color_management_surface_v1_interface cm_surface_impl_cm;

static struct wyo_color_management_surface_v1 *cm_surface_from_resource_cm(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wp_color_management_surface_v1_interface, &cm_surface_impl_cm));
	return wl_resource_get_user_data(resource);
}

static void cm_surface_handle_set_image_description_cm(struct wl_client *client,
		struct wl_resource *cm_surface_resource,
		struct wl_resource *image_desc_resource, uint32_t render_intent) {
	struct wyo_color_management_surface_v1 *cm_surface = cm_surface_from_resource_cm(cm_surface_resource);
	if (cm_surface == NULL) {
		wl_resource_post_error(cm_surface_resource,
			WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_INERT,
			"set_image_description cannot be sent on an inert object");
		return;
	}

	struct wyo_image_description_v1 *image_desc = image_desc_from_resource_cm(image_desc_resource);

	if (image_desc == NULL) {
		wl_resource_post_error(cm_surface_resource,
			WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_IMAGE_DESCRIPTION,
			"Image description to be set is invalid");
		return;
	}

	bool found = false;
	for (size_t i = 0; i < cm_surface->manager->render_intents_len; i++) {
		if (cm_surface->manager->render_intents[i] == render_intent) {
			found = true;
			break;
		}
	}
	if (!found) {
		wl_resource_post_error(cm_surface_resource,
			WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_RENDER_INTENT,
			"invalid render intent");
		return;
	}

	cm_surface->pending.has_image_desc_data = true;
	cm_surface->pending.image_desc_data = image_desc->data;
}

static void cm_surface_handle_unset_image_description_cm(struct wl_client *client,
		struct wl_resource *cm_surface_resource) {
	struct wyo_color_management_surface_v1 *cm_surface = cm_surface_from_resource_cm(cm_surface_resource);
	if (cm_surface == NULL) {
		wl_resource_post_error(cm_surface_resource,
			WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_INERT,
			"set_image_description cannot be sent on an inert object");
		return;
	}

	cm_surface->pending.has_image_desc_data = false;
}

static const struct wp_color_management_surface_v1_interface cm_surface_impl_cm = {
	.destroy = resource_handle_destroy_cm,
	.set_image_description = cm_surface_handle_set_image_description_cm,
	.unset_image_description = cm_surface_handle_unset_image_description_cm,
};

static void cm_surface_handle_resource_destroy_cm(struct wl_resource *resource) {
	struct wyo_color_management_surface_v1 *cm_surface = cm_surface_from_resource_cm(resource);
	cm_surface_destroy_cm(cm_surface);
}

static const struct wp_color_management_surface_feedback_v1_interface surface_feedback_impl_cm;

static struct wyo_color_management_surface_feedback_v1 *surface_feedback_from_resource_cm(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wp_color_management_surface_feedback_v1_interface, &surface_feedback_impl_cm));
	return wl_resource_get_user_data(resource);
}

static void surface_feedback_handle_get_preferred_cm(struct wl_client *client,
		struct wl_resource *surface_feedback_resource, uint32_t id) {
	struct wyo_color_management_surface_feedback_v1 *surface_feedback =
		surface_feedback_from_resource_cm(surface_feedback_resource);
	if (surface_feedback == NULL) {
		wl_resource_post_error(surface_feedback_resource,
			WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_ERROR_INERT,
			"get_preferred sent on inert feedback surface");
		return;
	}

	image_desc_create_ready_cm(surface_feedback->manager,
		surface_feedback_resource, id, &surface_feedback->data, true);
}

static void surface_feedback_handle_get_preferred_parametric_cm(struct wl_client *client,
		struct wl_resource *surface_feedback_resource, uint32_t id) {
	struct wyo_color_management_surface_feedback_v1 *surface_feedback =
		surface_feedback_from_resource_cm(surface_feedback_resource);
	if (surface_feedback == NULL) {
		wl_resource_post_error(surface_feedback_resource,
			WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_ERROR_INERT,
			"get_preferred_parametric sent on inert feedback surface");
		return;
	}

	image_desc_create_ready_cm(surface_feedback->manager,
		surface_feedback_resource, id, &surface_feedback->data, true);
}

static const struct wp_color_management_surface_feedback_v1_interface surface_feedback_impl_cm = {
	.destroy = resource_handle_destroy_cm,
	.get_preferred = surface_feedback_handle_get_preferred_cm,
	.get_preferred_parametric = surface_feedback_handle_get_preferred_parametric_cm,
};

static void surface_feedback_destroy_cm(struct wyo_color_management_surface_feedback_v1 *surface_feedback) {
	if (surface_feedback == NULL) {
		return;
	}
	wl_resource_set_user_data(surface_feedback->resource, NULL); // make inert
	wl_list_remove(&surface_feedback->surface_destroy.link);
	wl_list_remove(&surface_feedback->link);
	free(surface_feedback);
}

static void surface_feedback_handle_resource_destroy_cm(struct wl_resource *resource) {
	struct wyo_color_management_surface_feedback_v1 *surface_feedback =
		surface_feedback_from_resource_cm(resource);
	surface_feedback_destroy_cm(surface_feedback);
}

static void surface_feedback_handle_surface_destroy_cm(struct wl_listener *listener, void *data) {
	struct wyo_color_management_surface_feedback_v1 *surface_feedback =
		wl_container_of(listener, surface_feedback, surface_destroy);
	surface_feedback_destroy_cm(surface_feedback);
}

static const struct wp_image_description_creator_params_v1_interface image_desc_creator_params_impl_cm;

static struct wyo_image_description_creator_params_v1 *
image_desc_creator_params_from_resource_cm(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&wp_image_description_creator_params_v1_interface,
		&image_desc_creator_params_impl_cm));
	return wl_resource_get_user_data(resource);
}

static bool check_mastering_luminance_range_cm(struct wl_resource *params_resource,
		const struct wlr_image_description_v1_data *data,
		float value, const char *name) {
	if (!data->has_mastering_luminance || value == 0) {
		return true;
	}

	if (value <= data->mastering_luminance.min) {
		wl_resource_post_error(params_resource,
			WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
			"%s must be greater than min L of the mastering luminance range",
			name);
		return false;
	}
	if (value > data->mastering_luminance.max) {
		wl_resource_post_error(params_resource,
			WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
			"%s must be less or equal to max L of the mastering luminance range",
			name);
		return false;
	}

	return true;
}

static void image_desc_creator_params_handle_create_cm(struct wl_client *client,
		struct wl_resource *params_resource, uint32_t id) {
	struct wyo_image_description_creator_params_v1 *params =
		image_desc_creator_params_from_resource_cm(params_resource);

	if (params->data.tf_named == 0) {
		wl_resource_post_error(params_resource,
			WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INCOMPLETE_SET,
			"missing transfer function");
		return;
	}
	if (params->data.primaries_named == 0) {
		wl_resource_post_error(params_resource,
			WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INCOMPLETE_SET,
			"missing primaries");
		return;
	}

	if (params->data.max_cll != 0 && params->data.max_fall != 0 &&
			params->data.max_fall > params->data.max_cll) {
		wl_resource_post_error(params_resource,
			WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
			"max_fall must be less or equal to max_cll");
		return;
	}

	uint32_t version = wl_resource_get_version(params_resource);
	if (version < 2 &&
			(!check_mastering_luminance_range_cm(params_resource, &params->data, params->data.max_cll, "max_cll") ||
			!check_mastering_luminance_range_cm(params_resource, &params->data, params->data.max_fall, "max_fall"))) {
		return;
	}

	// TODO: check that the target color volume is contained within the
	// primary color volume

	image_desc_create_ready_cm(params->manager, params_resource, id, &params->data, false);
}

static void image_desc_creator_params_handle_set_tf_named_cm(struct wl_client *client,
		struct wl_resource *params_resource, uint32_t tf) {
	struct wyo_image_description_creator_params_v1 *params =
		image_desc_creator_params_from_resource_cm(params_resource);

	if (params->data.tf_named != 0) {
		wl_resource_post_error(params_resource,
			WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
			"transfer function already set");
		return;
	}

	bool found = false;
	for (size_t i = 0; i < params->manager->transfer_functions_len; i++) {
		if (params->manager->transfer_functions[i] == tf) {
			found = true;
			break;
		}
	}
	if (!found) {
		wl_resource_post_error(params_resource,
			WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF,
			"invalid transfer function");
		return;
	}

	params->data.tf_named = tf;
}

static void image_desc_creator_params_handle_set_tf_power_cm(struct wl_client *client,
		struct wl_resource *params_resource, uint32_t eexp) {
	wl_resource_post_error(params_resource,
		WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE,
		"set_tf_power is not supported");
}

static void image_desc_creator_params_handle_set_primaries_named_cm(struct wl_client *client,
		struct wl_resource *params_resource, uint32_t primaries) {
	struct wyo_image_description_creator_params_v1 *params =
		image_desc_creator_params_from_resource_cm(params_resource);

	if (params->data.primaries_named != 0) {
		wl_resource_post_error(params_resource,
			WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
			"primaries already set");
		return;
	}

	bool found = false;
	for (size_t i = 0; i < params->manager->primaries_len; i++) {
		if (params->manager->primaries[i] == primaries) {
			found = true;
			break;
		}
	}
	if (!found) {
		wl_resource_post_error(params_resource,
			WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_PRIMARIES_NAMED,
			"invalid primaries");
		return;
	}

	params->data.primaries_named = primaries;
}

static void image_desc_creator_params_handle_set_primaries_cm(struct wl_client *client,
		struct wl_resource *params_resource, int32_t r_x, int32_t r_y,
		int32_t g_x, int32_t g_y, int32_t b_x, int32_t b_y,
		int32_t w_x, int32_t w_y) {
	wl_resource_post_error(params_resource,
		WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE,
		"set_primaries is not supported");
}

static void image_desc_creator_params_handle_set_luminances_cm(struct wl_client *client,
		struct wl_resource *params_resource, uint32_t min_lum,
		uint32_t max_lum, uint32_t reference_lum) {
	wl_resource_post_error(params_resource,
		WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE,
		"set_luminances is not supported");
}

static void image_desc_creator_params_handle_set_mastering_display_primaries_cm(
		struct wl_client *client, struct wl_resource *params_resource,
		int32_t r_x, int32_t r_y, int32_t g_x, int32_t g_y,
		int32_t b_x, int32_t b_y, int32_t w_x, int32_t w_y) {
	struct wyo_image_description_creator_params_v1 *params =
		image_desc_creator_params_from_resource_cm(params_resource);
	if (!params->manager->features.set_mastering_display_primaries) {
		wl_resource_post_error(params_resource,
			WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE,
			"set_mastering_display_primaries is not supported");
		return;
	}

	if (params->data.has_mastering_display_primaries) {
		wl_resource_post_error(params_resource,
			WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
			"mastering display primaries already set");
		return;
	}

	params->data.has_mastering_display_primaries = true;
	params->data.mastering_display_primaries = (struct wlr_color_primaries){
		.red = { decode_cie1931_coord_cm(r_x), decode_cie1931_coord_cm(r_y) },
		.green = { decode_cie1931_coord_cm(g_x), decode_cie1931_coord_cm(g_y) },
		.blue = { decode_cie1931_coord_cm(b_x), decode_cie1931_coord_cm(b_y) },
		.white = { decode_cie1931_coord_cm(w_x), decode_cie1931_coord_cm(w_y) },
	};
}

static void image_desc_creator_params_handle_set_mastering_luminance_cm(struct wl_client *client,
		struct wl_resource *params_resource, uint32_t min_lum, uint32_t max_lum) {
	struct wyo_image_description_creator_params_v1 *params =
		image_desc_creator_params_from_resource_cm(params_resource);
	if (!params->manager->features.set_mastering_display_primaries) {
		wl_resource_post_error(params_resource,
			WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE,
			"set_mastering_luminance is not supported");
		return;
	}

	if (params->data.has_mastering_luminance) {
		wl_resource_post_error(params_resource,
			WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
			"mastering luminance already set");
		return;
	}

	params->data.has_mastering_luminance = true;
	params->data.mastering_luminance.min = (float)min_lum / 10000;
	params->data.mastering_luminance.max = max_lum;

	if (params->data.mastering_luminance.max <= params->data.mastering_luminance.min) {
		wl_resource_post_error(params_resource,
			WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
			"max luminance must be greater than min luminance");
		return;
	}
}

static void image_desc_creator_params_handle_set_max_cll_cm(struct wl_client *client,
		struct wl_resource *params_resource, uint32_t max_cll) {
	struct wyo_image_description_creator_params_v1 *params =
		image_desc_creator_params_from_resource_cm(params_resource);
	params->data.max_cll = max_cll;
}

static void image_desc_creator_params_handle_set_max_fall_cm(struct wl_client *client,
		struct wl_resource *params_resource, uint32_t max_fall) {
	struct wyo_image_description_creator_params_v1 *params =
		image_desc_creator_params_from_resource_cm(params_resource);
	params->data.max_fall = max_fall;
}

static const struct wp_image_description_creator_params_v1_interface image_desc_creator_params_impl_cm = {
	.create = image_desc_creator_params_handle_create_cm,
	.set_tf_named = image_desc_creator_params_handle_set_tf_named_cm,
	.set_tf_power = image_desc_creator_params_handle_set_tf_power_cm,
	.set_primaries_named = image_desc_creator_params_handle_set_primaries_named_cm,
	.set_primaries = image_desc_creator_params_handle_set_primaries_cm,
	.set_luminances = image_desc_creator_params_handle_set_luminances_cm,
	.set_mastering_display_primaries = image_desc_creator_params_handle_set_mastering_display_primaries_cm,
	.set_mastering_luminance = image_desc_creator_params_handle_set_mastering_luminance_cm,
	.set_max_cll = image_desc_creator_params_handle_set_max_cll_cm,
	.set_max_fall = image_desc_creator_params_handle_set_max_fall_cm,
};

static void image_desc_creator_params_handle_resource_destroy_cm(struct wl_resource *resource) {
	struct wyo_image_description_creator_params_v1 *params =
		image_desc_creator_params_from_resource_cm(resource);
	free(params);
}

static const struct wp_color_manager_v1_interface manager_impl_cm;

static struct wlr_color_manager_v1 *manager_from_resource_cm(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wp_color_manager_v1_interface, &manager_impl_cm));
	return wl_resource_get_user_data(resource);
}

static void manager_handle_get_output_cm(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id,
		struct wl_resource *output_resource) {
	struct wlr_color_manager_v1 *manager = manager_from_resource_cm(manager_resource);
	struct wyo_output *output = wyo_output_from_resource(output_resource);

	uint32_t version = wl_resource_get_version(manager_resource);
	struct wl_resource *cm_output_resource = wl_resource_create(client,
		&wp_color_management_output_v1_interface, version, id);
	if (!cm_output_resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(cm_output_resource, &cm_output_impl_cm,
		NULL, cm_output_handle_resource_destroy_cm);

	if (output == NULL) {
		return; // leave the wp_color_management_output_v1 resource inert
	}

	struct wyo_color_management_output_v1 *cm_output = calloc(1, sizeof(*cm_output));
	if (cm_output == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	cm_output->resource = cm_output_resource;
	cm_output->manager = manager;
	cm_output->output = output;

	cm_output->output_destroy.notify = cm_output_handle_output_destroy_cm;
	wl_signal_add(&output->events.destroy, &cm_output->output_destroy);

	wl_list_insert(&manager->outputs, &cm_output->link);
	wl_resource_set_user_data(cm_output->resource, cm_output);
}

static struct wyo_color_management_surface_v1 *cm_surface_from_surface_cm(struct wyo_surface *surface) {
	struct wlr_addon *addon = wyo_addon_find(&surface->addons, NULL, &cm_surface_addon_impl_cm);
	if (addon == NULL) {
		return NULL;
	}
	struct wyo_color_management_surface_v1 *cm_surface = wl_container_of(addon, cm_surface, addon);
	return cm_surface;
}

static void manager_handle_get_surface_cm(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id,
		struct wl_resource *surface_resource) {
	struct wlr_color_manager_v1 *manager = manager_from_resource_cm(manager_resource);
	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);

	if (cm_surface_from_surface_cm(surface) != NULL) {
		wl_resource_post_error(manager_resource,
			WP_COLOR_MANAGER_V1_ERROR_SURFACE_EXISTS,
			"wp_color_management_surface_v1 already constructed for this surface");
		return;
	}

	struct wyo_color_management_surface_v1 *cm_surface = calloc(1, sizeof(*cm_surface));
	if (cm_surface == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	if (!wyo_surface_synced_init(&cm_surface->synced, surface, &cm_surface_synced_impl_cm,
			&cm_surface->pending, &cm_surface->current)) {
		wl_client_post_no_memory(client);
		free(cm_surface);
		return;
	}

	uint32_t version = wl_resource_get_version(manager_resource);
	cm_surface->resource = wl_resource_create(client,
		&wp_color_management_surface_v1_interface, version, id);
	if (!cm_surface->resource) {
		wl_client_post_no_memory(client);
		wyo_surface_synced_finish(&cm_surface->synced);
		free(cm_surface);
		return;
	}
	wl_resource_set_implementation(cm_surface->resource, &cm_surface_impl_cm, cm_surface, cm_surface_handle_resource_destroy_cm);

	cm_surface->manager = manager;
	cm_surface->surface = surface;

	wyo_addon_init(&cm_surface->addon, &surface->addons, NULL, &cm_surface_addon_impl_cm);
}

static void manager_handle_get_surface_feedback_cm(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id,
		struct wl_resource *surface_resource) {
	struct wlr_color_manager_v1 *manager = manager_from_resource_cm(manager_resource);
	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);

	struct wyo_color_management_surface_feedback_v1 *surface_feedback =
		calloc(1, sizeof(*surface_feedback));
	if (surface_feedback == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	surface_feedback->manager = manager;

	uint32_t version = wl_resource_get_version(manager_resource);
	surface_feedback->resource = wl_resource_create(client,
		&wp_color_management_surface_feedback_v1_interface, version, id);
	if (!surface_feedback->resource) {
		wl_client_post_no_memory(client);
		free(surface_feedback);
		return;
	}
	wl_resource_set_implementation(surface_feedback->resource, &surface_feedback_impl_cm,
		surface_feedback, surface_feedback_handle_resource_destroy_cm);

	surface_feedback->surface = surface;
	surface_feedback->data = (struct wlr_image_description_v1_data){
		.tf_named = WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22,
		.primaries_named = WP_COLOR_MANAGER_V1_PRIMARIES_SRGB,
	};

	surface_feedback->surface_destroy.notify = surface_feedback_handle_surface_destroy_cm;
	wl_signal_add(&surface->events.destroy, &surface_feedback->surface_destroy);

	wl_list_insert(&manager->surface_feedbacks, &surface_feedback->link);
}

static void manager_handle_create_icc_creator_cm(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id) {
	wl_resource_post_error(manager_resource,
		WP_COLOR_MANAGER_V1_ERROR_UNSUPPORTED_FEATURE,
		"new_icc_creator is not supported");
}

static void manager_handle_create_parametric_creator_cm(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id) {
	struct wlr_color_manager_v1 *manager = manager_from_resource_cm(manager_resource);
	if (!manager->features.parametric) {
		wl_resource_post_error(manager_resource,
			WP_COLOR_MANAGER_V1_ERROR_UNSUPPORTED_FEATURE,
			"new_parametric_creator is not supported");
		return;
	}

	struct wyo_image_description_creator_params_v1 *params = calloc(1, sizeof(*params));
	if (params == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	params->manager = manager;

	uint32_t version = wl_resource_get_version(manager_resource);
	params->resource = wl_resource_create(client,
		&wp_image_description_creator_params_v1_interface, version, id);
	if (!params->resource) {
		wl_client_post_no_memory(client);
		free(params);
		return;
	}
	wl_resource_set_implementation(params->resource, &image_desc_creator_params_impl_cm,
		params, image_desc_creator_params_handle_resource_destroy_cm);
}

static void manager_handle_create_windows_scrgb_cm(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id) {
	wl_resource_post_error(manager_resource,
		WP_COLOR_MANAGER_V1_ERROR_UNSUPPORTED_FEATURE,
		"get_windows_scrgb is not supported");
}

static const struct wp_color_manager_v1_interface manager_impl_cm = {
	.destroy = resource_handle_destroy_cm,
	.get_output = manager_handle_get_output_cm,
	.get_surface = manager_handle_get_surface_cm,
	.get_surface_feedback = manager_handle_get_surface_feedback_cm,
	.create_icc_creator = manager_handle_create_icc_creator_cm,
	.create_parametric_creator = manager_handle_create_parametric_creator_cm,
	.create_windows_scrgb = manager_handle_create_windows_scrgb_cm,
};

static void manager_bind_cm(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_color_manager_v1 *manager = data;

	struct wl_resource *resource = wl_resource_create(client,
		&wp_color_manager_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &manager_impl_cm, manager, NULL);

	const bool features[] = {
		[WP_COLOR_MANAGER_V1_FEATURE_ICC_V2_V4] = manager->features.icc_v2_v4,
		[WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC] = manager->features.parametric,
		[WP_COLOR_MANAGER_V1_FEATURE_SET_PRIMARIES] = manager->features.set_primaries,
		[WP_COLOR_MANAGER_V1_FEATURE_SET_TF_POWER] = manager->features.set_tf_power,
		[WP_COLOR_MANAGER_V1_FEATURE_SET_LUMINANCES] = manager->features.set_luminances,
		[WP_COLOR_MANAGER_V1_FEATURE_SET_MASTERING_DISPLAY_PRIMARIES] = manager->features.set_mastering_display_primaries,
		[WP_COLOR_MANAGER_V1_FEATURE_EXTENDED_TARGET_VOLUME] = manager->features.extended_target_volume,
		[WP_COLOR_MANAGER_V1_FEATURE_WINDOWS_SCRGB] = manager->features.windows_scrgb,
	};

	for (uint32_t i = 0; i < sizeof(features) / sizeof(features[0]); i++) {
		if (features[i]) {
			wp_color_manager_v1_send_supported_feature(resource, i);
		}
	}
	for (size_t i = 0; i < manager->render_intents_len; i++) {
		wp_color_manager_v1_send_supported_intent(resource,
			manager->render_intents[i]);
	}
	for (size_t i = 0; i < manager->transfer_functions_len; i++) {
		enum wp_color_manager_v1_transfer_function tf = manager->transfer_functions[i];
		if (!wp_color_manager_v1_transfer_function_is_valid(tf, version)) {
			continue;
		}
		wp_color_manager_v1_send_supported_tf_named(resource, tf);
	}
	for (size_t i = 0; i < manager->primaries_len; i++) {
		wp_color_manager_v1_send_supported_primaries_named(resource,
			manager->primaries[i]);
	}

	wp_color_manager_v1_send_done(resource);
}

static void manager_handle_display_destroy_cm(struct wl_listener *listener, void *data) {
	struct wlr_color_manager_v1 *manager = wl_container_of(listener, manager, display_destroy);
	wl_signal_emit_mutable(&manager->events.destroy, NULL);
	assert(wl_list_empty(&manager->events.destroy.listener_list));
	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager->render_intents);
	free(manager->transfer_functions);
	free(manager->primaries);
	free(manager);
}

struct wlr_color_manager_v1 *wyo_color_manager_v1_create(struct wl_display *display,
		uint32_t version, const struct wlr_color_manager_v1_options *options) {
	assert(version <= COLOR_MANAGEMENT_V1_VERSION);

	bool has_perceptual_render_intent = false;
	for (size_t i = 0; i < options->render_intents_len; i++) {
		if (options->render_intents[i] == WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL) {
			has_perceptual_render_intent = true;
		}
	}
	assert(has_perceptual_render_intent);

	for (size_t i = 0; i < options->transfer_functions_len; i++) {
		assert(options->transfer_functions[i] != WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);
	}

	// TODO: add support for all of these features
	assert(!options->features.icc_v2_v4);
	assert(!options->features.set_primaries);
	assert(!options->features.set_tf_power);
	assert(!options->features.set_luminances);
	assert(!options->features.extended_target_volume);
	assert(!options->features.windows_scrgb);

	struct wlr_color_manager_v1 *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		return NULL;
	}

	manager->features = options->features;

	bool ok =
		memdup_crep((void **)&manager->render_intents, options->render_intents, sizeof(options->render_intents[0]) * options->render_intents_len) &&
		memdup_crep((void **)&manager->transfer_functions, options->transfer_functions, sizeof(options->transfer_functions[0]) * options->transfer_functions_len) &&
		memdup_crep((void **)&manager->primaries, options->primaries, sizeof(options->primaries[0]) * options->primaries_len);
	if (!ok) {
		goto err_options;
	}

	manager->render_intents_len = options->render_intents_len;
	manager->transfer_functions_len = options->transfer_functions_len;
	manager->primaries_len = options->primaries_len;

	wl_signal_init(&manager->events.destroy);
	wl_list_init(&manager->outputs);
	wl_list_init(&manager->surface_feedbacks);

	manager->global = wl_global_create(display, &wp_color_manager_v1_interface,
		version, manager, manager_bind_cm);
	if (manager->global == NULL) {
		goto err_options;
	}

	manager->display_destroy.notify = manager_handle_display_destroy_cm;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;

err_options:
	free(manager->render_intents);
	free(manager->transfer_functions);
	free(manager->primaries);
	free(manager);
	return NULL;
}

const struct wlr_image_description_v1_data *
wyo_surface_get_image_description_v1_data(struct wyo_surface *surface) {
	struct wyo_color_management_surface_v1 *cm_surface = cm_surface_from_surface_cm(surface);
	if (cm_surface == NULL || !cm_surface->current.has_image_desc_data) {
		return NULL;
	}
	return &cm_surface->current.image_desc_data;
}

void wyo_color_manager_v1_set_surface_preferred_image_description(
		struct wlr_color_manager_v1 *manager, struct wyo_surface *surface,
		const struct wlr_image_description_v1_data *data) {
	// TODO: de-duplicate identity
	uint64_t identity = ++manager->last_image_desc_identity;
	uint32_t identity_hi = identity >> 32;
	uint32_t identity_lo = (uint32_t)identity;

	struct wyo_color_management_surface_feedback_v1 *surface_feedback;
	wl_list_for_each(surface_feedback, &manager->surface_feedbacks, link) {
		if (surface_feedback->surface != surface ||
				img_desc_data_equal_cm(&surface_feedback->data, data)) {
			continue;
		}

		surface_feedback->data = *data;

		uint32_t version = wl_resource_get_version(surface_feedback->resource);
		if (version >= WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_PREFERRED_CHANGED2_SINCE_VERSION) {
			wp_color_management_surface_feedback_v1_send_preferred_changed2(
				surface_feedback->resource, identity_hi, identity_lo);
		} else {
			wp_color_management_surface_feedback_v1_send_preferred_changed(
				surface_feedback->resource, identity_lo);
		}
	}
}

enum wp_color_manager_v1_transfer_function
wyo_color_manager_v1_transfer_function_from_wlr(enum wlr_color_transfer_function tf) {
	switch (tf) {
	case WLR_COLOR_TRANSFER_FUNCTION_SRGB:
		return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4;
	case WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ:
		return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ;
	case WLR_COLOR_TRANSFER_FUNCTION_EXT_LINEAR:
		return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR;
	case WLR_COLOR_TRANSFER_FUNCTION_GAMMA22:
		return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22;
	case WLR_COLOR_TRANSFER_FUNCTION_BT1886:
		return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886;
	}
	return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22;
}

enum wp_color_manager_v1_primaries
wyo_color_manager_v1_primaries_from_wlr(enum wlr_color_named_primaries primaries) {
	switch (primaries) {
	case WLR_COLOR_NAMED_PRIMARIES_SRGB:
		return WP_COLOR_MANAGER_V1_PRIMARIES_SRGB;
	case WLR_COLOR_NAMED_PRIMARIES_BT2020:
		return WP_COLOR_MANAGER_V1_PRIMARIES_BT2020;
	}
	return WP_COLOR_MANAGER_V1_PRIMARIES_SRGB;
}

enum wp_color_manager_v1_transfer_function *
wyo_color_manager_v1_transfer_function_list_from_renderer(struct wlr_renderer *renderer, size_t *len) {
	if (!renderer->features.input_color_transform) {
		*len = 0;
		return NULL;
	}

	const enum wp_color_manager_v1_transfer_function list[] = {
		WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22,
		WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ,
		WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR,
		WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886,
		WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4,
	};

	enum wp_color_manager_v1_transfer_function *out = NULL;
	if (!memdup_crep((void **)&out, list, sizeof(list))) {
		*len = 0;
		return NULL;
	}

	*len = sizeof(list) / sizeof(list[0]);
	return out;
}

enum wp_color_manager_v1_primaries *
wyo_color_manager_v1_primaries_list_from_renderer(struct wlr_renderer *renderer, size_t *len) {
	if (!renderer->features.input_color_transform) {
		*len = 0;
		return NULL;
	}

	const enum wp_color_manager_v1_primaries list[] = {
		WP_COLOR_MANAGER_V1_PRIMARIES_SRGB,
		WP_COLOR_MANAGER_V1_PRIMARIES_BT2020,
	};

	enum wp_color_manager_v1_primaries *out = NULL;
	if (!memdup_crep((void **)&out, list, sizeof(list))) {
		*len = 0;
		return NULL;
	}

	*len = sizeof(list) / sizeof(list[0]);
	return out;
}

#pragma GCC diagnostic pop

/* ------------------------------------------------------------------ */
/* Session lock protocol + compositor integration, ported in-tree   */
/* from wlroots types/session_lock_v1 (MIT licensed).               */
/* ------------------------------------------------------------------ */

static void session_lock_surface_role_commit(struct wyo_surface *surface);
static void session_lock_surface_role_destroy(struct wyo_surface *surface);

static const struct wyo_surface_role session_lock_surface_role = {
	.name = "ext_session_lock_surface_v1",
	.commit = session_lock_surface_role_commit,
	.destroy = session_lock_surface_role_destroy,
};

static const struct ext_session_lock_surface_v1_interface session_lock_surface_impl;

static struct wlr_session_lock_surface_v1 *
session_lock_surface_from_resource(struct wl_resource *resource) {
	if (!wl_resource_instance_of(resource,
			&ext_session_lock_surface_v1_interface,
			&session_lock_surface_impl)) {
		return NULL;
	}
	return wl_resource_get_user_data(resource);
}

struct wlr_session_lock_surface_v1 *
wlr_session_lock_surface_v1_try_from_wlr_surface(
		struct wlr_surface *surface_) {
	struct wyo_surface *surface = (struct wyo_surface *)surface_;
	if (!surface || surface->role != &session_lock_surface_role ||
			surface->role_resource == NULL) {
		return NULL;
	}
	return session_lock_surface_from_resource(surface->role_resource);
}

static void session_lock_surface_ack_configure(struct wl_client *client,
		struct wl_resource *resource, uint32_t serial) {
	struct wlr_session_lock_surface_v1 *surface =
		session_lock_surface_from_resource(resource);
	(void)client;
	if (!surface) {
		return;
	}
	struct wlr_session_lock_surface_v1_configure *configure;
	bool found = false;
	wl_list_for_each(configure, &surface->configure_list, link) {
		if (configure->serial == serial) {
			found = true;
			break;
		}
	}
	if (!found) {
		return;
	}
	surface->current.width = configure->width;
	surface->current.height = configure->height;
	surface->current.configure_serial = serial;
	surface->pending = surface->current;
	struct wlr_session_lock_surface_v1_configure *tmp;
	wl_list_for_each_safe(configure, tmp, &surface->configure_list, link) {
		bool last = configure->serial == serial;
		wl_list_remove(&configure->link);
		free(configure);
		if (last) {
			break;
		}
	}
	surface->configured = true;
}

static void session_lock_surface_request_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_session_lock_surface_v1_interface
		session_lock_surface_impl = {
	.destroy = session_lock_surface_request_destroy,
	.ack_configure = session_lock_surface_ack_configure,
};

static void session_lock_surface_output_destroy(
		struct wl_listener *listener, void *data) {
	struct wlr_session_lock_surface_v1 *surface =
		wl_container_of(listener, surface, output_destroy);
	(void)data;
	wl_resource_destroy(surface->resource);
}

static void session_lock_surface_resource_destroy(
		struct wl_resource *resource) {
	struct wlr_session_lock_surface_v1 *surface =
		session_lock_surface_from_resource(resource);
	if (!surface) {
		return;
	}
	wl_signal_emit_mutable(&surface->events.destroy, surface);
	wl_list_remove(&surface->link);
	wl_list_remove(&surface->output_destroy.link);
	struct wlr_session_lock_surface_v1_configure *configure, *tmp;
	wl_list_for_each_safe(configure, tmp, &surface->configure_list, link) {
		wl_list_remove(&configure->link);
		free(configure);
	}
	free(surface);
}

static void session_lock_surface_role_commit(struct wyo_surface *surface) {
	if (!surface->mapped && wyo_surface_has_buffer(surface)) {
		wyo_surface_map(surface);
	}
}

static void session_lock_surface_role_destroy(struct wyo_surface *surface) {
	struct wlr_session_lock_surface_v1 *lock_surface =
		wlr_session_lock_surface_v1_try_from_wlr_surface((struct wlr_surface *)surface);
	if (!lock_surface) {
		return;
	}
	wl_resource_destroy(lock_surface->resource);
}

uint32_t wlr_session_lock_surface_v1_configure(
		struct wlr_session_lock_surface_v1 *surface,
		uint32_t width, uint32_t height) {
	struct wlr_session_lock_surface_v1_configure *configure =
		calloc(1, sizeof(struct wlr_session_lock_surface_v1_configure));
	if (!configure) {
		return 0;
	}
	configure->serial = ++surface->pending.configure_serial;
	configure->width = width;
	configure->height = height;
	surface->pending.width = width;
	surface->pending.height = height;
	wl_list_insert(&surface->configure_list, &configure->link);
	ext_session_lock_surface_v1_send_configure(surface->resource,
		configure->serial, width, height);
	return configure->serial;
}

static void session_lock_handle_get_lock_surface(struct wl_client *client,
		struct wl_resource *lock_resource, uint32_t id,
		struct wl_resource *surface_resource,
		struct wl_resource *output_resource) {
	struct wlr_session_lock_v1 *lock =
		wl_resource_get_user_data(lock_resource);
	struct wyo_surface *surface =
		wyo_surface_from_resource(surface_resource);
	struct wyo_output *output =
		output_resource ? wyo_output_from_resource(output_resource) : NULL;
	struct wl_resource *resource = wl_resource_create(client,
		&ext_session_lock_surface_v1_interface,
		wl_resource_get_version(lock_resource), id);
	if (!resource) {
		return;
	}
	if (!lock || !surface || !output) {
		wl_resource_set_implementation(resource,
			&session_lock_surface_impl, NULL,
			session_lock_surface_resource_destroy);
		return;
	}

	struct wlr_session_lock_surface_v1 *lock_surface =
		calloc(1, sizeof(struct wlr_session_lock_surface_v1));
	if (!lock_surface) {
		wl_resource_destroy(resource);
		return;
	}
	lock_surface->resource = resource;
	lock_surface->output = (struct wlr_output *)output;
	lock_surface->surface = (struct wlr_surface *)surface;

	if (!wyo_surface_set_role(surface, &session_lock_surface_role,
			resource, EXT_SESSION_LOCK_V1_ERROR_ROLE)) {
		free(lock_surface);
		wl_resource_destroy(resource);
		return;
	}
	wyo_surface_set_role_object(surface, resource);

	wl_resource_set_implementation(resource, &session_lock_surface_impl,
		lock_surface, session_lock_surface_resource_destroy);

	lock_surface->output_destroy.notify =
		session_lock_surface_output_destroy;
	wl_signal_add(&output->events.destroy,
		&lock_surface->output_destroy);

	wl_list_init(&lock_surface->configure_list);
	wl_signal_init(&lock_surface->events.destroy);
	wl_list_insert(&lock->surfaces, &lock_surface->link);

	wl_signal_emit_mutable(&lock->events.new_surface, lock_surface);
}

static void session_lock_handle_unlock_and_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	struct wlr_session_lock_v1 *lock = wl_resource_get_user_data(resource);
	(void)client;
	if (!lock) {
		return;
	}
	wl_signal_emit_mutable(&lock->events.unlock, lock);
}

static void session_lock_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_session_lock_v1_interface session_lock_impl = {
	.destroy = session_lock_handle_destroy,
	.get_lock_surface = session_lock_handle_get_lock_surface,
	.unlock_and_destroy = session_lock_handle_unlock_and_destroy,
};

static void session_lock_resource_destroy(struct wl_resource *resource) {
	struct wlr_session_lock_v1 *lock = wl_resource_get_user_data(resource);
	if (!lock) {
		return;
	}
	struct wlr_session_lock_surface_v1 *surface, *tmp;
	/* Do not wl_resource_destroy() the surfaces here: when this
	 * runs during client teardown, libwayland is already walking
	 * the client's resources and a nested destroy re-enters the
	 * surface destroy callback on freed memory. Detach instead;
	 * libwayland destroys the resources itself right after. */
	wl_list_for_each_safe(surface, tmp, &lock->surfaces, link) {
		wl_resource_set_user_data(surface->resource, NULL);
		wl_list_remove(&surface->link);
		wl_list_remove(&surface->output_destroy.link);
		/* Let scene entries clean up (removes their map listener,
		 * required by surface destroy assertions). */
		wl_signal_emit_mutable(&surface->events.destroy, surface);
		free(surface);
	}
	wl_signal_emit_mutable(&lock->events.destroy, lock);
	free(lock);
}

void wlr_session_lock_v1_send_locked(struct wlr_session_lock_v1 *lock) {
	if (lock->locked_sent) {
		return;
	}
	lock->locked_sent = true;
	ext_session_lock_v1_send_locked(lock->resource);
}

void wlr_session_lock_v1_destroy(struct wlr_session_lock_v1 *lock) {
	if (!lock || !lock->resource) {
		return;
	}
	ext_session_lock_v1_send_finished(lock->resource);
	wl_resource_destroy(lock->resource);
}

static void session_lock_manager_handle_lock(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id) {
	struct wlr_session_lock_manager_v1 *manager =
		wl_resource_get_user_data(manager_resource);
	struct wlr_session_lock_v1 *lock =
		calloc(1, sizeof(struct wlr_session_lock_v1));
	if (!lock) {
		return;
	}
	struct wl_resource *resource = wl_resource_create(client,
		&ext_session_lock_v1_interface,
		wl_resource_get_version(manager_resource), id);
	if (!resource) {
		free(lock);
		return;
	}
	lock->resource = resource;
	wl_list_init(&lock->surfaces);
	wl_signal_init(&lock->events.new_surface);
	wl_signal_init(&lock->events.unlock);
	wl_signal_init(&lock->events.destroy);
	wl_resource_set_implementation(resource, &session_lock_impl, lock,
		session_lock_resource_destroy);
	wl_signal_emit_mutable(&manager->events.new_lock, lock);
}

static void session_lock_manager_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_session_lock_manager_v1_interface
		session_lock_manager_impl = {
	.destroy = session_lock_manager_handle_destroy,
	.lock = session_lock_manager_handle_lock,
};

static void session_lock_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_session_lock_manager_v1 *manager = data;
	struct wl_resource *resource = wl_resource_create(client,
		&ext_session_lock_manager_v1_interface, version, id);
	if (!resource) {
		return;
	}
	wl_resource_set_implementation(resource, &session_lock_manager_impl,
		manager, NULL);
}

static void session_lock_manager_display_destroy(
		struct wl_listener *listener, void *data) {
	struct wlr_session_lock_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	(void)data;
	wl_global_destroy(manager->global);
	free(manager);
}

struct wlr_session_lock_manager_v1 *wlr_session_lock_manager_v1_create(
		struct wl_display *display) {
	struct wlr_session_lock_manager_v1 *manager =
		calloc(1, sizeof(struct wlr_session_lock_manager_v1));
	if (!manager) {
		return NULL;
	}
	manager->global = wl_global_create(display,
		&ext_session_lock_manager_v1_interface, 1, manager,
		session_lock_manager_bind);
	if (!manager->global) {
		free(manager);
		return NULL;
	}
	wl_signal_init(&manager->events.new_lock);
	wl_signal_init(&manager->events.destroy);

	manager->display_destroy.notify = session_lock_manager_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

/* --- compositor integration --- */

struct session_lock_scene_surface {
	struct wlr_session_lock_surface_v1 *lock_surface;
	struct wyo_scene_tree *tree;
	struct wl_listener destroy;
	struct wl_listener map;
	struct wl_list link;
};

static void session_lock_scene_surface_destroy(
		struct wl_listener *listener, void *data) {
	struct session_lock_scene_surface *entry =
		wl_container_of(listener, entry, destroy);
	(void)data;
	wl_list_remove(&entry->link);
	wl_list_remove(&entry->destroy.link);
	wl_list_remove(&entry->map.link);
	if (entry->tree) {
		wyo_scene_node_destroy(&entry->tree->node);
	}
	free(entry);
}

static void session_lock_scene_surface_map(
		struct wl_listener *listener, void *data) {
	struct session_lock_scene_surface *entry =
		wl_container_of(listener, entry, map);
	(void)data;
	Server *server = entry->lock_surface->data;
	if (!server || !entry->lock_surface->surface) {
		return;
	}
	server_focus_surface(server, (struct wyo_surface *)entry->lock_surface->surface);
	if (server->seat && !server->active_keyboard) {
		static const struct wlr_keyboard_modifiers empty_mods = {0};
		wyo_seat_keyboard_notify_enter(server->seat,
			(struct wyo_surface *)entry->lock_surface->surface, NULL, 0, &empty_mods);
	}
}

static void session_lock_check_locked(Server *server) {
	if (!server->session_lock || server->session_lock->locked_sent) {
		return;
	}
	struct Output *output;
	wl_list_for_each(output, &server->outputs, link) {
		bool found = false;
		struct wlr_session_lock_surface_v1 *surface;
		wl_list_for_each(surface, &server->session_lock->surfaces, link) {
			if (surface->output == (struct wlr_output *)output->wyo_output) {
				found = true;
				break;
			}
		}
		if (!found) {
			return;
		}
	}
	wlr_session_lock_v1_send_locked(server->session_lock);
}

static void session_lock_teardown(Server *server, bool destroy_lock_obj) {
	struct session_lock_scene_surface *entry, *tmp;
	wl_list_for_each_safe(entry, tmp, &server->lock_scene_surfaces, link) {
		if (entry->tree) {
			wyo_scene_node_destroy(&entry->tree->node);
			entry->tree = NULL;
		}
	}
	server->locked = false;
	struct wlr_session_lock_v1 *lock = server->session_lock;
	server->session_lock = NULL;
	if (server->prev_focused_view && server->prev_focused_view->mapped) {
		server_focus_view(server, server->prev_focused_view);
	} else {
		server_focus_view(server, NULL);
	}
	server->prev_focused_view = NULL;
	/* Destroyed lock trees must damage their full area, or the
	 * headless/DRM swapchain keeps stale lock pixels in regions
	 * no other content covers. Use the scene-output damage API so
	 * pending_commit_damage (not just the ring) is updated. */
	Output *out;
	wl_list_for_each(out, &server->outputs, link) {
		if (out->scene_output) {
			wyo_scene_output_damage_whole(out->scene_output);
		}
	}
	server_arrange(server);
	(void)destroy_lock_obj;
	if (lock) {
		wlr_session_lock_v1_destroy(lock);
	}
}

static void handle_session_lock_new_surface(
		struct wl_listener *listener, void *data) {
	Server *server = wl_container_of(listener, server, session_lock_new_surface);
	struct wlr_session_lock_surface_v1 *lock_surface = data;
	if (!server || !lock_surface || !lock_surface->surface) {
		return;
	}
	struct session_lock_scene_surface *entry =
		calloc(1, sizeof(struct session_lock_scene_surface));
	if (!entry) {
		return;
	}
	entry->lock_surface = lock_surface;
	lock_surface->data = server;
	entry->tree = wyo_scene_subsurface_tree_create(server->lock_tree,
		(struct wyo_surface *)lock_surface->surface);
	if (!entry->tree) {
		free(entry);
		return;
	}
	struct wyo_output *out = (struct wyo_output *)lock_surface->output;
	if (out) {
		struct wlr_box box = {0};
		wyo_output_layout_get_box(server->output_layout, out, &box);
		wyo_scene_node_set_position(&entry->tree->node, box.x, box.y);
		wlr_session_lock_surface_v1_configure(lock_surface,
			(uint32_t)(box.width > 0 ? box.width : 1280),
			(uint32_t)(box.height > 0 ? box.height : 720));
	}
	entry->destroy.notify = session_lock_scene_surface_destroy;
	wl_signal_add(&lock_surface->events.destroy, &entry->destroy);
	entry->map.notify = session_lock_scene_surface_map;
	wl_signal_add(&lock_surface->surface->events.map, &entry->map);
	wl_list_insert(&server->lock_scene_surfaces, &entry->link);
	if (lock_surface->surface->mapped) {
		session_lock_scene_surface_map(&entry->map, NULL);
	}
	session_lock_check_locked(server);
}

static void handle_session_lock_unlock(
		struct wl_listener *listener, void *data) {
	Server *server = wl_container_of(listener, server, session_lock_unlock);
	struct wlr_session_lock_v1 *lock = data;
	(void)lock;
	if (server->session_lock) {
		session_lock_teardown(server, true);
	}
}

static void handle_session_lock_destroy(
		struct wl_listener *listener, void *data) {
	Server *server = wl_container_of(listener, server, session_lock_destroy);
	struct wlr_session_lock_v1 *lock = data;
	(void)lock;
	/* Lock client died without unlocking: STAY locked (blank
	 * outputs). A new locker can take over and unlock. */
	if (server->session_lock == lock) {
		server->session_lock = NULL;
	}
}

static void handle_session_lock_new_lock(
		struct wl_listener *listener, void *data) {
	Server *server = wl_container_of(listener, server, session_lock_new_lock);
	struct wlr_session_lock_v1 *lock = data;
	if (!server || !lock) {
		return;
	}
	if (server->session_lock && server->session_lock != lock) {
		/* Previous locker died; take over with the new lock. */
		server->session_lock = lock;
	} else {
		server->session_lock = lock;
		server->prev_focused_view = server->focused_view;
		server->locked = true;
	}
	server->session_lock_new_surface.notify = handle_session_lock_new_surface;
	wl_signal_add(&lock->events.new_surface, &server->session_lock_new_surface);
	server->session_lock_unlock.notify = handle_session_lock_unlock;
	wl_signal_add(&lock->events.unlock, &server->session_lock_unlock);
	server->session_lock_destroy.notify = handle_session_lock_destroy;
	wl_signal_add(&lock->events.destroy, &server->session_lock_destroy);
	lock->data = server;
	session_lock_check_locked(server);
}

/*
 * xdg-toplevel-tag-v1 and xdg-system-bell-v1, ported in-tree from
 * wlroots 0.20.2 (MIT).
 */

static void xdg_tag_manager_display_destroy(struct wl_listener *listener, void *data) {
	struct wlr_xdg_toplevel_tag_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	(void)data;
	wl_signal_emit_mutable(&manager->events.destroy, manager);
	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

static void xdg_toplevel_tag_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static void xdg_toplevel_tag_handle_set_tag(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *toplevel_resource,
		const char *tag) {
	(void)client;
	struct wlr_xdg_toplevel_tag_manager_v1 *manager =
		wl_resource_get_user_data(resource);
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(toplevel_resource);
	char *tmp = strdup(tag ? tag : "");
	if (!tmp) {
		wl_resource_post_no_memory(resource);
		return;
	}
	free(toplevel->tag);
	toplevel->tag = tmp;
	struct wlr_xdg_toplevel_tag_manager_v1_set_tag_event event = {
		.toplevel = (struct wlr_xdg_toplevel *)toplevel,
		.tag = toplevel->tag,
	};
	wl_signal_emit_mutable(&toplevel->events.set_tag, toplevel);
	wl_signal_emit_mutable(&manager->events.set_tag, &event);
}

static void xdg_toplevel_tag_handle_set_description(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *toplevel_resource,
		const char *description) {
	(void)client;
	struct wlr_xdg_toplevel_tag_manager_v1 *manager =
		wl_resource_get_user_data(resource);
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(toplevel_resource);
	char *tmp = strdup(description ? description : "");
	if (!tmp) {
		wl_resource_post_no_memory(resource);
		return;
	}
	free(toplevel->description);
	toplevel->description = tmp;
	struct wlr_xdg_toplevel_tag_manager_v1_set_description_event event = {
		.toplevel = (struct wlr_xdg_toplevel *)toplevel,
		.description = toplevel->description,
	};
	wl_signal_emit_mutable(&toplevel->events.set_description, toplevel);
	wl_signal_emit_mutable(&manager->events.set_description, &event);
}

static const struct xdg_toplevel_tag_manager_v1_interface xdg_tag_manager_impl = {
	.destroy = xdg_toplevel_tag_handle_destroy,
	.set_toplevel_tag = xdg_toplevel_tag_handle_set_tag,
	.set_toplevel_description = xdg_toplevel_tag_handle_set_description,
};

static void xdg_tag_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wl_resource *resource = wl_resource_create(client,
			&xdg_toplevel_tag_manager_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &xdg_tag_manager_impl, data, NULL);
}

struct wlr_xdg_toplevel_tag_manager_v1 *wlr_xdg_toplevel_tag_manager_v1_create(
		struct wl_display *display, uint32_t version) {
	struct wlr_xdg_toplevel_tag_manager_v1 *manager = calloc(1, sizeof(*manager));
	if (!manager) {
		return NULL;
	}
	if (version > 1) {
		version = 1;
	}
	manager->global = wl_global_create(display,
			&xdg_toplevel_tag_manager_v1_interface, version, manager,
			xdg_tag_manager_bind);
	if (!manager->global) {
		free(manager);
		return NULL;
	}
	wl_signal_init(&manager->events.set_tag);
	wl_signal_init(&manager->events.set_description);
	wl_signal_init(&manager->events.destroy);
	manager->display_destroy.notify = xdg_tag_manager_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);
	return manager;
}

static void xdg_bell_display_destroy(struct wl_listener *listener, void *data) {
	struct wlr_xdg_system_bell_v1 *bell =
		wl_container_of(listener, bell, display_destroy);
	(void)data;
	wl_signal_emit_mutable(&bell->events.destroy, bell);
	wl_list_remove(&bell->display_destroy.link);
	wl_global_destroy(bell->global);
	free(bell);
}

static void xdg_bell_handle_ring(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *surface_resource) {
	struct wlr_xdg_system_bell_v1 *bell = wl_resource_get_user_data(resource);
	struct wlr_xdg_system_bell_v1_ring_event event = {
		.client = client,
		.surface = surface_resource
			? (struct wlr_surface *)wyo_surface_from_resource(surface_resource)
			: NULL,
	};
	wl_signal_emit_mutable(&bell->events.ring, &event);
	/* wyoWM has no sound server: visual feedback via the existing
	 * demands-attention border pulse on the bell's window. */
	if (event.surface && tablet_forward_server) {
		struct wyo_surface *surface = (struct wyo_surface *)event.surface;
		View *view;
		wl_list_for_each(view, &tablet_forward_server->views, link) {
			if (view->type == VIEW_TYPE_XDG && view->xdg.xdg_surface &&
					view->xdg.xdg_surface->surface == surface) {
				view->demands_attention = true;
				break;
			}
		}
	}
	wlr_log(WLR_INFO, "xdg-system-bell: ring%s", event.surface ? " (surface)" : "");
}

static void xdg_bell_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct xdg_system_bell_v1_interface xdg_bell_impl = {
	.destroy = xdg_bell_handle_destroy,
	.ring = xdg_bell_handle_ring,
};

static void xdg_bell_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wl_resource *resource = wl_resource_create(client,
			&xdg_system_bell_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &xdg_bell_impl, data, NULL);
}

struct wlr_xdg_system_bell_v1 *wlr_xdg_system_bell_v1_create(
		struct wl_display *display, uint32_t version) {
	struct wlr_xdg_system_bell_v1 *bell = calloc(1, sizeof(*bell));
	if (!bell) {
		return NULL;
	}
	if (version > 1) {
		version = 1;
	}
	bell->global = wl_global_create(display,
			&xdg_system_bell_v1_interface, version, bell, xdg_bell_bind);
	if (!bell->global) {
		free(bell);
		return NULL;
	}
	wl_signal_init(&bell->events.destroy);
	wl_signal_init(&bell->events.ring);
	bell->display_destroy.notify = xdg_bell_display_destroy;
	wl_display_add_destroy_listener(display, &bell->display_destroy);
	return bell;
}

/*
 * xdg-dialog-v1, ported in-tree from wlroots 0.20.2 (MIT).
 * One dialog object per toplevel; set_modal/unset_modal toggle the
 * modal flag and emit set_modal. wyoWM policy: a modal dialog is
 * raised above its parent (when it has one); clients filter parent
 * events themselves per protocol.
 */

static void xdg_dialog_toplevel_destroy(struct wl_listener *listener, void *data) {
	struct wlr_xdg_dialog_v1 *dialog =
		wl_container_of(listener, dialog, xdg_toplevel_destroy);
	(void)data;
	/* The resource destroy callback frees the dialog and unlinks
	 * this listener; do not touch dialog after this call. */
	if (dialog->resource) {
		wl_resource_destroy(dialog->resource);
	}
}

static void xdg_dialog_resource_destroy(struct wl_resource *resource) {
	struct wlr_xdg_dialog_v1 *dialog = wl_resource_get_user_data(resource);
	if (!dialog) {
		return;
	}
	dialog->resource = NULL;
	wl_signal_emit_mutable(&dialog->events.destroy, dialog);
	struct wyo_xdg_toplevel *toplevel =
		(struct wyo_xdg_toplevel *)dialog->xdg_toplevel;
	if (toplevel && toplevel->dialog == dialog) {
		toplevel->dialog = NULL;
	}
	wl_list_remove(&dialog->xdg_toplevel_destroy.link);
	free(dialog);
}

static void xdg_dialog_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static void xdg_dialog_raise(View *view) {
	if (!view || !view->root_tree) {
		return;
	}
	/* Raise above siblings: re-insert as last child of its parent. */
	struct wyo_scene_node *node = &view->root_tree->node;
	if (node->parent) {
		wl_list_remove(&node->link);
		wl_list_insert(node->parent->children.prev, &node->link);
	}
}

static View *view_for_toplevel(struct wyo_xdg_toplevel *toplevel) {
	if (!tablet_forward_server) {
		return NULL;
	}
	View *view;
	wl_list_for_each(view, &tablet_forward_server->views, link) {
		if (view->type == VIEW_TYPE_XDG && view->xdg.toplevel == toplevel) {
			return view;
		}
	}
	return NULL;
}

static void xdg_dialog_handle_set_modal(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	struct wlr_xdg_dialog_v1 *dialog = wl_resource_get_user_data(resource);
	if (!dialog) {
		return;
	}
	dialog->modal = true;
	wl_signal_emit_mutable(&dialog->events.set_modal, dialog);
	xdg_dialog_raise(view_for_toplevel(
		(struct wyo_xdg_toplevel *)dialog->xdg_toplevel));
}

static void xdg_dialog_handle_unset_modal(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	struct wlr_xdg_dialog_v1 *dialog = wl_resource_get_user_data(resource);
	if (!dialog) {
		return;
	}
	dialog->modal = false;
	wl_signal_emit_mutable(&dialog->events.set_modal, dialog);
}

static const struct xdg_dialog_v1_interface xdg_dialog_impl = {
	.destroy = xdg_dialog_handle_destroy,
	.set_modal = xdg_dialog_handle_set_modal,
	.unset_modal = xdg_dialog_handle_unset_modal,
};

static void xdg_wm_dialog_display_destroy(struct wl_listener *listener, void *data) {
	struct wlr_xdg_wm_dialog_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	(void)data;
	wl_signal_emit_mutable(&manager->events.destroy, manager);
	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

static void xdg_wm_dialog_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static void xdg_wm_dialog_handle_get(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *toplevel_resource) {
	struct wlr_xdg_wm_dialog_v1 *manager = wl_resource_get_user_data(resource);
	struct wyo_xdg_toplevel *toplevel =
		wyo_xdg_toplevel_from_resource(toplevel_resource);
	if (toplevel->dialog) {
		wl_resource_post_error(resource,
			XDG_WM_DIALOG_V1_ERROR_ALREADY_USED,
			"a dialog object already exists for this toplevel");
		return;
	}
	struct wlr_xdg_dialog_v1 *dialog = calloc(1, sizeof(*dialog));
	if (!dialog) {
		wl_resource_post_no_memory(resource);
		return;
	}
	dialog->resource = wl_resource_create(client,
			&xdg_dialog_v1_interface, wl_resource_get_version(resource), id);
	if (!dialog->resource) {
		free(dialog);
		wl_client_post_no_memory(client);
		return;
	}
	dialog->xdg_toplevel = (struct wlr_xdg_toplevel *)toplevel;
	wl_signal_init(&dialog->events.destroy);
	wl_signal_init(&dialog->events.set_modal);
	wl_resource_set_implementation(dialog->resource, &xdg_dialog_impl, dialog,
		xdg_dialog_resource_destroy);
	dialog->xdg_toplevel_destroy.notify = xdg_dialog_toplevel_destroy;
	wl_signal_add(&toplevel->events.destroy, &dialog->xdg_toplevel_destroy);
	toplevel->dialog = dialog;
	wl_signal_emit_mutable(&manager->events.new_dialog, dialog);
}

static const struct xdg_wm_dialog_v1_interface xdg_wm_dialog_impl = {
	.destroy = xdg_wm_dialog_handle_destroy,
	.get_xdg_dialog = xdg_wm_dialog_handle_get,
};

static void xdg_wm_dialog_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wl_resource *resource = wl_resource_create(client,
			&xdg_wm_dialog_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &xdg_wm_dialog_impl, data, NULL);
}

struct wlr_xdg_wm_dialog_v1 *wlr_xdg_wm_dialog_v1_create(
		struct wl_display *display, uint32_t version) {
	struct wlr_xdg_wm_dialog_v1 *manager = calloc(1, sizeof(*manager));
	if (!manager) {
		return NULL;
	}
	if (version > 1) {
		version = 1;
	}
	manager->global = wl_global_create(display,
			&xdg_wm_dialog_v1_interface, version, manager, xdg_wm_dialog_bind);
	if (!manager->global) {
		free(manager);
		return NULL;
	}
	wl_signal_init(&manager->events.destroy);
	wl_signal_init(&manager->events.new_dialog);
	manager->display_destroy.notify = xdg_wm_dialog_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);
	return manager;
}

struct wlr_xdg_dialog_v1 *wlr_xdg_dialog_v1_try_from_wlr_xdg_toplevel(
		struct wlr_xdg_toplevel *xdg_toplevel) {
	if (!xdg_toplevel) {
		return NULL;
	}
	return ((struct wyo_xdg_toplevel *)xdg_toplevel)->dialog;
}

/*
 * ext-background-effect-v1, ported in-tree from wlroots 0.20.2 (MIT).
 * Clients request a blurred backdrop behind a surface region; wyoWM
 * feeds the region into its existing blur pipeline (radius 16,
 * strength 1.0 for protocol-driven blur without a config rule).
 */

struct bg_effect_surface {
	struct wl_resource *resource;
	struct wyo_surface *surface;
	struct wl_listener surface_destroy;
};

struct bg_effect_manager {
	struct wl_global *global;
	struct wl_listener display_destroy;
};

static const struct ext_background_effect_surface_v1_interface bg_effect_surface_impl;

static struct bg_effect_surface *bg_effect_from_resource(
		struct wl_resource *resource) {
	if (!wl_resource_instance_of(resource,
			&ext_background_effect_surface_v1_interface,
			&bg_effect_surface_impl)) {
		return NULL;
	}
	return wl_resource_get_user_data(resource);
}

static void bg_effect_cleanup(struct bg_effect_surface *effect) {
	if (!effect) {
		return;
	}
	if (effect->surface) {
		struct wyo_surface *surface = effect->surface;
		if (surface->bg_effect == effect) {
			surface->bg_effect = NULL;
		}
		wl_list_remove(&effect->surface_destroy.link);
		/* Removing the effect: clear pending region (applied on
		 * next commit, double-buffered per protocol). */
		pixman_region32_clear(&surface->bg_blur_pending);
		surface->bg_blur_has_pending = true;
		effect->surface = NULL;
	}
	wl_resource_set_user_data(effect->resource, NULL);
	free(effect);
}

static void bg_effect_handle_surface_destroy(struct wl_listener *listener,
		void *data) {
	struct bg_effect_surface *effect =
		wl_container_of(listener, effect, surface_destroy);
	(void)data;
	/* Surface is going away: detach without touching its regions
	 * (they are finalized by the surface destroy path). */
	effect->surface = NULL;
	wl_list_remove(&effect->surface_destroy.link);
	if (effect->resource) {
		wl_resource_destroy(effect->resource);
	}
}

static void bg_effect_handle_resource_destroy(struct wl_resource *resource) {
	bg_effect_cleanup(bg_effect_from_resource(resource));
}

static void bg_effect_surface_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static void bg_effect_surface_handle_set_blur_region(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *region_resource) {
	(void)client;
	struct bg_effect_surface *effect = bg_effect_from_resource(resource);
	if (!effect) {
		return;
	}
	if (!effect->surface) {
		wl_resource_post_error(resource,
			EXT_BACKGROUND_EFFECT_SURFACE_V1_ERROR_SURFACE_DESTROYED,
			"surface has been destroyed");
		return;
	}
	struct wyo_surface *surface = effect->surface;
	pixman_region32_clear(&surface->bg_blur_pending);
	if (region_resource) {
		const pixman_region32_t *region =
			wyo_region_from_resource(region_resource);
		pixman_region32_copy(&surface->bg_blur_pending, region);
		if (surface->current.width > 0 && surface->current.height > 0) {
			pixman_region32_intersect_rect(&surface->bg_blur_pending,
				&surface->bg_blur_pending, 0, 0,
				surface->current.width, surface->current.height);
		}
	}
	surface->bg_blur_has_pending = true;
}

static const struct ext_background_effect_surface_v1_interface bg_effect_surface_impl = {
	.destroy = bg_effect_surface_handle_destroy,
	.set_blur_region = bg_effect_surface_handle_set_blur_region,
};

static void bg_effect_manager_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static void bg_effect_manager_handle_get(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *surface_resource) {
	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);
	if (surface->bg_effect) {
		wl_resource_post_error(resource,
			EXT_BACKGROUND_EFFECT_MANAGER_V1_ERROR_BACKGROUND_EFFECT_EXISTS,
			"surface already has a background effect");
		return;
	}
	struct bg_effect_surface *effect = calloc(1, sizeof(*effect));
	if (!effect) {
		wl_client_post_no_memory(client);
		return;
	}
	effect->resource = wl_resource_create(client,
			&ext_background_effect_surface_v1_interface,
			wl_resource_get_version(resource), id);
	if (!effect->resource) {
		free(effect);
		wl_client_post_no_memory(client);
		return;
	}
	effect->surface = surface;
	effect->surface_destroy.notify = bg_effect_handle_surface_destroy;
	wl_signal_add(&surface->events.destroy, &effect->surface_destroy);
	wl_resource_set_implementation(effect->resource, &bg_effect_surface_impl,
		effect, bg_effect_handle_resource_destroy);
	surface->bg_effect = effect;
}

static const struct ext_background_effect_manager_v1_interface bg_effect_manager_impl = {
	.destroy = bg_effect_manager_handle_destroy,
	.get_background_effect = bg_effect_manager_handle_get,
};

static void bg_effect_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wl_resource *resource = wl_resource_create(client,
			&ext_background_effect_manager_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &bg_effect_manager_impl, data, NULL);
	ext_background_effect_manager_v1_send_capabilities(resource,
		EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR);
}

static void bg_effect_manager_display_destroy(struct wl_listener *listener,
		void *data) {
	struct bg_effect_manager *manager =
		wl_container_of(listener, manager, display_destroy);
	(void)data;
	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

void wyo_background_effect_create(struct wl_display *display) {
	struct bg_effect_manager *manager = calloc(1, sizeof(*manager));
	if (!manager) {
		return;
	}
	manager->global = wl_global_create(display,
			&ext_background_effect_manager_v1_interface, 1, manager,
			bg_effect_manager_bind);
	if (!manager->global) {
		free(manager);
		return;
	}
	manager->display_destroy.notify = bg_effect_manager_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);
}
