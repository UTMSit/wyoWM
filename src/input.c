#include "input.h"
#include "server.h"
#include "view.h"
#include "output.h"
#include "layout.h"
#include "wyoconf.h"
#include "layer.h"
#include "listener.h"
#include <wlr/types/wlr_layer_shell_v1.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <limits.h>
#include "compat.h"
#include <xkbcommon/xkbcommon.h>
#include <wlr/types/wlr_pointer.h>
#include <math.h>

#define BIND_MODIFIER_MASK (WLR_MODIFIER_SHIFT | WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO)

#ifdef __NetBSD__
static bool netbsd_switch_screen(unsigned vt);
#endif

static void direction_to_delta(int dir, int *dx, int *dy) {
    if (dx) *dx = 0;
    if (dy) *dy = 0;

    if (dir == 0) {
        if (dx) *dx = -1;
    } else if (dir == 1) {
        if (dy) *dy = 1;
    } else if (dir == 2) {
        if (dy) *dy = -1;
    } else if (dir == 3) {
        if (dx) *dx = 1;
    }
}

static bool spawn_command(const char *command) {
    pid_t pid = fork();
    if (pid < 0) return false;

    if (pid == 0) {
        pid_t grandchild = fork();

        if (grandchild == 0) {
            setsid();

            int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                if (devnull > STDERR_FILENO) {
                    close(devnull);
                }
            }

            int logfile = open("/tmp/wyowm-spawn.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (logfile >= 0) {
                dup2(logfile, STDOUT_FILENO);
                dup2(logfile, STDERR_FILENO);
                if (logfile > STDERR_FILENO) {
                    close(logfile);
                }
            }

            execl("/bin/sh", "sh", "-c", command, (char *)0);
            _exit(127);
        }

        _exit(grandchild < 0 ? 126 : 0);
    }

    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            break;
        }
    }

    return true;
}

void input_spawn_command(const char *command) {
	spawn_command(command);
}

static Output *find_output_in_direction(Server *server, Output *current, int dir) {
    if (!server || !current) return NULL;

    Output *best = NULL;
    int best_dist = INT_MAX;

    Output *o;
    wl_list_for_each(o, &server->outputs, link) {
        if (o == current || o->width <= 0 || o->height <= 0) continue;

        bool h_overlap = o->y < current->y + current->height &&
                         o->y + o->height > current->y;
        bool v_overlap = o->x < current->x + current->width &&
                         o->x + o->width > current->x;

        int dist = INT_MAX;

        if (dir == 0) {
            if (o->x + o->width <= current->x && h_overlap) {
                dist = current->x - (o->x + o->width);
            }
        } else if (dir == 1) {
            if (o->y >= current->y + current->height && v_overlap) {
                dist = o->y - (current->y + current->height);
            }
        } else if (dir == 2) {
            if (o->y + o->height <= current->y && h_overlap) {
                dist = current->y - (o->y + o->height);
            }
        } else if (dir == 3) {
            if (o->x >= current->x + current->width && v_overlap) {
                dist = o->x - (current->x + current->width);
            }
        }

        if (dist != INT_MAX && dist < best_dist) {
            best_dist = dist;
            best = o;
        }
    }

    return best;
}

static void focus_output_direction(Server *server, int dir) {
	Output *current = server->active_output;
	if (!current && server->focused_view) {
		current = server->focused_view->output;
	}
	if (!current && !wl_list_empty(&server->outputs)) {
		current = wl_container_of(server->outputs.next, current, link);
	}
	if (!current) return;
	Output *target = find_output_in_direction(server, current, dir);
	if (!target) return;
	View *view = NULL;
	if (target->active_workspace) {
		view = dwindle_focused_view(&target->active_workspace->layout);
		if (!view) view = dwindle_first_view(&target->active_workspace->layout);
	}
	if (view) {
		server_focus_view(server, view);
		return;
	}
	server->active_output = target;
	if (server->cursor) {
		wlr_cursor_warp(
			server->cursor,
			NULL,
			target->x + target->width / 2,
            target->y + target->height / 2
        );
        input_mark_cursor_output(server);
    }
	server_focus_view(server, NULL);
	wlr_seat_pointer_clear_focus(server->seat);
	wlr_seat_keyboard_notify_clear_focus(server->seat);
}

static void focus_direction(Server *server, int dir) {
	int dx = 0;
	int dy = 0;
	direction_to_delta(dir, &dx, &dy);
	View *current = server->focused_view;
	if (current && current->output && current->workspace && !current->floating && !current->fullscreen) {
		DwindleLayout *layout = &current->workspace->layout;
		dwindle_move_focus(layout, dx, dy);
		View *next = dwindle_focused_view(layout);
		if (next && next != current) {
			server_focus_view(server, next);
			return;
		}
	}
	focus_output_direction(server, dir);
}

static void move_view_to_output_direction(Server *server, int dir) {
    View *view = server->focused_view;
    if (!view) return;

    Output *source = view->output ? view->output : server->active_output;
    Output *target = find_output_in_direction(server, source, dir);

    if (!target) {
        if (view->floating && !view->fullscreen) {
            int dx = 0;
            int dy = 0;
            direction_to_delta(dir, &dx, &dy);
            view_move_by(view, dx * 40, dy * 40);
        }
        return;
    }

    if (view->workspace && target->active_workspace &&
        view->workspace != target->active_workspace) {
        workspace_remove_view(view->workspace, view);
    }

    if (target->active_workspace) {
        view->workspace = target->active_workspace;
    }

    if (view->fullscreen) {
        view->output = target;
        view_set_geometry(view, 0, 0, target->width, target->height);
        server_focus_view(server, view);
        server_arrange(server);
        return;
    }

    if (view->tiled && source && source->active_workspace) {
		dwindle_remove_view(&source->active_workspace->layout, view);
		view->tiled = false;
	}

    view->output = target;

    if (view->floating) {
        int width = view->width > 0 ? view->width : 800;
        int height = view->height > 0 ? view->height : 600;
        int x = (target->width - width) / 2;
        int y = (target->height - height) / 2;
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        view_set_geometry(view, x, y, width, height);
    } else if (target->active_workspace) {
		dwindle_add_view(&target->active_workspace->layout, view);
		view->tiled = true;
	}

    server_focus_view(server, view);
    server_arrange(server);
}

static void move_view_in_direction(Server *server, int dir) {
    View *view = server->focused_view;
    if (!view || view->fullscreen) return;

    int dx = 0;
    int dy = 0;
    direction_to_delta(dir, &dx, &dy);

    if (view->floating) {
        view_move_by(view, dx * 40, dy * 40);
        return;
    }

   	if (view->tiled && view->workspace) {
		dwindle_focus(&view->workspace->layout, view);
		if (dwindle_move_view(&view->workspace->layout, dx, dy)) {
			View *moved = dwindle_focused_view(&view->workspace->layout);
            if (moved) {
                server_focus_view(server, moved);
            }
            server_arrange(server);
            return;
        }
    }

    move_view_to_output_direction(server, dir);
}

static void resize_view_in_direction(Server *server, int dir) {
    View *view = server->focused_view;
    if (!view || view->fullscreen) return;

    int dx = 0;
    int dy = 0;
    direction_to_delta(dir, &dx, &dy);

    dx *= 40;
    dy *= 40;

    if (view->tiled && view->workspace) {
		dwindle_resize(&view->workspace->layout, dx, dy);
        wlr_output_schedule_frame(view->output->wlr_output);
        return;
    }

    int offset_x = 0;
    int offset_y = 0;

    if (view->output) {
        offset_x = view->output->x;
        offset_y = view->output->y;
    }

    int rel_x = view->x - offset_x;
    int rel_y = view->y - offset_y;

    int new_width = view->width + dx;
    int new_height = view->height + dy;

    if (new_width < 100) new_width = 100;
    if (new_height < 100) new_height = 100;

    view_set_geometry(view, rel_x, rel_y, new_width, new_height);
}

static bool handle_keybind_action(Server *server, const ConfigKeybind *bind) {
    switch (bind->action) {
    case ACTION_NONE:
        return true;

    case ACTION_EXEC:
        if (bind->command) {
            spawn_command(bind->command);
        }
        return true;

    case ACTION_CLOSE:
        if (server->focused_view) {
            view_close(server->focused_view);
        }
        return true;

    case ACTION_QUIT:
        wl_display_terminate(server->display);
        return true;

    case ACTION_WORKSPACE: {
            Output *out = server->active_output;

            if (!out && server->focused_view) {
                out = server->focused_view->output;
            }

            if (!out && !wl_list_empty(&server->outputs)) {
                out = wl_container_of(server->outputs.next, out, link);
            }

            if (out) {
                server_switch_workspace(server, out, bind->arg);
            }

            return true;
        }

        case ACTION_SWITCH_VT:
    #ifdef __NetBSD__
            netbsd_switch_screen((unsigned)bind->arg);
    #else
            if (server->session) {
                wlr_session_change_vt(server->session, (unsigned)bind->arg);
            }
    #endif
            return true;

    case ACTION_TOGGLE_FLOATING: {
        View *view = server->focused_view;
        if (!view || view->fullscreen) return true;

        if (!view->output) {
            view->output = server->active_output;
        }

        if (!view->output) return true;

      		if (view->tiled && view->workspace) {
			dwindle_remove_view(&view->workspace->layout, view);
			view->tiled = false;
			view->floating = true;
			if (view->width >= view->output->width - 16 &&
			    view->height >= view->output->height - 16) {
				int width = view->output->width * 8 / 10;
				int height = view->output->height * 8 / 10;
				int x = (view->output->width - width) / 2;
				int y = (view->output->height - height) / 2;
				if (x < 0) x = 0;
				if (y < 0) y = 0;
				view_set_geometry(view, x, y, width, height);
			}
			server_arrange(server);
		} else if (view->floating) {
			view->floating = false;
			if (view->workspace) {
				dwindle_add_view(&view->workspace->layout, view);
				view->tiled = true;
				server_arrange(server);
			}
		}

        return true;
    }

    case ACTION_TOGGLE_FULLSCREEN:
        if (server->focused_view) {
            view_toggle_fullscreen(server->focused_view);
        }
        return true;

    case ACTION_CENTER:
        if (server->focused_view) {
            view_center(server->focused_view);
            server_arrange(server);
        }
        return true;

    case ACTION_FOCUS_DIRECTION:
        focus_direction(server, bind->arg);
        return true;

    case ACTION_MOVE_DIRECTION:
        move_view_in_direction(server, bind->arg);
        return true;

    case ACTION_MOVE_OUTPUT_DIRECTION:
        move_view_to_output_direction(server, bind->arg);
        return true;

    case ACTION_RESIZE_DIRECTION:
        resize_view_in_direction(server, bind->arg);
        return true;
    }

    return false;
}

static bool handle_keybind_event(Server *server, uint32_t modifiers,
                                 uint32_t keycode,
                                 const xkb_keysym_t *syms, int nsyms) {
    ConfigKeybind *bind;

    wl_list_for_each(bind, &server->config.keybinds, link) {
        if ((modifiers & BIND_MODIFIER_MASK) != bind->modifiers) {
            continue;
        }

        bool match = false;

        if (bind->keycode != 0 && bind->keycode == keycode) {
            match = true;
        }

        if (!match && bind->keysym != XKB_KEY_NoSymbol && syms) {
            for (int i = 0; i < nsyms; i++) {
                xkb_keysym_t lower = xkb_keysym_to_lower(syms[i]);

                if (bind->keysym == lower || bind->keysym == syms[i]) {
                    match = true;
                    break;
                }
            }
        }

        if (match && handle_keybind_action(server, bind)) {
            return true;
        }
    }

    return false;
}

static View *view_from_surface(Server *server, struct wlr_surface *surface) {
    if (!surface) return NULL;

    struct wlr_surface *root = wlr_surface_get_root_surface(surface);
    if (!root) return NULL;

    View *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->type == VIEW_TYPE_XDG &&
            view->mapped &&
            view->xdg.xdg_surface &&
            view->xdg.xdg_surface->surface == root) {
            return view;
        }
        #if defined(WYO_HAS_XWAYLAND)
                else if (view->type == VIEW_TYPE_XWAYLAND && view->xwayland.xsurface && view->xwayland.xsurface->surface == root) {
                    return view;
                }
        #endif
    }

    return NULL;
}

static struct wlr_surface *surface_at_cursor(Server *server, double *sx, double *sy) {
    struct wlr_scene_node *node = wlr_scene_node_at(
        &server->scene_tree->node,
        server->cursor->x,
        server->cursor->y,
        sx,
        sy
    );

    if (!node || node->type != WLR_SCENE_NODE_BUFFER) {
        return NULL;
    }

    struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
    struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(scene_buffer);

    if (!scene_surface) {
        return NULL;
    }

    return scene_surface->surface;
}

void input_refocus_pointer(Server *server) {
	if (!server || !server->seat || !server->cursor) return;

	double sx = 0.0;
	double sy = 0.0;
	struct wlr_surface *surface = surface_at_cursor(server, &sx, &sy);
	uint32_t time = (uint32_t)animation_now_ms();

	if (surface) {
		if (server->seat->pointer_state.focused_surface != surface) {
			wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
		}
		wlr_seat_pointer_notify_motion(server->seat, time, sx, sy);
		wlr_seat_pointer_notify_frame(server->seat);
		return;
	}

	if (server->seat->pointer_state.focused_surface) {
		wlr_seat_pointer_clear_focus(server->seat);
		wlr_seat_pointer_notify_frame(server->seat);
	}
}

static bool surface_is_popup(Server *server, struct wlr_surface *surface) {
    if (!server || !surface) return false;

    PopupSurface *popup_surface;

    wl_list_for_each(popup_surface, &server->popup_surfaces, link) {
        if (popup_surface->surface == surface) {
            return true;
        }
    }

    return false;
}

static void cursor_show_default(Server *server) {
	if (!server || !server->cursor) {
		return;
	}

	server->client_cursor_hidden = false;
	server->client_cursor_hidden_time = 0;

	if (server->xcursor_manager) {
		wlr_cursor_set_xcursor(server->cursor, server->xcursor_manager, "left_ptr");
	}
}

static bool cursor_restore_allowed(Server *server) {
	if (!server || !server->client_cursor_hidden) {
		return false;
	}

	if (server->cursor_hidden || server->active_constraint) {
		return false;
	}

	return true;
}

static void cursor_try_restore(Server *server, int64_t now) {
	if (!cursor_restore_allowed(server)) {
		return;
	}

	if (server->client_cursor_hidden_time > 0 && now - server->client_cursor_hidden_time < 0) {
		return;
	}

	cursor_show_default(server);
}

static void process_cursor(Server *server, uint64_t time_msec) {
    if (server->shutting_down) return;

    if (server->seat->pointer_state.button_count > 0) {
        struct wlr_surface *focused = server->seat->pointer_state.focused_surface;
        if (!focused) {
            return;
        }

        double sx = 0.0;
        double sy = 0.0;
        struct wlr_surface *under = surface_at_cursor(server, &sx, &sy);

        if (under == focused) {
            wlr_seat_pointer_notify_motion(server->seat, time_msec, sx, sy);
            wlr_seat_pointer_notify_frame(server->seat);
        }

        return;
    }

    double sx = 0.0;
    double sy = 0.0;
    struct wlr_surface *surface = surface_at_cursor(server, &sx, &sy);

    if (surface) {
        bool is_popup = surface_is_popup(server, surface);
        View *view = view_from_surface(server, surface);

        if (view && !is_popup) {
            if (server->focused_view != view || server->focused_surface) {
                server_focus_view(server, view);
            }
        }

        if (server->seat->pointer_state.focused_surface != surface) {
            if (server->xcursor_manager) {
                wlr_cursor_set_xcursor(
                    server->cursor,
                    server->xcursor_manager,
                    "left_ptr"
                );
            }

            wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
        }

        wlr_seat_pointer_notify_motion(server->seat, time_msec, sx, sy);
        wlr_seat_pointer_notify_frame(server->seat);
        return;
    }

    View *view = NULL;
    View *v;

    wl_list_for_each(v, &server->views, link) {
        if (!v->mapped || v->fullscreen || !v->output) continue;

        if (server->cursor->x >= v->x && server->cursor->x < v->x + v->width &&
            server->cursor->y >= v->y && server->cursor->y < v->y + v->height) {
            view = v;
            break;
        }
    }

    Output *cursor_output = output_at(server, server->cursor->x, server->cursor->y);
    if (cursor_output) {
        server->active_output = cursor_output;
    }

    if (view) {
			if (server->focused_view != view || server->focused_surface) {
				server_focus_view(server, view);
			}
  #if defined(WYO_HAS_XWAYLAND)
			if (view->type == VIEW_TYPE_XWAYLAND && view->xwayland.xsurface && view->xwayland.xsurface->surface) {
				double local_sx = server->cursor->x - view->x;
				double local_sy = server->cursor->y - view->y;
				if (server->seat->pointer_state.focused_surface != view->xwayland.xsurface->surface) {
					if (server->xcursor_manager) {
						wlr_cursor_set_xcursor(server->cursor, server->xcursor_manager, "left_ptr");
					}
					wlr_seat_pointer_notify_enter(server->seat, view->xwayland.xsurface->surface, local_sx, local_sy);
				}
				wlr_seat_pointer_notify_motion(server->seat, time_msec, local_sx, local_sy);
				wlr_seat_pointer_notify_frame(server->seat);
				return;
			}
  #endif
			if (view->type == VIEW_TYPE_XDG && view->xdg.xdg_surface && view->xdg.xdg_surface->surface) {
				double local_sx = server->cursor->x - view->x;
				double local_sy = server->cursor->y - view->y;
				if (server->seat->pointer_state.focused_surface != view->xdg.xdg_surface->surface) {
					if (server->xcursor_manager) {
						wlr_cursor_set_xcursor(server->cursor, server->xcursor_manager, "left_ptr");
					}
					wlr_seat_pointer_notify_enter(server->seat, view->xdg.xdg_surface->surface, local_sx, local_sy);
				}
				wlr_seat_pointer_notify_motion(server->seat, time_msec, local_sx, local_sy);
				wlr_seat_pointer_notify_frame(server->seat);
				return;
			}
			if (server->xcursor_manager) {
				wlr_cursor_set_xcursor(server->cursor, server->xcursor_manager, "left_ptr");
			}
			wlr_seat_pointer_clear_focus(server->seat);
			wlr_seat_pointer_notify_frame(server->seat);
			return;
		}

    server_focus_view(server, NULL);

    if (server->xcursor_manager) {
        wlr_cursor_set_xcursor(
            server->cursor,
            server->xcursor_manager,
            "left_ptr"
        );
    }

    wlr_seat_keyboard_notify_clear_focus(server->seat);
    wlr_seat_pointer_clear_focus(server->seat);
    wlr_seat_pointer_notify_frame(server->seat);

    server->cursor_restore_pending = false;
}

void input_mark_cursor_output(Server *server) {
    if (!server || !server->cursor) return;
    Output *out = output_at(server, server->cursor->x, server->cursor->y);
    if (!out || !out->wlr_output) return;
    out->render_pending = true;
    wlr_output_schedule_frame(out->wlr_output);
}

static void process_drag(Server *server) {
    if (!server->drag.active || !server->drag.view) {
        server->drag.active = false;
        server->drag.move = false;
        server->drag.resize = false;
        server->drag.view = NULL;
        return;
    }

    View *view = server->drag.view;

    double total_dx = server->cursor->x - server->drag.grab_x;
    double total_dy = server->cursor->y - server->drag.grab_y;

    double inc_dx = server->cursor->x - server->drag.last_x;
    double inc_dy = server->cursor->y - server->drag.last_y;

    server->drag.last_x = server->cursor->x;
    server->drag.last_y = server->cursor->y;

    if (server->drag.move) {
        int new_x = server->drag.orig_x + (int)total_dx;
        int new_y = server->drag.orig_y + (int)total_dy;

        view_set_geometry(view, new_x, new_y, view->width, view->height);
    } else if (server->drag.resize) {
        DragState *drag = &server->drag;

        if (drag->tiled_resize && view->workspace) {
            /*
             * Tiled windows: move the split boundary at the grabbed edge.
             * Accumulate fractional motion so slow drags still move it.
             */
            drag->resize_acc_x += inc_dx;
            drag->resize_acc_y += inc_dy;
            int step_x = (int)drag->resize_acc_x;
            int step_y = (int)drag->resize_acc_y;
            if (step_x != 0 || step_y != 0) {
                drag->resize_acc_x -= step_x;
                drag->resize_acc_y -= step_y;
                int edge_x = drag->resize_left ? -1 : (drag->resize_right ? 1 : 0);
                int edge_y = drag->resize_top ? -1 : (drag->resize_bottom ? 1 : 0);
                dwindle_resize_edge(&view->workspace->layout, view, edge_x, edge_y, step_x, step_y);
                server_arrange(server);
            }
        } else {
            int new_x = drag->orig_x;
            int new_y = drag->orig_y;
            int new_width = drag->orig_width;
            int new_height = drag->orig_height;

            if (drag->resize_right) new_width += (int)total_dx;
            if (drag->resize_left) {
                new_width -= (int)total_dx;
                new_x += (int)total_dx;
            }
            if (drag->resize_bottom) new_height += (int)total_dy;
            if (drag->resize_top) {
                new_height -= (int)total_dy;
                new_y += (int)total_dy;
            }

            int min_w = view->min_width > 0 ? view->min_width : 100;
            int min_h = view->min_height > 0 ? view->min_height : 100;
            int max_w = view->max_width > 0 ? view->max_width : INT_MAX;
            int max_h = view->max_height > 0 ? view->max_height : INT_MAX;
            if (min_w > max_w) min_w = max_w;
            if (min_h > max_h) min_h = max_h;

            if (new_width < min_w) {
                if (drag->resize_left) new_x = drag->orig_x + drag->orig_width - min_w;
                new_width = min_w;
            } else if (new_width > max_w) {
                if (drag->resize_left) new_x = drag->orig_x + drag->orig_width - max_w;
                new_width = max_w;
            }
            if (new_height < min_h) {
                if (drag->resize_top) new_y = drag->orig_y + drag->orig_height - min_h;
                new_height = min_h;
            } else if (new_height > max_h) {
                if (drag->resize_top) new_y = drag->orig_y + drag->orig_height - max_h;
                new_height = max_h;
            }

            view_set_geometry(view, new_x, new_y, new_width, new_height);
        }
    }
}

static void handle_drag_destroy(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, drag_destroy);
    (void)data;
    if (server->drag_icon_tree) {
        wlr_scene_node_destroy(&server->drag_icon_tree->node);
        server->drag_icon_tree = NULL;
    }
    server->dnd_active = false;
    server->dnd_drag = NULL;
    listener_remove(&server->drag_focus);
    listener_remove(&server->drag_motion);
    listener_remove(&server->drag_drop);
    listener_remove(&server->drag_destroy);
}

static void handle_drag_motion(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, drag_motion);
    (void)data;

    if (server->drag_icon_tree) {
        wlr_scene_node_set_position(
            &server->drag_icon_tree->node,
            (int)server->cursor->x,
            (int)server->cursor->y
        );
    }
}

static void handle_drag_drop(struct wl_listener *listener, void *data) {
	(void)listener;
	(void)data;
}

static void handle_drag_focus(struct wl_listener *listener, void *data) {
	(void)listener;
	(void)data;
}

static void handle_start_drag(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, start_drag);
    struct wlr_drag *drag = data;

    server->dnd_active = true;
    server->dnd_drag = drag;

    server->drag_focus.notify = handle_drag_focus;
    wl_signal_add(&drag->events.focus, &server->drag_focus);

    server->drag_motion.notify = handle_drag_motion;
    wl_signal_add(&drag->events.motion, &server->drag_motion);

    server->drag_drop.notify = handle_drag_drop;
    wl_signal_add(&drag->events.drop, &server->drag_drop);

    server->drag_destroy.notify = handle_drag_destroy;
    wl_signal_add(&drag->events.destroy, &server->drag_destroy);

    if (drag->icon && drag->icon->surface) {
        server->drag_icon_tree = wlr_scene_tree_create(server->scene_tree);
        if (server->drag_icon_tree) {
            wlr_scene_subsurface_tree_create(server->drag_icon_tree, drag->icon->surface);
            wlr_scene_node_raise_to_top(&server->drag_icon_tree->node);
            wlr_scene_node_set_position(
                &server->drag_icon_tree->node,
                (int)server->cursor->x,
                (int)server->cursor->y
            );
        }
    }
}

static void handle_request_start_drag(struct wl_listener *listener, void *data) {
	Server *server = wl_container_of(listener, server, request_start_drag);
	struct wlr_seat_request_start_drag_event *event = data;
	if (wlr_seat_validate_pointer_grab_serial(server->seat, event->origin, event->serial)) {
		wlr_seat_start_pointer_drag(server->seat, event->drag, event->serial);
	} else {
		wlr_data_source_destroy(event->drag->source);
	}
}

static void handle_cursor_motion(struct wl_listener *listener, void *data) {
	Server *server = wl_container_of(listener, server, cursor_motion);
	struct wlr_pointer_motion_event *event = data;

	if (server->shutting_down) return;

	if (server->active_constraint && server->active_constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
		if (server->relative_pointer_manager) {
			wlr_relative_pointer_manager_v1_send_relative_motion(
				server->relative_pointer_manager, server->seat,
				(uint64_t)event->time_msec * 1000,
				event->delta_x, event->delta_y,
				event->unaccel_dx, event->unaccel_dy
			);
		}
		wlr_seat_pointer_notify_frame(server->seat);
		return;
	}

	wlr_cursor_move(server->cursor, &event->pointer->base, event->delta_x, event->delta_y);

	if (server->relative_pointer_manager) {
		wlr_relative_pointer_manager_v1_send_relative_motion(
			server->relative_pointer_manager, server->seat,
			(uint64_t)event->time_msec * 1000,
			event->delta_x, event->delta_y,
			event->unaccel_dx, event->unaccel_dy
		);
	}

	if (server->cursor_hidden) return;
	cursor_try_restore(server, animation_now_ms());

    if (server->drag_icon_tree) {
        wlr_scene_node_set_position(
            &server->drag_icon_tree->node,
            (int)server->cursor->x,
            (int)server->cursor->y
        );
    }

    if (!server->drag.active && !server->dnd_active && server->cursor_restore_pending) {
        if (server->xcursor_manager) {
            wlr_cursor_set_xcursor(
                server->cursor,
                server->xcursor_manager,
                "left_ptr"
            );
        }

        server->cursor_restore_pending = false;
    }

    if (server->drag.active) {
        process_drag(server);
    } else if (server->dnd_active) {
        double sx = 0.0;
        double sy = 0.0;
        struct wlr_surface *surface = surface_at_cursor(server, &sx, &sy);
        if (surface) {
            wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
            wlr_seat_pointer_notify_motion(server->seat, event->time_msec, sx, sy);
        } else {
            wlr_seat_pointer_clear_focus(server->seat);
        }
        wlr_seat_pointer_notify_frame(server->seat);
    } else {
        process_cursor(server, event->time_msec);
    }
    input_mark_cursor_output(server);
}

static void handle_cursor_motion_absolute(struct wl_listener *listener, void *data) {
	Server *server = wl_container_of(listener, server, cursor_motion_absolute);
	struct wlr_pointer_motion_absolute_event *event = data;

	if (server->shutting_down) return;

	if (server->active_constraint && server->active_constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
		wlr_seat_pointer_notify_frame(server->seat);
		return;
	}

	wlr_cursor_warp_absolute(server->cursor, &event->pointer->base, event->x, event->y);

	if (server->cursor_hidden) return;
	cursor_try_restore(server, animation_now_ms());

    if (server->drag_icon_tree) {
        wlr_scene_node_set_position(
            &server->drag_icon_tree->node,
            (int)server->cursor->x,
            (int)server->cursor->y
        );
    }

    if (!server->drag.active && !server->dnd_active && server->cursor_restore_pending) {
        if (server->xcursor_manager) {
            wlr_cursor_set_xcursor(
                server->cursor,
                server->xcursor_manager,
                "left_ptr"
            );
        }

        server->cursor_restore_pending = false;
    }

    if (server->drag.active) {
        process_drag(server);
    } else if (server->dnd_active) {
        double sx = 0.0;
        double sy = 0.0;
        struct wlr_surface *surface = surface_at_cursor(server, &sx, &sy);
        if (surface) {
            wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
            wlr_seat_pointer_notify_motion(server->seat, event->time_msec, sx, sy);
        } else {
            wlr_seat_pointer_clear_focus(server->seat);
        }
        wlr_seat_pointer_notify_frame(server->seat);
    } else {
        process_cursor(server, event->time_msec);
    }
    input_mark_cursor_output(server);
}

static bool surface_allows_keyboard(Server *server, struct wlr_surface *surface) {
    if (!surface) return false;

    struct wlr_surface *root = wlr_surface_get_root_surface(surface);

    LayerSurface *layer;
    wl_list_for_each(layer, &server->layer_surfaces, link) {
        if (layer->layer_surface && layer->layer_surface->surface == root) {
            return layer->layer_surface->current.keyboard_interactive != 0;
        }
    }

    return true;
}

static void handle_cursor_button(struct wl_listener *listener, void *data) {
	Server *server = wl_container_of(listener, server, cursor_button);
	struct wlr_pointer_button_event *event = data;

	if (server->shutting_down) return;

	if (server->dnd_active) {
		wlr_seat_pointer_notify_button(
			server->seat,
			event->time_msec,
			event->button,
			event->state
		);
		wlr_seat_pointer_notify_frame(server->seat);
		return;
	}

	if (server->active_constraint && server->active_constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
		wlr_seat_pointer_notify_button(
			server->seat,
			event->time_msec,
			event->button,
			event->state
		);
		wlr_seat_pointer_notify_frame(server->seat);
		return;
	}

	cursor_try_restore(server, animation_now_ms());

    uint32_t modifiers = 0;
    if (server->active_keyboard) {
        modifiers = wlr_keyboard_get_modifiers(server->active_keyboard);
    }

    bool super_pressed = (modifiers & WLR_MODIFIER_LOGO) != 0;

    if (super_pressed && event->state == WL_POINTER_BUTTON_STATE_PRESSED) {
        double sx = 0.0;
        double sy = 0.0;
        struct wlr_surface *surface = surface_at_cursor(server, &sx, &sy);
        View *view = surface ? view_from_surface(server, surface) : NULL;

     			if (!view && !surface) {
				View *v;
				View *chosen = NULL;
				wl_list_for_each(v, &server->views, link) {
					if (!v->mapped || !v->output) continue;
					if (server->cursor->x >= v->x && server->cursor->x < v->x + v->width &&
						server->cursor->y >= v->y && server->cursor->y < v->y + v->height) {
						if (!chosen || (v->fullscreen && !chosen->fullscreen)) {
							chosen = v;
						}
					}
				}
				view = chosen;
			}

        if (view && !view->fullscreen) {
            bool start_drag = false;

            if (event->button == BTN_LEFT) {
                server->drag.move = true;
                server->drag.resize = false;
                start_drag = true;
            } else if (event->button == BTN_RIGHT) {
                server->drag.move = false;
                server->drag.resize = true;
                start_drag = true;
            }

            if (start_drag) {
                server_focus_view(server, view);

                server->drag.active = true;
                server->drag.view = view;
                view->dragging = true;
                server->drag.output = view->output;
                server->drag.grab_x = server->cursor->x;
                server->drag.grab_y = server->cursor->y;
                server->drag.last_x = server->cursor->x;
                server->drag.last_y = server->cursor->y;
                server->drag.restore_tiled = false;
                server->drag.tiled_resize = false;
                server->drag.resize_acc_x = 0.0;
                server->drag.resize_acc_y = 0.0;

                int offset_x = 0;
                int offset_y = 0;
                if (view->output) {
                    offset_x = view->output->x;
                    offset_y = view->output->y;
                }

                server->drag.orig_x = view->x - offset_x;
                server->drag.orig_y = view->y - offset_y;
                server->drag.orig_width = view->width;
                server->drag.orig_height = view->height;

                if (server->drag.move) {
                    if (view->tiled && view->workspace) {
                        dwindle_remove_view(&view->workspace->layout, view);
                        view->tiled = false;
                        view->floating = true;
                        server->drag.restore_tiled = true;
                        server_arrange(server);
                    }
                } else if (server->drag.resize) {
                    if (view->tiled && view->output) {
                        server->drag.tiled_resize = true;
                    }

                    /*
                     * Resize from the edge/corner the pointer grabbed, not
                     * always from the bottom-right: split the window into
                     * thirds per axis and pick the nearest edge(s).
                     */
                    double gx = server->cursor->x - (double)view->x;
                    double gy = server->cursor->y - (double)view->y;
                    int zone_x = 0;
                    int zone_y = 0;
                    if (view->width > 0) {
                        if (gx < view->width / 3.0) zone_x = -1;
                        else if (gx > view->width * 2.0 / 3.0) zone_x = 1;
                    }
                    if (view->height > 0) {
                        if (gy < view->height / 3.0) zone_y = -1;
                        else if (gy > view->height * 2.0 / 3.0) zone_y = 1;
                    }
                    if (zone_x == 0 && zone_y == 0) {
                        zone_x = 1;
                        zone_y = 1;
                    }
                    server->drag.resize_left = zone_x < 0;
                    server->drag.resize_right = zone_x > 0;
                    server->drag.resize_top = zone_y < 0;
                    server->drag.resize_bottom = zone_y > 0;
                }

                wlr_seat_pointer_clear_focus(server->seat);

                if (server->xcursor_manager) {
                    wlr_cursor_set_xcursor(
                        server->cursor,
                        server->xcursor_manager,
                        "left_ptr"
                    );
                }

                return;
            }
        }
    }

    if (event->state == WL_POINTER_BUTTON_STATE_RELEASED && server->drag.active) {
        View *view = server->drag.view;
        bool restore_tiled = server->drag.restore_tiled;

        if (view) {
            view->dragging = false;
            Output *target = output_at(server, server->cursor->x, server->cursor->y);

            if (target && target != view->output) {
                if (view->workspace && target->active_workspace &&
                    view->workspace != target->active_workspace) {
                    workspace_remove_view(view->workspace, view);
                }

                if (target->active_workspace) {
                    view->workspace = target->active_workspace;
                }

                if (restore_tiled) {
                    view->output = target;
                } else {
                    int abs_x = view->x;
                    int abs_y = view->y;
                    view->output = target;
                    view_set_geometry(view, abs_x - target->x, abs_y - target->y,
                        view->width, view->height);
                }
            }

         			if (restore_tiled) {
				Output *out = target ? target : view->output;
				view->floating = false;
				if (out && out->active_workspace) {
					view->output = out;
					if (!view->workspace) {
						view->workspace = out->active_workspace;
					}
					int rel_x = (int)server->cursor->x - out->x;
					int rel_y = (int)server->cursor->y - out->y;
					View *under = dwindle_view_at(&out->active_workspace->layout, rel_x, rel_y);
					if (under && under != view && under->tiled && !under->fullscreen) {
						dwindle_place_view(&out->active_workspace->layout, view, under, rel_x, rel_y);
						view->tiled = true;
					} else {
						dwindle_add_view(&out->active_workspace->layout, view);
						view->tiled = true;
					}
				}
			}
        }

        server->drag.active = false;
		server->drag.move = false;
		server->drag.resize = false;
		server->drag.restore_tiled = false;
		server->drag.tiled_resize = false;
		server->drag.view = NULL;
		server->drag.output = NULL;

		if (view) {
			server_focus_view(server, view);
			server_arrange(server);
		}

        if (!server->drag.active && !server->dnd_active && server->cursor_restore_pending) {
            if (server->xcursor_manager) {
                wlr_cursor_set_xcursor(
                    server->cursor,
                    server->xcursor_manager,
                    "left_ptr"
                );
            }

            server->cursor_restore_pending = false;
        }

        process_cursor(server, event->time_msec);
        return;
    }

#if defined(WYO_HAS_XWAYLAND)
    /*
     * A mapped X11 popup menu holds the pointer grab: under a real X
     * server clicks outside it still reach it so it can dismiss itself.
     * When the click lands on a non-X11 surface Xwayland never sees it
     * and the menu stays open forever. Deliver a complete synthetic
     * click to the menu first, then process the real one normally, so
     * nothing is ever swallowed even if a stale menu window is mapped.
     */
    View *x11_popup = server->x11_popup_view;
    if (event->state == WL_POINTER_BUTTON_STATE_PRESSED &&
        x11_popup && x11_popup->mapped && !x11_popup->degenerate_hidden &&
        x11_popup->width > 0 && x11_popup->height > 0 &&
        x11_popup->type == VIEW_TYPE_XWAYLAND &&
        x11_popup->xwayland.xsurface &&
        x11_popup->xwayland.xsurface->surface) {
        struct wlr_surface *under = server->seat->pointer_state.focused_surface;
        if (!under || !wlr_xwayland_surface_try_from_wlr_surface(under)) {
            struct wlr_surface *popup_surface = x11_popup->xwayland.xsurface->surface;
            double px = server->cursor->x - x11_popup->x;
            double py = server->cursor->y - x11_popup->y;
            wlr_seat_pointer_notify_enter(server->seat, popup_surface, px, py);
            wlr_seat_pointer_notify_motion(server->seat, event->time_msec, px, py);
            wlr_seat_pointer_notify_frame(server->seat);
            wlr_seat_pointer_notify_button(server->seat, event->time_msec,
                                          event->button, WL_POINTER_BUTTON_STATE_PRESSED);
            wlr_seat_pointer_notify_button(server->seat, event->time_msec,
                                          event->button, WL_POINTER_BUTTON_STATE_RELEASED);
            wlr_seat_pointer_notify_frame(server->seat);
        }
    }
#endif

    if (event->state == WL_POINTER_BUTTON_STATE_PRESSED) {
        double sx = 0.0;
        double sy = 0.0;
        struct wlr_surface *surface = surface_at_cursor(server, &sx, &sy);
        if (surface && surface_allows_keyboard(server, surface)) {
            bool is_popup = surface_is_popup(server, surface);
            if (!is_popup && !view_from_surface(server, surface)) {
                server_focus_surface(server, surface);
            }
        }
    }

   	if (event->state == WL_POINTER_BUTTON_STATE_PRESSED) {
		process_cursor(server, event->time_msec);
	}

	wlr_seat_pointer_notify_button(
		server->seat,
		event->time_msec,
		event->button,
		event->state
	);
	if (event->state == WL_POINTER_BUTTON_STATE_RELEASED) {
		process_cursor(server, event->time_msec);
	}
	wlr_seat_pointer_notify_frame(server->seat);
   }

#ifdef WYO_WS_DEBUG
/* Test-only: warp the cursor and deliver a click through the normal path. */
void input_debug_click(struct Server *server, double x, double y, int button) {
    if (!server || !server->cursor || !server->seat) return;
    wlr_cursor_warp(server->cursor, NULL, x, y);
    uint32_t time = (uint32_t)animation_now_ms();
    struct wlr_pointer_button_event ev = {
        .pointer = NULL,
        .button = button == 3 ? BTN_RIGHT : (button == 2 ? BTN_MIDDLE : BTN_LEFT),
        .state = WL_POINTER_BUTTON_STATE_PRESSED,
        .time_msec = time,
    };
    handle_cursor_button(&server->cursor_button, &ev);
    ev.state = WL_POINTER_BUTTON_STATE_RELEASED;
    handle_cursor_button(&server->cursor_button, &ev);
    fprintf(stderr, "WYODBG click at %.0f,%.0f button %u\n", x, y, ev.button);
}
#endif

   #ifdef __NetBSD__
   #include <dev/wscons/wsdisplay_usl_io.h>
   #include <sys/ioctl.h>
   static bool netbsd_switch_screen(unsigned vt) {
       int fd = open("/dev/ttyE0", O_RDWR | O_CLOEXEC);
       if (fd < 0) return false;
       int ret = ioctl(fd, VT_ACTIVATE, (unsigned long)vt);
       close(fd);
       return ret == 0;
   }
   #endif

   static int vt_from_keycode(uint32_t keycode) {
       switch (keycode) {
       case KEY_F1: return 1;
       case KEY_F2: return 2;
       case KEY_F3: return 3;
       case KEY_F4: return 4;
       case KEY_F5: return 5;
       case KEY_F6: return 6;
       case KEY_F7: return 7;
       case KEY_F8: return 8;
       case KEY_F9: return 9;
       case KEY_F10: return 10;
       case KEY_F11: return 11;
       case KEY_F12: return 12;
       default: return 0;
       }
   }

static void handle_key(struct wl_listener *listener, void *data) {
    Keyboard *keyboard = wl_container_of(listener, keyboard, key);
    Server *server = keyboard->server;

    if (server->shutting_down) return;

    struct wlr_keyboard_key_event *event = data;

    server->active_keyboard = keyboard->wlr_keyboard;

    bool handled = false;

    if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        uint32_t modifiers = wlr_keyboard_get_modifiers(keyboard->wlr_keyboard);

        const xkb_keysym_t *syms = NULL;
        int nsyms = 0;

        struct xkb_state *state = keyboard->wlr_keyboard->xkb_state;
        if (state) {
            nsyms = xkb_state_key_get_syms(state, event->keycode + 8, &syms);
        }

        handled = handle_keybind_event(server, modifiers, event->keycode, syms, nsyms);

        if (!handled) {
            if ((modifiers & BIND_MODIFIER_MASK) == (WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT)) {
                int vt = vt_from_keycode(event->keycode);
                if (vt > 0) {
#ifdef __NetBSD__
                    if (netbsd_switch_screen((unsigned)vt)) {
                        handled = true;
                    }
#else
                    if (server->session) {
                        wlr_session_change_vt(server->session, (unsigned)vt);
                        handled = true;
                    }
#endif
                }
            }
        }

                if (!handled) {
        #ifdef __NetBSD__
                    if ((modifiers & BIND_MODIFIER_MASK) == WLR_MODIFIER_LOGO && syms && nsyms > 0) {
                        for (int i = 0; i < nsyms; i++) {
                            if (syms[i] == XKB_KEY_Escape) {
                                wl_display_terminate(server->display);
                                handled = true;
                                break;
                            }
                        }
                    }
        #else
                    if ((modifiers & BIND_MODIFIER_MASK) == WLR_MODIFIER_LOGO &&
                        event->keycode == KEY_ESC) {
                        wl_display_terminate(server->display);
                        handled = true;
                    }
        #endif
                }
    }

    if (!handled) {
        if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
            server->cursor_restore_pending = true;
        }

        wlr_seat_set_keyboard(server->seat, keyboard->wlr_keyboard);
        wlr_seat_keyboard_notify_key(server->seat, event->time_msec, event->keycode, event->state);
    }
}

static void handle_modifiers(struct wl_listener *listener, void *data) {
    Keyboard *keyboard = wl_container_of(listener, keyboard, modifiers);
    Server *server = keyboard->server;
    (void)data;

    server->active_keyboard = keyboard->wlr_keyboard;

    wlr_seat_set_keyboard(server->seat, keyboard->wlr_keyboard);
    wlr_seat_keyboard_notify_modifiers(server->seat, &keyboard->wlr_keyboard->modifiers);
}

static void handle_keyboard_destroy(struct wl_listener *listener, void *data) {
    Keyboard *keyboard = wl_container_of(listener, keyboard, destroy);
    Server *server = keyboard->server;
    (void)data;

    bool was_active = server->active_keyboard == keyboard->wlr_keyboard;

    listener_remove(&keyboard->key);
    listener_remove(&keyboard->modifiers);
    listener_remove(&keyboard->destroy);
    if (!wl_list_empty(&keyboard->link)) {
        wl_list_remove(&keyboard->link);
        wl_list_init(&keyboard->link);
    }
    free(keyboard);

    if (was_active) {
        Keyboard *next = NULL;
        if (!wl_list_empty(&server->keyboards)) {
            next = wl_container_of(server->keyboards.next, next, link);
        }
        server->active_keyboard = next ? next->wlr_keyboard : NULL;
        wlr_seat_set_keyboard(server->seat, server->active_keyboard);
    }

    uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
    if (!wl_list_empty(&server->keyboards)) {
        caps |= WL_SEAT_CAPABILITY_KEYBOARD;
    }
    wlr_seat_set_capabilities(server->seat, caps);
}

static struct xkb_keymap *keyboard_build_keymap(Server *server, struct xkb_context *context) {
    struct xkb_rule_names names;
    memset(&names, 0, sizeof(names));
    if (server->config.kb_rules[0] != '\0') {
        names.rules = server->config.kb_rules;
    }
    if (server->config.kb_model[0] != '\0') {
        names.model = server->config.kb_model;
    }
    if (server->config.kb_layouts[0] != '\0') {
        names.layout = server->config.kb_layouts;
    }
    if (server->config.kb_variant[0] != '\0') {
        names.variant = server->config.kb_variant;
    }
    if (server->config.kb_options[0] != '\0') {
        names.options = server->config.kb_options;
    }
    return xkb_keymap_new_from_names(context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
}
void input_reload_keymaps(Server *server) {
    if (!server) return;

    /*
     * One context and one compiled keymap are shared by every keyboard:
     * keymaps are immutable and refcounted, so devices can share the same
     * object instead of each compiling an identical copy.
     */
    if (!server->xkb_context) {
        server->xkb_context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    }
    if (!server->xkb_context) return;

    struct xkb_keymap *keymap = keyboard_build_keymap(server, server->xkb_context);
    if (!keymap) return;

    Keyboard *kb;
    wl_list_for_each(kb, &server->keyboards, link) {
        wlr_keyboard_set_keymap(kb->wlr_keyboard, keymap);
    }

    xkb_keymap_unref(server->xkb_keymap);
    server->xkb_keymap = keymap;
}
static Keyboard *keyboard_create(Server *server, struct wlr_input_device *device) {
    Keyboard *keyboard = calloc(1, sizeof(Keyboard));
    if (!keyboard) return NULL;

    keyboard->server = server;
    keyboard->device = device;
    keyboard->wlr_keyboard = wlr_keyboard_from_input_device(device);

    if (!keyboard->wlr_keyboard) {
        free(keyboard);
        return NULL;
    }

    if (!server->xkb_keymap) {
        input_reload_keymaps(server);
    }
    if (!server->xkb_keymap) {
        free(keyboard);
        return NULL;
    }

    /* wlr_keyboard_set_keymap() takes its own reference. */
    wlr_keyboard_set_keymap(keyboard->wlr_keyboard, server->xkb_keymap);

    wlr_keyboard_set_repeat_info(keyboard->wlr_keyboard, 25, 600);

    keyboard->key.notify = handle_key;
    wl_signal_add(&keyboard->wlr_keyboard->events.key, &keyboard->key);

    keyboard->modifiers.notify = handle_modifiers;
    wl_signal_add(&keyboard->wlr_keyboard->events.modifiers, &keyboard->modifiers);

    keyboard->destroy.notify = handle_keyboard_destroy;
    wl_signal_add(&device->events.destroy, &keyboard->destroy);

    wl_list_insert(&server->keyboards, &keyboard->link);

    wlr_seat_set_keyboard(server->seat, keyboard->wlr_keyboard);
    server->active_keyboard = keyboard->wlr_keyboard;

    return keyboard;
}

static void handle_new_input(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, new_input);
    struct wlr_input_device *device = data;

    if (device->type == WLR_INPUT_DEVICE_KEYBOARD) {
        keyboard_create(server, device);
    } else if (device->type == WLR_INPUT_DEVICE_POINTER) {
        wlr_cursor_attach_input_device(server->cursor, device);
    }

    uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
    if (!wl_list_empty(&server->keyboards)) {
        caps |= WL_SEAT_CAPABILITY_KEYBOARD;
    }

    wlr_seat_set_capabilities(server->seat, caps);
}

static void handle_cursor_axis(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, cursor_axis);
    struct wlr_pointer_axis_event *event = data;
    if (server->shutting_down) return;
	if (server->drag.active || server->dnd_active) return;

	if (server->active_constraint && server->active_constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
		wlr_seat_pointer_notify_axis(
			server->seat,
			event->time_msec,
			event->orientation,
			event->delta,
			event->delta_discrete,
			event->source,
			event->relative_direction
		);
		wlr_seat_pointer_notify_frame(server->seat);
		return;
	}

    if (server->drag_icon_tree) {
        wlr_scene_node_set_position(
            &server->drag_icon_tree->node,
            (int)server->cursor->x,
            (int)server->cursor->y
        );
    }

    process_cursor(server, event->time_msec);

    wlr_seat_pointer_notify_axis(
        server->seat,
        event->time_msec,
        event->orientation,
        event->delta,
        event->delta_discrete,
        event->source,
        event->relative_direction
    );

    wlr_seat_pointer_notify_frame(server->seat);
}

static void handle_request_set_cursor(struct wl_listener *listener, void *data) {
	Server *server = wl_container_of(listener, server, request_set_cursor);
	struct wlr_seat_pointer_request_set_cursor_event *event = data;

	if (!server || !server->seat || !server->cursor || !event) {
		return;
	}

	if (event->seat_client != server->seat->pointer_state.focused_client) {
		return;
	}

	if (server->active_constraint && server->active_constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
		return;
	}

	if (event->surface) {
		bool hidden = wlr_surface_get_texture(event->surface) == NULL;

		wlr_cursor_set_surface(
			server->cursor,
			event->surface,
			event->hotspot_x,
			event->hotspot_y
		);

		server->client_cursor_hidden = hidden;

		if (hidden) {
			server->client_cursor_hidden_time = animation_now_ms();
		} else {
			server->client_cursor_hidden_time = 0;
		}

		return;
	}

	cursor_show_default(server);
}

/*
 * X11 apps commonly fall back to the Xcursor theme named "default" when they
 * don't pick up XCURSOR_THEME (toolkits without an XSETTINGS daemon, older
 * apps). If no "default" theme exists they show the basic X cursor. Provide a
 * wyoWM-owned fallback theme in the cache dir that inherits the configured
 * theme, and put it on XCURSOR_PATH.
 */
static void input_setup_xcursor_fallback(Server *server) {
    const char *theme = server->config.cursor_theme;
    if (!theme[0]) return;

    const char *cache_home = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    char base[PATH_MAX];

    if (cache_home && cache_home[0]) {
        snprintf(base, sizeof(base), "%s/wyowm", cache_home);
    } else if (home && home[0]) {
        snprintf(base, sizeof(base), "%s/.cache/wyowm", home);
    } else {
        return;
    }

    char xcursor_dir[PATH_MAX];
    char theme_dir[PATH_MAX];
    char index_path[PATH_MAX];

    snprintf(xcursor_dir, sizeof(xcursor_dir), "%s/xcursor", base);
    snprintf(theme_dir, sizeof(theme_dir), "%s/default", xcursor_dir);
    snprintf(index_path, sizeof(index_path), "%s/index.theme", theme_dir);

    if (mkdir(base, 0755) < 0 && errno != EEXIST) return;
    if (mkdir(xcursor_dir, 0755) < 0 && errno != EEXIST) return;
    if (mkdir(theme_dir, 0755) < 0 && errno != EEXIST) return;

    char content[512];
    int len = snprintf(content, sizeof(content),
        "[Icon Theme]\nName=Default\nComment=wyoWM fallback\nInherits=%s\n", theme);
    if (len <= 0 || (size_t)len >= sizeof(content)) return;

    char old[sizeof(content)];
    size_t old_len = 0;
    FILE *f = fopen(index_path, "r");
    if (f) {
        old_len = fread(old, 1, sizeof(old) - 1, f);
        fclose(f);
    }
    old[old_len] = '\0';

    if (strcmp(old, content) != 0) {
        f = fopen(index_path, "w");
        if (!f) return;
        if (fwrite(content, 1, (size_t)len, f) != (size_t)len) {
            fclose(f);
            return;
        }
        fclose(f);
    }

    const char *old_path = getenv("XCURSOR_PATH");
    if (old_path && strstr(old_path, xcursor_dir)) return;

    char new_path[PATH_MAX * 2];
    if (old_path && old_path[0]) {
        snprintf(new_path, sizeof(new_path), "%s:%s", xcursor_dir, old_path);
    } else {
        snprintf(new_path, sizeof(new_path), "%s:/usr/share/icons:/usr/share/pixmaps", xcursor_dir);
    }
    setenv("XCURSOR_PATH", new_path, 1);
}

void input_reload_cursor(Server *server) {
    if (!server || !server->cursor) {
        return;
    }

    /*
     * Xwayland and X11 clients (including XWayland launched later) pick
     * their cursor theme from the environment, not from our wlroots
     * xcursor manager. Export the configured theme so X11 apps match the
     * Wayland session instead of falling back to the plain X cursor.
     */
    if (server->config.cursor_theme[0]) {
        setenv("XCURSOR_THEME", server->config.cursor_theme, 1);
    }
    if (server->config.cursor_size > 0) {
        char size_buf[16];
        snprintf(size_buf, sizeof(size_buf), "%d", server->config.cursor_size);
        setenv("XCURSOR_SIZE", size_buf, 1);
    }

    input_setup_xcursor_fallback(server);

    if (server->xcursor_manager) {
        wlr_cursor_unset_image(server->cursor);
        wlr_xcursor_manager_destroy(server->xcursor_manager);
        server->xcursor_manager = NULL;
    }

    const char *theme = server->config.cursor_theme[0] ? server->config.cursor_theme : NULL;
    uint32_t size = server->config.cursor_size > 0 ? (uint32_t)server->config.cursor_size : 24;

    server->xcursor_manager = wlr_xcursor_manager_create(theme, size);
    if (!server->xcursor_manager) {
        return;
    }

    wlr_xcursor_manager_load(server->xcursor_manager, 1.0f);

    Output *output;
    wl_list_for_each(output, &server->outputs, link) {
        if (output->wlr_output && output->wlr_output->scale > 0.0f) {
            wlr_xcursor_manager_load(server->xcursor_manager, output->wlr_output->scale);
        }
    }

    wlr_cursor_set_xcursor(server->cursor, server->xcursor_manager, "left_ptr");

    /* Keep Xwayland's own cursor on the same theme after a reload. */
    server_xwayland_update_cursor(server);
}

void input_init(Server *server) {
    wl_list_init(&server->keyboards);

    server->cursor = wlr_cursor_create();
    wlr_cursor_attach_output_layout(server->cursor, server->output_layout);

    wlr_cursor_warp(server->cursor, NULL, 0, 0);

    input_reload_cursor(server);

    server->cursor_motion.notify = handle_cursor_motion;
    wl_signal_add(&server->cursor->events.motion, &server->cursor_motion);

    server->cursor_motion_absolute.notify = handle_cursor_motion_absolute;
    wl_signal_add(&server->cursor->events.motion_absolute, &server->cursor_motion_absolute);

    server->cursor_button.notify = handle_cursor_button;
    wl_signal_add(&server->cursor->events.button, &server->cursor_button);

    server->cursor_axis.notify = handle_cursor_axis;
    wl_signal_add(&server->cursor->events.axis, &server->cursor_axis);

    server->new_input.notify = handle_new_input;
    wl_signal_add(&server->backend->events.new_input, &server->new_input);

   	server->request_start_drag.notify = handle_request_start_drag;
	wl_signal_add(&server->seat->events.request_start_drag, &server->request_start_drag);

	server->start_drag.notify = handle_start_drag;
	wl_signal_add(&server->seat->events.start_drag, &server->start_drag);

	server->request_set_cursor.notify = handle_request_set_cursor;
	wl_signal_add(&server->seat->events.request_set_cursor, &server->request_set_cursor);

    wlr_seat_set_capabilities(
        server->seat,
        WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_POINTER
    );
}

void input_destroy(Server *server) {
    listener_remove(&server->new_input);
    listener_remove(&server->cursor_motion);
    listener_remove(&server->cursor_motion_absolute);
    listener_remove(&server->cursor_button);
    listener_remove(&server->cursor_axis);
    Keyboard *keyboard;
    Keyboard *tmp;
    wl_list_for_each_safe(keyboard, tmp, &server->keyboards, link) {
        listener_remove(&keyboard->key);
        listener_remove(&keyboard->modifiers);
        listener_remove(&keyboard->destroy);
        wl_list_remove(&keyboard->link);
        wl_list_init(&keyboard->link);
        free(keyboard);
    }
    wl_list_init(&server->keyboards);
    server->active_keyboard = NULL;
    xkb_keymap_unref(server->xkb_keymap);
    server->xkb_keymap = NULL;
    xkb_context_unref(server->xkb_context);
    server->xkb_context = NULL;
    listener_remove(&server->request_start_drag);
    listener_remove(&server->start_drag);
    wlr_seat_set_keyboard(server->seat, NULL);
    listener_remove(&server->request_set_cursor);
    if (server->cursor) {
        wlr_cursor_destroy(server->cursor);
        server->cursor = NULL;
    }
    if (server->xcursor_manager) {
        wlr_xcursor_manager_destroy(server->xcursor_manager);
        server->xcursor_manager = NULL;
    }
}
