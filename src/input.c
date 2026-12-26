#include "input.h"
#include "cursor-shape-v1-protocol.h"
#include "tablet-v2-protocol.h"
#include <wlr/xcursor.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_tablet_v2.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#include "pointer-warp-v1-protocol.h"
#include <wlr/types/wlr_ext_data_control_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_keyboard_shortcuts_inhibit_v1.h>
#include "keyboard-shortcuts-inhibit-unstable-v1-protocol.h"
#include "ext-idle-notify-v1-protocol.h"
#include "ext-data-control-v1-protocol.h"
#include "virtual-pointer-unstable-v1-protocol.h"
#include "virtual-keyboard-unstable-v1-protocol.h"
#include "ext-workspace-v1-protocol.h"
#include <sys/mman.h>
#include "server.h"
#include "view.h"
#include "output.h"
#include "layout.h"
#include "config.h"
#include "relative-pointer-unstable-v1-protocol.h"
#include "layer.h"
#include "listener.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <limits.h>
#include <dirent.h>
#include <drm_fourcc.h>
#include "compat.h"
#include <xkbcommon/xkbcommon.h>
#include <wlr/types/wlr_pointer.h>
#include <math.h>
#include <assert.h>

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
		wyo_cursor_warp(
			server->cursor,
			NULL,
			target->x + target->width / 2,
            target->y + target->height / 2
        );
        input_mark_cursor_output(server);
    }
	server_focus_view(server, NULL);
	wyo_seat_pointer_clear_focus(server->seat);
	wyo_seat_keyboard_notify_clear_focus(server->seat);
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
        wyo_output_schedule_frame(view->output->wyo_output);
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
            fprintf(stderr, "wyowm: close keybind on %s\n", view_app_id(server->focused_view) ? view_app_id(server->focused_view) : "?");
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
                wyo_session_change_vt(server->session, (unsigned)bind->arg);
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
    if (server->locked) return false;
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

static View *view_from_surface(Server *server, struct wyo_surface *surface) {
    if (!surface) return NULL;

    struct wyo_surface *root = wyo_surface_get_root_surface(surface);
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

static struct wyo_surface *surface_at_cursor(Server *server, double *sx, double *sy) {
    struct wyo_scene_node *node = wyo_scene_node_at(
        &server->scene_tree->node,
        server->cursor->x,
        server->cursor->y,
        sx,
        sy
    );

    if (!node || node->type != WYO_SCENE_NODE_BUFFER) {
        return NULL;
    }

    struct wyo_scene_buffer *scene_buffer = wyo_scene_buffer_from_node(node);
    struct wyo_scene_surface *scene_surface = wyo_scene_surface_try_from_buffer(scene_buffer);

    if (!scene_surface) {
        return NULL;
    }

    return scene_surface->surface;
}

void input_refocus_pointer(Server *server) {
	if (!server || !server->seat || !server->cursor) return;

	double sx = 0.0;
	double sy = 0.0;
	struct wyo_surface *surface = surface_at_cursor(server, &sx, &sy);
	uint32_t time = (uint32_t)animation_now_ms();

	if (surface) {
		if (server->seat->pointer_state.focused_surface != surface) {
			wyo_seat_pointer_notify_enter(server->seat, surface, sx, sy);
		}
		wyo_seat_pointer_notify_motion(server->seat, time, sx, sy);
		wyo_seat_pointer_notify_frame(server->seat);
		return;
	}

	if (server->seat->pointer_state.focused_surface) {
		wyo_seat_pointer_clear_focus(server->seat);
		wyo_seat_pointer_notify_frame(server->seat);
	}
}

static bool surface_is_popup(Server *server, struct wyo_surface *surface) {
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
		input_set_cursor(server, "left_ptr");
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

static void ext_idle_activity(struct wyo_seat *seat);

static void process_cursor(Server *server, uint64_t time_msec) {
	ext_idle_activity(server->seat);
    if (server->shutting_down) return;

    if (server->seat->pointer_state.button_count > 0) {
        struct wyo_surface *focused = server->seat->pointer_state.focused_surface;
        if (!focused) {
            return;
        }

        double sx = 0.0;
        double sy = 0.0;
        struct wyo_surface *under = surface_at_cursor(server, &sx, &sy);

        if (under == focused) {
            wyo_seat_pointer_notify_motion(server->seat, time_msec, sx, sy);
            wyo_seat_pointer_notify_frame(server->seat);
        }

        return;
    }

    double sx = 0.0;
    double sy = 0.0;
    struct wyo_surface *surface = surface_at_cursor(server, &sx, &sy);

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
                input_set_cursor(server, "left_ptr");
            }

            wyo_seat_pointer_notify_enter(server->seat, surface, sx, sy);
        }

        wyo_seat_pointer_notify_motion(server->seat, time_msec, sx, sy);
        wyo_seat_pointer_notify_frame(server->seat);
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
						input_set_cursor(server, "left_ptr");
					}
					/* bridge: the object is created by our compositor; wlroots-owned API declares it as wlr_surface */ wyo_seat_pointer_notify_enter(server->seat, (struct wyo_surface *)view->xwayland.xsurface->surface, local_sx, local_sy);
				}
				wyo_seat_pointer_notify_motion(server->seat, time_msec, local_sx, local_sy);
				wyo_seat_pointer_notify_frame(server->seat);
				return;
			}
  #endif
			if (view->type == VIEW_TYPE_XDG && view->xdg.xdg_surface && view->xdg.xdg_surface->surface) {
				double local_sx = server->cursor->x - view->x;
				double local_sy = server->cursor->y - view->y;
				if (server->seat->pointer_state.focused_surface != view->xdg.xdg_surface->surface) {
					if (server->xcursor_manager) {
						input_set_cursor(server, "left_ptr");
					}
					wyo_seat_pointer_notify_enter(server->seat, view->xdg.xdg_surface->surface, local_sx, local_sy);
				}
				wyo_seat_pointer_notify_motion(server->seat, time_msec, local_sx, local_sy);
				wyo_seat_pointer_notify_frame(server->seat);
				return;
			}
			if (server->xcursor_manager) {
				input_set_cursor(server, "left_ptr");
			}
			wyo_seat_pointer_clear_focus(server->seat);
			wyo_seat_pointer_notify_frame(server->seat);
			return;
		}

    server_focus_view(server, NULL);

    if (server->xcursor_manager) {
        input_set_cursor(server, "left_ptr");
    }

    wyo_seat_keyboard_notify_clear_focus(server->seat);
    wyo_seat_pointer_clear_focus(server->seat);
    wyo_seat_pointer_notify_frame(server->seat);

    server->cursor_restore_pending = false;
}

void input_mark_cursor_output(Server *server) {
    if (!server || !server->cursor) return;
    Output *out = output_at(server, server->cursor->x, server->cursor->y);
    if (!out || !out->wyo_output) return;
    out->render_pending = true;
    wyo_output_schedule_frame(out->wyo_output);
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
        wyo_scene_node_destroy(&server->drag_icon_tree->node);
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
        wyo_scene_node_set_position(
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
    struct wyo_drag *drag = data;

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
        server->drag_icon_tree = wyo_scene_tree_create(server->scene_tree);
        if (server->drag_icon_tree) {
            wyo_scene_subsurface_tree_create(server->drag_icon_tree, drag->icon->surface);
            wyo_scene_node_raise_to_top(&server->drag_icon_tree->node);
            wyo_scene_node_set_position(
                &server->drag_icon_tree->node,
                (int)server->cursor->x,
                (int)server->cursor->y
            );
        }
    }
}

static void handle_request_start_drag(struct wl_listener *listener, void *data) {
	Server *server = wl_container_of(listener, server, request_start_drag);
	struct wyo_seat_request_start_drag_event *event = data;
	if (wyo_seat_validate_pointer_grab_serial(server->seat, event->origin, event->serial)) {
		wyo_seat_start_pointer_drag(server->seat, event->drag, event->serial);
	} else {
		wyo_data_source_destroy(event->drag->source);
	}
}

static void handle_cursor_motion(struct wl_listener *listener, void *data) {
	Server *server = wl_container_of(listener, server, cursor_motion);
	struct wlr_pointer_motion_event *event = data;

	if (server->shutting_down) return;

	if (server->active_constraint && server->active_constraint->type == WYO_POINTER_CONSTRAINT_V1_LOCKED) {
		if (server->relative_pointer_manager) {
			wyo_relative_pointer_send_motion(
				server->relative_pointer_manager, server->seat,
				(uint64_t)event->time_msec * 1000,
				event->delta_x, event->delta_y,
				event->unaccel_dx, event->unaccel_dy
			);
		}
		wyo_seat_pointer_notify_frame(server->seat);
		return;
	}

	wyo_cursor_move(server->cursor, &event->pointer->base, event->delta_x, event->delta_y);

	if (server->relative_pointer_manager) {
		wyo_relative_pointer_send_motion(
			server->relative_pointer_manager, server->seat,
			(uint64_t)event->time_msec * 1000,
			event->delta_x, event->delta_y,
			event->unaccel_dx, event->unaccel_dy
		);
	}

	if (server->cursor_hidden) return;
	cursor_try_restore(server, animation_now_ms());

    if (server->drag_icon_tree) {
        wyo_scene_node_set_position(
            &server->drag_icon_tree->node,
            (int)server->cursor->x,
            (int)server->cursor->y
        );
    }

    if (!server->drag.active && !server->dnd_active && server->cursor_restore_pending) {
        if (server->xcursor_manager) {
            input_set_cursor(server, "left_ptr");
        }

        server->cursor_restore_pending = false;
    }

    if (server->drag.active) {
        process_drag(server);
    } else if (server->dnd_active) {
        double sx = 0.0;
        double sy = 0.0;
        struct wyo_surface *surface = surface_at_cursor(server, &sx, &sy);
        if (surface) {
            wyo_seat_pointer_notify_enter(server->seat, surface, sx, sy);
            wyo_seat_pointer_notify_motion(server->seat, event->time_msec, sx, sy);
        } else {
            wyo_seat_pointer_clear_focus(server->seat);
        }
        wyo_seat_pointer_notify_frame(server->seat);
    } else {
        process_cursor(server, event->time_msec);
    }
    input_mark_cursor_output(server);
}

static void handle_cursor_motion_absolute(struct wl_listener *listener, void *data) {
	Server *server = wl_container_of(listener, server, cursor_motion_absolute);
	struct wlr_pointer_motion_absolute_event *event = data;

	if (server->shutting_down) return;

	if (server->active_constraint && server->active_constraint->type == WYO_POINTER_CONSTRAINT_V1_LOCKED) {
		wyo_seat_pointer_notify_frame(server->seat);
		return;
	}

	wyo_cursor_warp_absolute(server->cursor, &event->pointer->base, event->x, event->y);

	if (server->cursor_hidden) return;
	cursor_try_restore(server, animation_now_ms());

    if (server->drag_icon_tree) {
        wyo_scene_node_set_position(
            &server->drag_icon_tree->node,
            (int)server->cursor->x,
            (int)server->cursor->y
        );
    }

    if (!server->drag.active && !server->dnd_active && server->cursor_restore_pending) {
        if (server->xcursor_manager) {
            input_set_cursor(server, "left_ptr");
        }

        server->cursor_restore_pending = false;
    }

    if (server->drag.active) {
        process_drag(server);
    } else if (server->dnd_active) {
        double sx = 0.0;
        double sy = 0.0;
        struct wyo_surface *surface = surface_at_cursor(server, &sx, &sy);
        if (surface) {
            wyo_seat_pointer_notify_enter(server->seat, surface, sx, sy);
            wyo_seat_pointer_notify_motion(server->seat, event->time_msec, sx, sy);
        } else {
            wyo_seat_pointer_clear_focus(server->seat);
        }
        wyo_seat_pointer_notify_frame(server->seat);
    } else {
        process_cursor(server, event->time_msec);
    }
    input_mark_cursor_output(server);
}

static bool surface_allows_keyboard(Server *server, struct wyo_surface *surface) {
    if (!surface) return false;

    struct wyo_surface *root = wyo_surface_get_root_surface(surface);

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
		wyo_seat_pointer_notify_button(
			server->seat,
			event->time_msec,
			event->button,
			event->state
		);
		wyo_seat_pointer_notify_frame(server->seat);
		return;
	}

	if (server->active_constraint && server->active_constraint->type == WYO_POINTER_CONSTRAINT_V1_LOCKED) {
		wyo_seat_pointer_notify_button(
			server->seat,
			event->time_msec,
			event->button,
			event->state
		);
		wyo_seat_pointer_notify_frame(server->seat);
		return;
	}

	cursor_try_restore(server, animation_now_ms());

    uint32_t modifiers = 0;
    if (server->active_keyboard) {
        modifiers = wyo_keyboard_get_modifiers(server->active_keyboard);
    }

    bool super_pressed = (modifiers & WLR_MODIFIER_LOGO) != 0;

    if (super_pressed && event->state == WL_POINTER_BUTTON_STATE_PRESSED) {
        double sx = 0.0;
        double sy = 0.0;
        struct wyo_surface *surface = surface_at_cursor(server, &sx, &sy);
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

                wyo_seat_pointer_clear_focus(server->seat);

                if (server->xcursor_manager) {
                    input_set_cursor(server, "left_ptr");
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
                input_set_cursor(server, "left_ptr");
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
        struct wyo_surface *under = server->seat->pointer_state.focused_surface;
        struct wyo_surface *popup_surface = (struct wyo_surface *)x11_popup->xwayland.xsurface->surface;
        /* Fire unless the click is on the popup itself. The old
         * non-X11-only condition missed clicks on the client's own
         * main window (also Xwayland): the menu grab never saw the
         * click, so menus stayed open forever (Ardour). */
        if (under != popup_surface) {
            double px = server->cursor->x - x11_popup->x;
            double py = server->cursor->y - x11_popup->y;
            wyo_seat_pointer_notify_enter(server->seat, popup_surface, px, py);
            wyo_seat_pointer_notify_motion(server->seat, event->time_msec, px, py);
            wyo_seat_pointer_notify_frame(server->seat);
            wyo_seat_pointer_notify_button(server->seat, event->time_msec,
                                          event->button, WL_POINTER_BUTTON_STATE_PRESSED);
            wyo_seat_pointer_notify_button(server->seat, event->time_msec,
                                          event->button, WL_POINTER_BUTTON_STATE_RELEASED);
            wyo_seat_pointer_notify_frame(server->seat);
        }
    }
#endif

    if (event->state == WL_POINTER_BUTTON_STATE_PRESSED) {
        double sx = 0.0;
        double sy = 0.0;
        struct wyo_surface *surface = surface_at_cursor(server, &sx, &sy);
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

	wyo_seat_pointer_notify_button(
		server->seat,
		event->time_msec,
		event->button,
		event->state
	);
	if (event->state == WL_POINTER_BUTTON_STATE_RELEASED) {
		process_cursor(server, event->time_msec);
	}
	wyo_seat_pointer_notify_frame(server->seat);
   }

#ifdef WYO_WS_DEBUG
/* Test-only: warp the cursor and deliver a click through the normal path. */
void input_debug_click(struct Server *server, double x, double y, int button) {
    if (!server || !server->cursor || !server->seat) return;
    wyo_cursor_warp(server->cursor, NULL, x, y);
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

/* Test-only: run the toggle-floating keybind action on the focused view. */
void input_debug_toggle_floating(struct Server *server) {
    if (!server) return;
    ConfigKeybind bind = {0};
    bind.action = ACTION_TOGGLE_FLOATING;
    handle_keybind_action(server, &bind);
    fprintf(stderr, "WYODBG togfloat done\n");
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

static bool shortcuts_inhibited(struct Server *server);

static void handle_key(struct wl_listener *listener, void *data) {
    Keyboard *keyboard = wl_container_of(listener, keyboard, key);
    Server *server = keyboard->server;

    if (server->shutting_down) return;

    ext_idle_activity(server->seat);
    struct wlr_keyboard_key_event *event = data;

    server->active_keyboard = keyboard->wlr_keyboard;

    bool handled = false;

    if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        uint32_t modifiers = wyo_keyboard_get_modifiers(keyboard->wlr_keyboard);

        const xkb_keysym_t *syms = NULL;
        int nsyms = 0;

        struct xkb_state *state = keyboard->wlr_keyboard->xkb_state;
        if (state) {
            nsyms = xkb_state_key_get_syms(state, event->keycode + 8, &syms);
        }

        if (!shortcuts_inhibited(server)) {
            handled = handle_keybind_event(server, modifiers, event->keycode, syms, nsyms);
        }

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
                        wyo_session_change_vt(server->session, (unsigned)vt);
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

        wyo_seat_set_keyboard(server->seat, keyboard->wlr_keyboard);
        wyo_seat_keyboard_notify_key(server->seat, event->time_msec, event->keycode, event->state);
    }
}

static void handle_modifiers(struct wl_listener *listener, void *data) {
    Keyboard *keyboard = wl_container_of(listener, keyboard, modifiers);
    Server *server = keyboard->server;
    (void)data;

    server->active_keyboard = keyboard->wlr_keyboard;

    wyo_seat_set_keyboard(server->seat, keyboard->wlr_keyboard);
    wyo_seat_keyboard_notify_modifiers(server->seat, &keyboard->wlr_keyboard->modifiers);
}

static void input_handle_keyboard_destroy(struct wl_listener *listener, void *data) {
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
        wyo_seat_set_keyboard(server->seat, server->active_keyboard);
    }

    uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
    if (!wl_list_empty(&server->keyboards)) {
        caps |= WL_SEAT_CAPABILITY_KEYBOARD;
    }
    wyo_seat_set_capabilities(server->seat, caps);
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
        wyo_keyboard_set_keymap(kb->wlr_keyboard, keymap);
    }

    xkb_keymap_unref(server->xkb_keymap);
    server->xkb_keymap = keymap;
}
static Keyboard *keyboard_create(Server *server, struct wlr_input_device *device) {
    Keyboard *keyboard = calloc(1, sizeof(Keyboard));
    if (!keyboard) return NULL;

    keyboard->server = server;
    keyboard->device = device;
    keyboard->wlr_keyboard = wyo_keyboard_from_input_device(device);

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

    /* wyo_keyboard_set_keymap() takes its own reference. */
    wyo_keyboard_set_keymap(keyboard->wlr_keyboard, server->xkb_keymap);

    wyo_keyboard_set_repeat_info(keyboard->wlr_keyboard, 25, 600);

    keyboard->key.notify = handle_key;
    wl_signal_add(&keyboard->wlr_keyboard->events.key, &keyboard->key);

    keyboard->modifiers.notify = handle_modifiers;
    wl_signal_add(&keyboard->wlr_keyboard->events.modifiers, &keyboard->modifiers);

    keyboard->destroy.notify = input_handle_keyboard_destroy;
    wl_signal_add(&device->events.destroy, &keyboard->destroy);

    wl_list_insert(&server->keyboards, &keyboard->link);

    wyo_seat_set_keyboard(server->seat, keyboard->wlr_keyboard);
    server->active_keyboard = keyboard->wlr_keyboard;

    return keyboard;
}

static void handle_new_input(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, new_input);
    struct wlr_input_device *device = data;

    if (device->type == WLR_INPUT_DEVICE_KEYBOARD) {
        keyboard_create(server, device);
    } else if (device->type == WLR_INPUT_DEVICE_POINTER) {
        wyo_cursor_attach_input_device(server->cursor, device);
    } else if (device->type == WLR_INPUT_DEVICE_TABLET) {
        if (server->tablet_manager) {
            struct wlr_tablet *tablet = wyo_tablet_from_input_device(device);
            tablet->data = wyo_tablet_create(server->tablet_manager,
                server->seat, device);
        }
    } else if (device->type == WLR_INPUT_DEVICE_TABLET_PAD) {
        if (server->tablet_manager) {
            struct wlr_tablet_pad *pad = wyo_tablet_pad_from_input_device(device);
            pad->data = wyo_tablet_pad_create(server->tablet_manager,
                server->seat, device);
        }
    }

    uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
    if (!wl_list_empty(&server->keyboards)) {
        caps |= WL_SEAT_CAPABILITY_KEYBOARD;
    }

    wyo_seat_set_capabilities(server->seat, caps);
}

static void handle_cursor_axis(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, cursor_axis);
    struct wlr_pointer_axis_event *event = data;
    if (server->shutting_down) return;
	if (server->drag.active || server->dnd_active) return;

	if (server->active_constraint && server->active_constraint->type == WYO_POINTER_CONSTRAINT_V1_LOCKED) {
		wyo_seat_pointer_notify_axis(
			server->seat,
			event->time_msec,
			event->orientation,
			event->delta,
			event->delta_discrete,
			event->source,
			event->relative_direction
		);
		wyo_seat_pointer_notify_frame(server->seat);
		return;
	}

    if (server->drag_icon_tree) {
        wyo_scene_node_set_position(
            &server->drag_icon_tree->node,
            (int)server->cursor->x,
            (int)server->cursor->y
        );
    }

    process_cursor(server, event->time_msec);

    wyo_seat_pointer_notify_axis(
        server->seat,
        event->time_msec,
        event->orientation,
        event->delta,
        event->delta_discrete,
        event->source,
        event->relative_direction
    );

    wyo_seat_pointer_notify_frame(server->seat);
}

static void handle_request_set_cursor(struct wl_listener *listener, void *data) {
	Server *server = wl_container_of(listener, server, request_set_cursor);
	struct wyo_seat_pointer_request_set_cursor_event *event = data;

	if (!server || !server->seat || !server->cursor || !event) {
		return;
	}

	if (event->seat_client != server->seat->pointer_state.focused_client) {
		return;
	}

	if (server->active_constraint && server->active_constraint->type == WYO_POINTER_CONSTRAINT_V1_LOCKED) {
		return;
	}

	if (event->surface) {
		bool hidden = wyo_surface_get_texture(event->surface) == NULL;

		wyo_cursor_set_surface(
			server->cursor,
			(struct wlr_surface *)event->surface,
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

    char xcursor_dir[PATH_MAX + 16];
    char theme_dir[PATH_MAX + 24];
    char index_path[PATH_MAX + 40];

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
        wyo_cursor_unset_image(server->cursor);
        wyo_xcursor_manager_destroy(server->xcursor_manager);
        server->xcursor_manager = NULL;
    }

    const char *theme = server->config.cursor_theme[0] ? server->config.cursor_theme : NULL;
    uint32_t size = server->config.cursor_size > 0 ? (uint32_t)server->config.cursor_size : 24;

    server->xcursor_manager = wyo_xcursor_manager_create(theme, size);
    if (!server->xcursor_manager) {
        return;
    }

    wyo_xcursor_manager_load(server->xcursor_manager, 1.0f);

    Output *output;
    wl_list_for_each(output, &server->outputs, link) {
        if (output->wyo_output && output->wyo_output->scale > 0.0f) {
            wyo_xcursor_manager_load(server->xcursor_manager, output->wyo_output->scale);
        }
    }

    input_set_cursor(server, "left_ptr");

    /* Keep Xwayland's own cursor on the same theme after a reload. */
    server_xwayland_update_cursor(server);
}

void input_init(Server *server) {
    wl_list_init(&server->keyboards);

    server->cursor = wyo_cursor_create();
    wyo_cursor_attach_output_layout(server->cursor, server->output_layout);

    wyo_cursor_warp(server->cursor, NULL, 0, 0);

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

    wyo_seat_set_capabilities(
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
    wyo_seat_set_keyboard(server->seat, NULL);
    listener_remove(&server->request_set_cursor);
    if (server->cursor) {
        wyo_cursor_destroy(server->cursor);
        server->cursor = NULL;
    }
    if (server->xcursor_manager) {
        wyo_xcursor_manager_destroy(server->xcursor_manager);
        server->xcursor_manager = NULL;
    }
}

/*
 * The code below was ported into wyoWM from wlroots 0.20.2
 * (MIT licensed, see the notices in the section header).
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
/*
 * Cursor theme loading, ported in-tree from wlroots 0.20.2.
 *
 * xcursor.c: Copyright (c) 2002 Keith Packard
 * wlr_xcursor.c: Copyright (c) 2012 Intel Corporation
 * cursor data: Copyright 1999 SuSE, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#ifndef ICONDIR
#define ICONDIR "/usr/share/icons"
#endif

struct xcf_image {
	uint32_t version;
	uint32_t size;
	uint32_t width;
	uint32_t height;
	uint32_t xhot;
	uint32_t yhot;
	uint32_t delay;
	uint32_t *pixels;
};

struct xcf_images {
	int nimage;
	struct xcf_image **images;
	char *name;
};

/*
 * Cursor files start with a header.  The header
 * contains a magic number, a version number and a
 * table of contents which has type and offset information
 * for the remaining tables in the file.
 *
 * File minor versions increment for compatible changes
 * File major versions increment for incompatible changes (never, we hope)
 *
 * Chunks of the same type are always upward compatible.  Incompatible
 * changes are made with new chunk types; the old data can remain under
 * the old type.  Upward compatible changes can add header data as the
 * header lengths are specified in the file.
 *
 *  File:
 *	FileHeader
 *	LISTofChunk
 *
 *  FileHeader:
 *	CARD32		magic	    magic number
 *	CARD32		header	    bytes in file header
 *	CARD32		version	    file version
 *	CARD32		ntoc	    number of toc entries
 *	LISTofFileToc   toc	    table of contents
 *
 *  FileToc:
 *	CARD32		type	    entry type
 *	CARD32		subtype	    entry subtype (size for images)
 *	CARD32		position    absolute file position
 */

#define XCURSOR_MAGIC 0x72756358 /* "Xcur" LSBFirst */

/*
 * This version number is stored in cursor files; changes to the
 * file format require updating this version number
 */
#define XCURSOR_FILE_MAJOR 1
#define XCURSOR_FILE_MINOR 0
#define XCURSOR_FILE_VERSION ((XCURSOR_FILE_MAJOR << 16) | (XCURSOR_FILE_MINOR))
#define XCURSOR_FILE_HEADER_LEN (4 * 4)
#define XCURSOR_FILE_TOC_LEN (3 * 4)

struct xcf_file_toc {
	uint32_t type; /* chunk type */
	uint32_t subtype; /* subtype (size for images) */
	uint32_t position; /* absolute position in file */
};

struct xcf_file_header {
	uint32_t magic; /* magic number */
	uint32_t header; /* byte length of header */
	uint32_t version; /* file version number */
	uint32_t ntoc; /* number of toc entries */
	struct xcf_file_toc *tocs; /* table of contents */
};

/*
 * The rest of the file is a list of chunks, each tagged by type
 * and version.
 *
 *  Chunk:
 *	ChunkHeader
 *	<extra type-specific header fields>
 *	<type-specific data>
 *
 *  ChunkHeader:
 *	CARD32	    header	bytes in chunk header + type header
 *	CARD32	    type	chunk type
 *	CARD32	    subtype	chunk subtype
 *	CARD32	    version	chunk type version
 */

#define XCURSOR_CHUNK_HEADER_LEN (4 * 4)

struct xcf_chunk_header {
	uint32_t header; /* bytes in chunk header */
	uint32_t type; /* chunk type */
	uint32_t subtype; /* chunk subtype (size for images) */
	uint32_t version; /* version of this type */
};

/*
 * Each cursor image occupies a separate image chunk.
 * The length of the image header follows the chunk header
 * so that future versions can extend the header without
 * breaking older applications
 *
 *  Image:
 *	ChunkHeader	header	chunk header
 *	CARD32		width	actual width
 *	CARD32		height	actual height
 *	CARD32		xhot	hot spot x
 *	CARD32		yhot	hot spot y
 *	CARD32		delay	animation delay
 *	LISTofCARD32	pixels	ARGB pixels
 */

#define XCURSOR_IMAGE_TYPE 0xfffd0002
#define XCURSOR_IMAGE_VERSION 1
#define XCURSOR_IMAGE_HEADER_LEN (XCURSOR_CHUNK_HEADER_LEN + (5*4))
#define XCURSOR_IMAGE_MAX_SIZE 0x7fff /* 32767x32767 max cursor size */

/*
 * From libXcursor/src/file.c
 */

static struct xcf_image *
xcf_image_create(int width, int height)
{
	struct xcf_image *image;

	if (width < 0 || height < 0)
		return NULL;
	if (width > XCURSOR_IMAGE_MAX_SIZE || height > XCURSOR_IMAGE_MAX_SIZE)
		return NULL;

	image = malloc(sizeof(*image) +
		       width * height * sizeof(uint32_t));
	if (!image)
		return NULL;
	image->version = XCURSOR_IMAGE_VERSION;
	image->pixels = (uint32_t *) (image + 1);
	image->size = width > height ? width : height;
	image->width = width;
	image->height = height;
	image->delay = 0;
	return image;
}

static void
xcf_image_destroy(struct xcf_image *image)
{
	free(image);
}

static struct xcf_images *
xcf_images_create(int size)
{
	struct xcf_images *images;

	images = malloc(sizeof(*images) +
			size * sizeof(struct xcf_image *));
	if (!images)
		return NULL;
	images->nimage = 0;
	images->images = (struct xcf_image **) (images + 1);
	images->name = NULL;
	return images;
}

void
xcf_images_destroy(struct xcf_images *images)
{
	int n;

	if (!images)
		return;

	for (n = 0; n < images->nimage; n++)
		xcf_image_destroy(images->images[n]);
	free(images->name);
	free(images);
}

static bool
xcf_read_uint(FILE *file, uint32_t *u)
{
	unsigned char bytes[4];

	if (!file || !u)
		return false;

	if (fread(bytes, 1, 4, file) != 4)
		return false;

	*u = ((uint32_t)(bytes[0]) << 0) |
		 ((uint32_t)(bytes[1]) << 8) |
		 ((uint32_t)(bytes[2]) << 16) |
		 ((uint32_t)(bytes[3]) << 24);
	return true;
}

static void
xcf_file_header_destroy(struct xcf_file_header *file_header)
{
	free(file_header);
}

static struct xcf_file_header *
xcf_file_header_create(uint32_t ntoc)
{
	struct xcf_file_header *file_header;

	if (ntoc > 0x10000)
		return NULL;
	file_header = malloc(sizeof(*file_header) +
			    ntoc * sizeof(struct xcf_file_toc));
	if (!file_header)
		return NULL;
	file_header->magic = XCURSOR_MAGIC;
	file_header->header = XCURSOR_FILE_HEADER_LEN;
	file_header->version = XCURSOR_FILE_VERSION;
	file_header->ntoc = ntoc;
	file_header->tocs = (struct xcf_file_toc *) (file_header + 1);
	return file_header;
}

static struct xcf_file_header *
xcf_read_file_header(FILE *file)
{
	struct xcf_file_header head, *file_header;
	uint32_t skip;
	unsigned int n;

	if (!file)
		return NULL;

	if (!xcf_read_uint(file, &head.magic))
		return NULL;
	if (head.magic != XCURSOR_MAGIC)
		return NULL;
	if (!xcf_read_uint(file, &head.header))
		return NULL;
	if (!xcf_read_uint(file, &head.version))
		return NULL;
	if (!xcf_read_uint(file, &head.ntoc))
		return NULL;
	skip = head.header - XCURSOR_FILE_HEADER_LEN;
	if (skip)
		if (fseek(file, skip, SEEK_CUR) == EOF)
			return NULL;
	file_header = xcf_file_header_create(head.ntoc);
	if (!file_header)
		return NULL;
	file_header->magic = head.magic;
	file_header->header = head.header;
	file_header->version = head.version;
	file_header->ntoc = head.ntoc;
	for (n = 0; n < file_header->ntoc; n++) {
		if (!xcf_read_uint(file, &file_header->tocs[n].type))
			break;
		if (!xcf_read_uint(file, &file_header->tocs[n].subtype))
			break;
		if (!xcf_read_uint(file, &file_header->tocs[n].position))
			break;
	}
	if (n != file_header->ntoc) {
		xcf_file_header_destroy(file_header);
		return NULL;
	}
	return file_header;
}

static bool
xcf_seek_to_toc(FILE *file,
		    struct xcf_file_header *file_header,
		    int toc)
{
	if (!file || !file_header ||
	    fseek(file, file_header->tocs[toc].position, SEEK_SET) == EOF)
		return false;
	return true;
}

static bool
xcf_file_read_chunk_header(FILE *file,
			       struct xcf_file_header *file_header,
			       int toc,
			       struct xcf_chunk_header *chunk_header)
{
	if (!file || !file_header || !chunk_header)
		return false;
	if (!xcf_seek_to_toc(file, file_header, toc))
		return false;
	if (!xcf_read_uint(file, &chunk_header->header))
		return false;
	if (!xcf_read_uint(file, &chunk_header->type))
		return false;
	if (!xcf_read_uint(file, &chunk_header->subtype))
		return false;
	if (!xcf_read_uint(file, &chunk_header->version))
		return false;
	/* sanity check */
	if (chunk_header->type != file_header->tocs[toc].type ||
	    chunk_header->subtype != file_header->tocs[toc].subtype)
		return false;
	return true;
}

static uint32_t
xcf_dist(uint32_t a, uint32_t b)
{
	return a > b ? a - b : b - a;
}

static uint32_t
xcf_file_best_size(struct xcf_file_header *file_header,
		       uint32_t size, int *nsizesp)
{
	unsigned int n;
	int nsizes = 0;
	uint32_t best_size = 0;
	uint32_t this_size;

	if (!file_header || !nsizesp)
		return 0;

	for (n = 0; n < file_header->ntoc; n++) {
		if (file_header->tocs[n].type != XCURSOR_IMAGE_TYPE)
			continue;
		this_size = file_header->tocs[n].subtype;
		if (!best_size || xcf_dist(this_size, size) < xcf_dist(best_size, size)) {
			best_size = this_size;
			nsizes = 1;
		} else if (this_size == best_size) {
			nsizes++;
		}
	}
	*nsizesp = nsizes;
	return best_size;
}

static int
xcf_find_image_toc(struct xcf_file_header *file_header,
		       uint32_t size, int count)
{
	unsigned int toc;
	uint32_t this_size;

	if (!file_header)
		return 0;

	for (toc = 0; toc < file_header->ntoc; toc++) {
		if (file_header->tocs[toc].type != XCURSOR_IMAGE_TYPE)
			continue;
		this_size = file_header->tocs[toc].subtype;
		if (this_size != size)
			continue;
		if (!count)
			break;
		count--;
	}
	if (toc == file_header->ntoc)
		return -1;
	return toc;
}

static struct xcf_image *
xcf_read_image(FILE *file,
		   struct xcf_file_header *file_header,
		   int toc)
{
	struct xcf_chunk_header chunk_header;
	struct xcf_image head;
	struct xcf_image *image;
	int n;
	uint32_t *p;

	if (!file || !file_header)
		return NULL;

	if (!xcf_file_read_chunk_header(file, file_header, toc, &chunk_header))
		return NULL;
	if (!xcf_read_uint(file, &head.width))
		return NULL;
	if (!xcf_read_uint(file, &head.height))
		return NULL;
	if (!xcf_read_uint(file, &head.xhot))
		return NULL;
	if (!xcf_read_uint(file, &head.yhot))
		return NULL;
	if (!xcf_read_uint(file, &head.delay))
		return NULL;
	/* sanity check data */
	if (head.width > XCURSOR_IMAGE_MAX_SIZE ||
	    head.height > XCURSOR_IMAGE_MAX_SIZE)
		return NULL;
	if (head.width == 0 || head.height == 0)
		return NULL;
	if (head.xhot > head.width || head.yhot > head.height)
		return NULL;

	/* Create the image and initialize it */
	image = xcf_image_create(head.width, head.height);
	if (image == NULL)
		return NULL;
	if (chunk_header.version < image->version)
		image->version = chunk_header.version;
	image->size = chunk_header.subtype;
	image->xhot = head.xhot;
	image->yhot = head.yhot;
	image->delay = head.delay;
	n = image->width * image->height;
	p = image->pixels;
	while (n--) {
		if (!xcf_read_uint(file, p)) {
			xcf_image_destroy(image);
			return NULL;
		}
		p++;
	}
	return image;
}

static struct xcf_images *
xcf_load_images(FILE *file, int size)
{
	struct xcf_file_header *file_header;
	uint32_t best_size;
	int nsize;
	struct xcf_images *images;
	int n;
	int toc;

	if (!file || size < 0)
		return NULL;
	file_header = xcf_read_file_header(file);
	if (!file_header)
		return NULL;
	best_size = xcf_file_best_size(file_header, (uint32_t) size, &nsize);
	if (!best_size) {
		xcf_file_header_destroy(file_header);
		return NULL;
	}
	images = xcf_images_create(nsize);
	if (!images) {
		xcf_file_header_destroy(file_header);
		return NULL;
	}
	for (n = 0; n < nsize; n++) {
		toc = xcf_find_image_toc(file_header, best_size, n);
		if (toc < 0)
			break;
		images->images[images->nimage] = xcf_read_image(file, file_header,
								    toc);
		if (!images->images[images->nimage])
			break;
		images->nimage++;
	}
	xcf_file_header_destroy(file_header);
	if (images->nimage != nsize) {
		xcf_images_destroy(images);
		images = NULL;
	}
	return images;
}

/*
 * From libXcursor/src/library.c
 */

#ifndef XCURSORPATH
#define XCURSORPATH "~/.icons:/usr/share/icons:/usr/share/pixmaps:~/.cursors:/usr/share/cursors/xorg-x11:"ICONDIR
#endif

#define XDG_DATA_HOME_FALLBACK "~/.local/share"
#define CURSORDIR "/icons"

/** Get search path for cursor themes
 *
 * This function builds the list of directories to look for cursor
 * themes in.  The format is PATH-like: directories are separated by
 * colons.
 *
 * The memory block returned by this function is allocated on the heap
 * and must be freed by the caller.
 */
static char *
xcf_library_path(void)
{
	const char *env_var, *suffix;
	char *path;
	size_t path_size;

	env_var = getenv("XCURSOR_PATH");
	if (env_var)
		return strdup(env_var);

	env_var = getenv("XDG_DATA_HOME");
	if (!env_var || env_var[0] != '/')
		env_var = XDG_DATA_HOME_FALLBACK;

	suffix = CURSORDIR ":" XCURSORPATH;
	path_size = strlen(env_var) + strlen(suffix) + 1;
	path = malloc(path_size);
	if (!path)
		return NULL;
	snprintf(path, path_size, "%s%s", env_var, suffix);
	return path;
}

static char *
xcf_build_theme_dir(const char *dir, const char *theme)
{
	const char *colon;
	const char *tcolon;
	char *full;
	const char *home, *homesep;
	size_t dirlen;
	size_t homelen;
	size_t themelen;
	size_t full_size;

	if (!dir || !theme)
		return NULL;

	colon = strchr(dir, ':');
	if (!colon)
		colon = dir + strlen(dir);

	dirlen = colon - dir;

	tcolon = strchr(theme, ':');
	if (!tcolon)
		tcolon = theme + strlen(theme);

	themelen = tcolon - theme;

	home = "";
	homelen = 0;
	homesep = "";
	if (*dir == '~') {
		home = getenv("HOME");
		if (!home)
			return NULL;
		homelen = strlen(home);
		homesep = "/";
		dir++;
		dirlen--;
	}

	/*
	 * add space for any needed directory separators, one per component,
	 * and one for the trailing null
	 */
	full_size = 1 + homelen + 1 + dirlen + 1 + themelen + 1;
	full = malloc(full_size);
	if (!full)
		return NULL;
	snprintf(full, full_size, "%s%s%.*s/%.*s", home, homesep,
		 (int)dirlen, dir, (int)themelen, theme);
	return full;
}

static char *
xcf_build_fullname(const char *dir, const char *subdir, const char *file)
{
	char *full;
	size_t full_size;

	if (!dir || !subdir || !file)
		return NULL;

	full_size = strlen(dir) + 1 + strlen(subdir) + 1 + strlen(file) + 1;
	full = malloc(full_size);
	if (!full)
		return NULL;
	snprintf(full, full_size, "%s/%s/%s", dir, subdir, file);
	return full;
}

static const char *
xcf_next_path(const char *path)
{
	const char *colon = strchr(path, ':');

	if (!colon)
		return NULL;
	return colon + 1;
}

static bool
xcf_white(char c)
{
	return c == ' ' || c == '\t' || c == '\n';
}

static bool
xcf_sep(char c)
{
	return c == ';' || c == ',';
}

static char *
xcf_theme_inherits(const char *full)
{
	char *line = NULL;
	size_t line_size = 0;
	char *result = NULL;
	FILE *f;

	if (!full)
		return NULL;

	f = fopen(full, "r");
	if (!f)
		return NULL;

	while (getline(&line, &line_size, f) >= 0) {
		const char *l;
		char *r;

		if (strncmp(line, "Inherits", 8))
			continue;

		l = line + 8;
		while (*l == ' ')
			l++;
		if (*l != '=')
			continue;
		l++;
		while (*l == ' ')
			l++;
		result = malloc(strlen(l) + 1);
		if (!result)
			break;

		r = result;
		while (*l) {
			while (xcf_sep(*l) || xcf_white(*l))
				l++;
			if (!*l)
				break;
			if (r != result)
				*r++ = ':';
			while (*l && !xcf_white(*l) && !xcf_sep(*l))
				*r++ = *l++;
		}
		*r++ = '\0';

		break;
	}

	fclose(f);
	free(line);

	return result;
}

static void
xcf_load_all_cursors_from_dir(const char *path, int size,
			  void (*load_callback)(struct xcf_images *, void *),
			  void *user_data)
{
	FILE *f;
	DIR *dir = opendir(path);
	struct dirent *ent;
	char *full;
	struct xcf_images *images;

	if (!dir)
		return;

	for (ent = readdir(dir); ent; ent = readdir(dir)) {
#ifdef _DIRENT_HAVE_D_TYPE
		if (ent->d_type != DT_UNKNOWN &&
		    ent->d_type != DT_REG &&
		    ent->d_type != DT_LNK)
			continue;
#endif

		full = xcf_build_fullname(path, "", ent->d_name);
		if (!full)
			continue;

		f = fopen(full, "r");
		if (!f) {
			free(full);
			continue;
		}

		images = xcf_load_images(f, size);

		if (images) {
			images->name = strdup(ent->d_name);
			load_callback(images, user_data);
		}

		fclose(f);
		free(full);
	}

	closedir(dir);
}

struct xcf_nodelist {
	size_t nodelen;
	const char *node;
	struct xcf_nodelist *next;
};

static bool
xcf_nodelist_contains(struct xcf_nodelist *nodelist, const char *s, size_t ss) {
	struct xcf_nodelist *vi;
	for (vi = nodelist; vi && vi->node; vi = vi->next) {
		if (vi->nodelen == ss && !strncmp(s, vi->node, vi->nodelen))
			return true;
	}
	return false;
}

static void
xcf_load_theme_protected(const char *theme,
			     int size,
			     void (*load_callback)(struct xcf_images *, void *),
			     void *user_data,
			     struct xcf_nodelist *visited_nodes)
{
	char *full, *dir;
	char *inherits = NULL;
	const char *path, *i;
	char *xcursor_path;
	size_t si;
	struct xcf_nodelist current_node;

	if (!theme)
		theme = "default";

	current_node.next = visited_nodes;
	current_node.node = theme;
	current_node.nodelen = strlen(theme);
	visited_nodes = &current_node;

	xcursor_path = xcf_library_path();
	for (path = xcursor_path;
	     path;
	     path = xcf_next_path(path)) {
		dir = xcf_build_theme_dir(path, theme);
		if (!dir)
			continue;

		full = xcf_build_fullname(dir, "cursors", "");
		if (full) {
			xcf_load_all_cursors_from_dir(full, size, load_callback,
						  user_data);
			free(full);
		}

		if (!inherits) {
			full = xcf_build_fullname(dir, "", "index.theme");
			inherits = xcf_theme_inherits(full);
			free(full);
		}

		free(dir);
	}

	for (i = inherits; i; i = xcf_next_path(i)) {
		si = strlen(i);
		if (xcf_nodelist_contains(visited_nodes, i, si))
			continue;
		xcf_load_theme_protected(i, size, load_callback, user_data, visited_nodes);
	}

	free(inherits);
	free(xcursor_path);
}

/** Load all the cursor of a theme
 *
 * This function loads all the cursor images of a given theme and its
 * inherited themes. Each cursor is loaded into an struct xcf_images object
 * which is passed to the caller's load callback. If a cursor appears
 * more than once across all the inherited themes, the load callback
 * will be called multiple times, with possibly different struct xcf_images
 * object which have the same name. The user is expected to destroy the
 * struct xcf_images objects passed to the callback with
 * xcf_images_destroy().
 *
 * \param theme The name of theme that should be loaded
 * \param size The desired size of the cursor images
 * \param load_callback A callback function that will be called
 * for each cursor loaded. The first parameter is the struct xcf_images
 * object representing the loaded cursor and the second is a pointer
 * to data provided by the user.
 * \param user_data The data that should be passed to the load callback
 */
void
xcf_load_theme(const char *theme, int size,
		   void (*load_callback)(struct xcf_images *, void *),
		   void *user_data) {
	return xcf_load_theme_protected(theme, size, load_callback, user_data, NULL);
}

static const uint32_t cursor_data[] = {
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0xffffffff, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0xffffffff, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0xff000000,
	0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff,
	0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0xffffffff, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xffffffff,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000,
	0x00000000, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0xff000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0x00000000, 0xffffffff,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0x00000000,
	0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000,
	0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff,
	0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000,
	0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0xffffffff, 0x00000000, 0xffffffff, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0xffffffff, 0x00000000, 0xffffffff, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff,
	0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000,
	0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xff000000,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xff000000, 0xffffffff, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff,
	0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0xffffffff, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0xffffffff, 0xff000000,
	0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xffffffff, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0xffffffff, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff,
	0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xffffffff, 0xff000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0x00000000,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xff000000,
	0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff,
	0xffffffff, 0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0x00000000, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000,
	0xff000000, 0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xffffffff, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0xffffffff,
	0xffffffff, 0xff000000, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff,
	0xffffffff, 0x00000000, 0x00000000, 0xffffffff, 0xffffffff, 0xffffffff,
	0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0xff000000,
	0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0x00000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0xffffffff, 0xff000000, 0xffffffff, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff,
	0xffffffff, 0x00000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0xff000000, 0xffffffff, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0xff000000, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff, 0xff000000,
	0xffffffff, 0xffffffff, 0xffffffff, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff, 0xffffffff,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xff000000, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff,
	0xff000000, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff,
	0xffffffff, 0xff000000, 0xff000000, 0xffffffff, 0xffffffff, 0xffffffff,
	0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0xffffffff,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0xffffffff, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xffffffff, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0xffffffff, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xffffffff,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0xffffffff, 0xff000000, 0xff000000, 0xff000000, 0xff000000, 0xff000000,
	0xff000000, 0xff000000, 0xff000000, 0xffffffff, 0x00000000, 0x00000000,
	0x00000000, 0x00000000,
};

static const struct cursor_metadata {
	char *name;
	int width, height;
	int hotspot_x, hotspot_y;
	size_t offset;
} cursor_metadata[] = {
	{ "bottom_left_corner", 16, 16, 1, 14, 0 },
	{ "bottom_right_corner", 16, 16, 14, 14, 256 },
	{ "bottom_side", 15, 16, 7, 14, 512 },
	{ "grabbing", 16, 16, 8, 8, 752 },
	{ "left_ptr", 10, 16, 1, 1, 1008 },
	{ "left_side", 16, 15, 1, 7, 1168 },
	{ "right_side", 16, 15, 14, 7, 1408 },
	{ "top_left_corner", 16, 16, 1, 1, 1648 },
	{ "top_right_corner", 16, 16, 14, 1, 1904 },
	{ "top_side", 15, 16, 7, 1, 2160 },
	{ "xterm", 9, 16, 4, 8, 2400 },
	{ "hand1", 13, 16, 12, 0, 2544 },
	{ "watch", 16, 16, 15, 9, 2752 },

	/* https://www.freedesktop.org/wiki/Specifications/cursor-spec/ */
	{ "sw-resize", 16, 16, 1, 14, 0 },
	{ "se-resize", 16, 16, 14, 14, 256 },
	{ "s-resize", 15, 16, 7, 14, 512 },
	{ "all-scroll", 16, 16, 8, 8, 752 },
	{ "default", 10, 16, 1, 1, 1008 },
	{ "w-resize", 16, 15, 1, 7, 1168 },
	{ "e-resize", 16, 15, 14, 7, 1408 },
	{ "nw-resize", 16, 16, 1, 1, 1648 },
	{ "ne-resize", 16, 16, 14, 1, 1904 },
	{ "n-resize", 15, 16, 7, 1, 2160 },
	{ "text", 9, 16, 4, 8, 2400 },
	{ "pointer", 13, 16, 12, 0, 2544 },
	{ "wait", 16, 16, 15, 9, 2752 },
};

static void xc_destroy(WyoXCursor *cursor) {
	for (size_t i = 0; i < cursor->image_count; i++) {
		free(cursor->images[i]->buffer);
		free(cursor->images[i]);
	}

	free(cursor->images);
	free(cursor->name);
	free(cursor);
}

static WyoXCursorImage *xc_image_create(uint32_t width, uint32_t height,
		uint32_t hotspot_x, uint32_t hotspot_y, uint32_t delay, const void *buffer) {
	WyoXCursorImage *image = calloc(1, sizeof(*image));
	if (image == NULL) {
		return NULL;
	}

	image->width = width;
	image->height = height;
	image->hotspot_x = hotspot_x;
	image->hotspot_y = hotspot_y;
	image->delay = delay;

	size_t stride = width * sizeof(uint32_t);
	size_t size = stride * height;
	image->buffer = malloc(size);
	if (image->buffer == NULL) {
		goto err_image;
	}

	memcpy(image->buffer, buffer, size);

	return image;

err_image:
	free(image);
	return NULL;
}

static WyoXCursor *xc_create_from_data(
		const struct cursor_metadata *metadata, WyoXCursorTheme *theme) {
	(void)theme;
	WyoXCursor *cursor = calloc(1, sizeof(*cursor));
	if (!cursor) {
		return NULL;
	}

	cursor->image_count = 1;
	cursor->images = calloc(1, sizeof(*cursor->images));
	if (!cursor->images) {
		goto err_free_cursor;
	}

	cursor->name = strdup(metadata->name);
	cursor->total_delay = 0;

	WyoXCursorImage *image = xc_image_create(metadata->width, metadata->height,
		metadata->hotspot_x, metadata->hotspot_y, 0, cursor_data + metadata->offset);
	if (!image) {
		goto err_free_images;
	}

	cursor->images[0] = image;

	return cursor;

err_free_images:
	free(cursor->name);
	free(cursor->images);

err_free_cursor:
	free(cursor);
	return NULL;
}

static void xc_load_default_theme(WyoXCursorTheme *theme) {
	free(theme->name);
	theme->name = strdup("default");

	size_t cursor_count = sizeof(cursor_metadata) / sizeof(cursor_metadata[0]);
	theme->cursor_count = 0;
	theme->cursors = malloc(cursor_count * sizeof(*theme->cursors));
	if (theme->cursors == NULL) {
		return;
	}

	for (uint32_t i = 0; i < cursor_count; ++i) {
		theme->cursors[i] = xc_create_from_data(&cursor_metadata[i], theme);
		if (theme->cursors[i] == NULL) {
			break;
		}
		++theme->cursor_count;
	}
}

static WyoXCursor *xc_create_from_images(
		struct xcf_images *images, WyoXCursorTheme *theme) {
	(void)theme;
	WyoXCursor *cursor = calloc(1, sizeof(*cursor));
	if (!cursor) {
		return NULL;
	}

	cursor->images = calloc(images->nimage, sizeof(cursor->images[0]));
	if (!cursor->images) {
		free(cursor);
		return NULL;
	}

	cursor->name = strdup(images->name);
	cursor->total_delay = 0;

	for (int i = 0; i < images->nimage; i++) {
		const struct xcf_image *data = images->images[i];
		WyoXCursorImage *image = xc_image_create(data->width, data->height,
			data->xhot, data->yhot, data->delay, data->pixels);
		if (image == NULL) {
			break;
		}

		cursor->total_delay += image->delay;
		cursor->images[i] = image;
		cursor->image_count++;
	}

	if (cursor->image_count == 0) {
		free(cursor->name);
		free(cursor->images);
		free(cursor);
		return NULL;
	}

	return cursor;
}

static WyoXCursor *xc_theme_get_cursor(WyoXCursorTheme *theme,
	const char *name);

static void xc_load_callback(struct xcf_images *images, void *data) {
	WyoXCursorTheme *theme = data;

	if (xc_theme_get_cursor(theme, images->name)) {
		xcf_images_destroy(images);
		return;
	}

	WyoXCursor *cursor = xc_create_from_images(images, theme);
	if (cursor) {
		theme->cursor_count++;
		WyoXCursor **cursors = realloc(theme->cursors,
			theme->cursor_count * sizeof(theme->cursors[0]));
		if (cursors == NULL) {
			theme->cursor_count--;
			xc_destroy(cursor);
		} else {
			theme->cursors = cursors;
			theme->cursors[theme->cursor_count - 1] = cursor;
		}
	}

	xcf_images_destroy(images);
}

WyoXCursorTheme *wyo_xcursor_theme_load(const char *name, int size) {
	WyoXCursorTheme *theme = calloc(1, sizeof(*theme));
	if (!theme) {
		return NULL;
	}

	if (!name) {
		name = "default";
	}

	theme->name = strdup(name);
	if (!theme->name) {
		goto out_error_name;
	}
	theme->size = size;
	theme->cursor_count = 0;
	theme->cursors = NULL;

	xcf_load_theme(name, size, xc_load_callback, theme);

	if (theme->cursor_count == 0) {
		xc_load_default_theme(theme);
	}

	fprintf(stderr, "Loaded cursor theme '%s' at size %d (%d available cursors)\n",
			theme->name, size, theme->cursor_count);

	return theme;

out_error_name:
	free(theme);
	return NULL;
}

void wyo_xcursor_theme_destroy(WyoXCursorTheme *theme) {
	for (unsigned int i = 0; i < theme->cursor_count; i++) {
		xc_destroy(theme->cursors[i]);
	}

	free(theme->name);
	free(theme->cursors);
	free(theme);
}

static WyoXCursor *xc_theme_get_cursor(WyoXCursorTheme *theme,
		const char *name) {
	for (unsigned int i = 0; i < theme->cursor_count; i++) {
		if (strcmp(name, theme->cursors[i]->name) == 0) {
			return theme->cursors[i];
		}
	}

	return NULL;
}

WyoXCursor *wyo_xcursor_theme_get_cursor(WyoXCursorTheme *theme,
		const char *name) {
	WyoXCursor *xcursor = xc_theme_get_cursor(theme, name);
	if (xcursor) {
		return xcursor;
	}

	// Try the legacy name as a fallback
	const char *fallback;
	if (strcmp(name, "default") == 0) {
		fallback = "left_ptr";
	} else if (strcmp(name, "text") == 0) {
		fallback = "xterm";
	} else if (strcmp(name, "pointer") == 0) {
		fallback = "hand1";
	} else if (strcmp(name, "wait") == 0) {
		fallback = "watch";
	} else if (strcmp(name, "all-scroll") == 0) {
		fallback = "grabbing";
	} else if (strcmp(name, "sw-resize") == 0) {
		fallback = "bottom_left_corner";
	} else if (strcmp(name, "se-resize") == 0) {
		fallback = "bottom_right_corner";
	} else if (strcmp(name, "s-resize") == 0) {
		fallback = "bottom_side";
	} else if (strcmp(name, "w-resize") == 0) {
		fallback = "left_side";
	} else if (strcmp(name, "e-resize") == 0) {
		fallback = "right_side";
	} else if (strcmp(name, "nw-resize") == 0) {
		fallback = "top_left_corner";
	} else if (strcmp(name, "ne-resize") == 0) {
		fallback = "top_right_corner";
	} else if (strcmp(name, "n-resize") == 0) {
		fallback = "top_side";
	} else {
		return NULL;
	}
	return xc_theme_get_cursor(theme, fallback);
}

WyoXCursorManager *wyo_xcursor_manager_create(const char *name,
		uint32_t size) {
	WyoXCursorManager *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		return NULL;
	}
	if (name != NULL) {
		manager->name = strdup(name);
	}
	manager->size = size;
	wl_list_init(&manager->scaled_themes);
	return manager;
}

void wyo_xcursor_manager_destroy(WyoXCursorManager *manager) {
	if (manager == NULL) {
		return;
	}
	free(manager->cached_name);
	if (manager->cached_buffer) {
		wyo_buffer_drop(manager->cached_buffer);
	}
	WyoXCursorManagerTheme *theme, *tmp;
	wl_list_for_each_safe(theme, tmp, &manager->scaled_themes, link) {
		wl_list_remove(&theme->link);
		wyo_xcursor_theme_destroy(theme->theme);
		free(theme);
	}
	free(manager->name);
	free(manager);
}

bool wyo_xcursor_manager_load(WyoXCursorManager *manager,
		float scale) {
	WyoXCursorManagerTheme *theme;
	wl_list_for_each(theme, &manager->scaled_themes, link) {
		if (theme->scale == scale) {
			return true;
		}
	}

	theme = calloc(1, sizeof(*theme));
	if (theme == NULL) {
		return false;
	}
	theme->scale = scale;
	theme->theme = wyo_xcursor_theme_load(manager->name, manager->size * scale);
	if (theme->theme == NULL) {
		free(theme);
		return false;
	}
	wl_list_insert(&manager->scaled_themes, &theme->link);
	return true;
}

WyoXCursor *wyo_xcursor_manager_get_xcursor(
		WyoXCursorManager *manager, const char *name, float scale) {
	WyoXCursorManagerTheme *theme;
	wl_list_for_each(theme, &manager->scaled_themes, link) {
		if (theme->scale == scale) {
			return wyo_xcursor_theme_get_cursor(theme->theme, name);
		}
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* Cursor images                                                       */
/* ------------------------------------------------------------------ */

/* Upload a cursor image's pixels into a wlr_buffer for the cursor. */
struct wlr_buffer *input_cursor_image_to_buffer(Server *server, WyoXCursorImage *image) {
    if (!server || !server->renderer || !image) return NULL;
    const struct wlr_drm_format_set *formats = wyo_renderer_get_texture_formats(server->renderer, WLR_BUFFER_CAP_DATA_PTR);
    if (!formats) return NULL;
    const struct wlr_drm_format *fmt = wyo_drm_format_set_get(formats, DRM_FORMAT_ARGB8888);
    if (!fmt) fmt = wyo_drm_format_set_get(formats, DRM_FORMAT_XRGB8888);
    if (!fmt) return NULL;
    /* Cursor images must be CPU-writable, so they come from the shm
     * allocator. The server allocator is GBM on DRM/headless, and GBM
     * buffers intentionally have no data-pointer access
     * (begin_data_ptr_access always fails on them), which silently
     * broke every themed cursor. */
    static struct wlr_allocator *cursor_shm_allocator;
    if (cursor_shm_allocator == NULL) {
        cursor_shm_allocator = wyo_shm_allocator_create();
        if (cursor_shm_allocator == NULL) return NULL;
    }
    struct wlr_buffer *buf = wyo_allocator_create_buffer(cursor_shm_allocator, image->width, image->height, fmt);
    if (!buf) return NULL;
    void *data = NULL;
    uint32_t out_fmt = 0;
    size_t stride = 0;
    if (!wyo_buffer_begin_data_ptr_access(buf, WLR_BUFFER_DATA_PTR_ACCESS_WRITE, &data, &out_fmt, &stride)) {
        wyo_buffer_drop(buf);
        return NULL;
    }
    uint8_t *dst = (uint8_t *)data;
    const struct wlr_pixel_format_info *info = drm_get_pixel_format_info(out_fmt);
    if (!info) {
        wyo_buffer_end_data_ptr_access(buf);
        wyo_buffer_drop(buf);
        return NULL;
    }
    for (uint32_t y = 0; y < image->height; y++) {
        uint8_t *row_dst = dst + (size_t)y * stride;
        const uint8_t *row_src = image->buffer + (size_t)y * image->width * 4;
        if (out_fmt == DRM_FORMAT_ARGB8888) {
            memcpy(row_dst, row_src, (size_t)image->width * 4);
        } else {
            /* XRGB8888: force alpha byte opaque per pixel (xbgr layout
             * in memory is B,G,R,x; copy RGB, set x=255). */
            for (uint32_t x = 0; x < image->width; x++) {
                row_dst[x * 4 + 0] = row_src[x * 4 + 0];
                row_dst[x * 4 + 1] = row_src[x * 4 + 1];
                row_dst[x * 4 + 2] = row_src[x * 4 + 2];
                row_dst[x * 4 + 3] = 0xff;
            }
        }
    }
    wyo_buffer_end_data_ptr_access(buf);
    return buf;
}

/* Set the cursor image by name, using the theme scaled for the output
 * under the cursor. Replaces wyo_cursor_set_xcursor. */
void input_set_cursor(Server *server, const char *name) {
    if (!server || !server->cursor || !server->xcursor_manager || !name) return;

    float scale = 1.0f;
    if (server->output_layout) {
        struct wyo_output *out = wyo_output_layout_output_at(server->output_layout,
            server->cursor->x, server->cursor->y);
        if (out && out->scale > 0.0f) scale = out->scale;
    }

    WyoXCursor *xcursor = wyo_xcursor_manager_get_xcursor(server->xcursor_manager, name, scale);
    if (!xcursor && scale != 1.0f) {
        scale = 1.0f;
        xcursor = wyo_xcursor_manager_get_xcursor(server->xcursor_manager, name, scale);
    }
    if (!xcursor || xcursor->image_count == 0 || !xcursor->images[0]) return;

    WyoXCursorImage *image = xcursor->images[0];
    WyoXCursorManager *manager = server->xcursor_manager;
    int32_t hotspot_x = (int32_t)(image->hotspot_x / scale);
    int32_t hotspot_y = (int32_t)(image->hotspot_y / scale);

    /*
     * The same cursor is requested on every enter/leave and focus change.
     * Reuse the last buffer instead of allocating a texture every time.
     */
    if (manager->cached_buffer && manager->cached_scale == scale &&
        manager->cached_name && strcmp(manager->cached_name, name) == 0) {
        wyo_cursor_set_buffer(server->cursor, manager->cached_buffer,
            manager->cached_hotspot_x, manager->cached_hotspot_y, scale);
        return;
    }

    struct wlr_buffer *buf = input_cursor_image_to_buffer(server, image);
    if (!buf) return;

    free(manager->cached_name);
    manager->cached_name = strdup(name);
    manager->cached_scale = scale;
    if (manager->cached_buffer) {
        wyo_buffer_drop(manager->cached_buffer);
    }
    manager->cached_buffer = buf; /* the cache keeps this reference */
    manager->cached_hotspot_x = hotspot_x;
    manager->cached_hotspot_y = hotspot_y;

    wyo_cursor_set_buffer(server->cursor, buf, hotspot_x, hotspot_y, scale);
}


/*
 * Relative pointer protocol (input.c)
 *
 * Ported in-tree from wlroots 0.20.2 (MIT licensed, see wlroots/LICENSE
 * and the upstream copyright notices in the protocol files).
 */
#define RELATIVE_POINTER_MANAGER_VERSION 1

static const struct zwp_relative_pointer_manager_v1_interface rp_manager_impl;
static const struct zwp_relative_pointer_v1_interface rp_pointer_impl;

static WyoRelativePointer *wyo_relative_pointer_from_resource(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &zwp_relative_pointer_v1_interface,
		&rp_pointer_impl));
	return wl_resource_get_user_data(resource);
}

static WyoRelativePointerManager *rp_manager_from_resource(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &zwp_relative_pointer_manager_v1_interface,
		&rp_manager_impl));
	return wl_resource_get_user_data(resource);
}

static void rp_destroy(WyoRelativePointer *relative_pointer) {
	wl_signal_emit_mutable(&relative_pointer->events.destroy, relative_pointer);

	assert(wl_list_empty(&relative_pointer->events.destroy.listener_list));

	wl_list_remove(&relative_pointer->link);
	wl_list_remove(&relative_pointer->seat_destroy.link);
	wl_list_remove(&relative_pointer->pointer_destroy.link);

	wl_resource_set_user_data(relative_pointer->resource, NULL);
	free(relative_pointer);
}

static void rp_handle_resource_destroy(struct wl_resource *resource) {
	WyoRelativePointer *relative_pointer =
		wyo_relative_pointer_from_resource(resource);
	if (relative_pointer == NULL) {
		return;
	}
	rp_destroy(relative_pointer);
}

static void rp_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void rp_handle_seat_destroy(struct wl_listener *listener,
		void *data) {
	WyoRelativePointer *relative_pointer =
		wl_container_of(listener, relative_pointer, seat_destroy);

	rp_destroy(relative_pointer);
}

static void rp_handle_pointer_destroy(struct wl_listener *listener,
		void *data) {
	WyoRelativePointer *relative_pointer =
		wl_container_of(listener, relative_pointer, pointer_destroy);

	rp_destroy(relative_pointer);
}

static void rp_manager_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void rp_manager_handle_get_relative_pointer(struct wl_client *client,
		struct wl_resource *resource, uint32_t id, struct wl_resource *pointer) {
	WyoRelativePointerManager *manager =
		rp_manager_from_resource(resource);
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_pointer_resource(pointer);

	struct wl_resource *relative_pointer_resource = wl_resource_create(client,
		&zwp_relative_pointer_v1_interface, wl_resource_get_version(resource), id);
	if (relative_pointer_resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(relative_pointer_resource, &rp_pointer_impl,
		NULL, rp_handle_resource_destroy);

	if (seat_client == NULL) {
		// Leave the resource inert
		return;
	}

	WyoRelativePointer *relative_pointer = calloc(1, sizeof(*relative_pointer));
	if (relative_pointer == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	relative_pointer->resource = relative_pointer_resource;
	relative_pointer->pointer_resource = pointer;

	relative_pointer->seat = seat_client->seat;
	wl_signal_add(&relative_pointer->seat->events.destroy,
		&relative_pointer->seat_destroy);
	relative_pointer->seat_destroy.notify = rp_handle_seat_destroy;

	wl_signal_init(&relative_pointer->events.destroy);

	wl_resource_set_user_data(relative_pointer_resource, relative_pointer);

	wl_list_insert(&manager->relative_pointers, &relative_pointer->link);

	wl_resource_add_destroy_listener(relative_pointer->pointer_resource,
			&relative_pointer->pointer_destroy);
	relative_pointer->pointer_destroy.notify = rp_handle_pointer_destroy;

	wl_signal_emit_mutable(&manager->events.new_relative_pointer,
		relative_pointer);
}

static void rp_bind(struct wl_client *wl_client, void *data,
		uint32_t version, uint32_t id) {
	WyoRelativePointerManager *manager = data;

	struct wl_resource *manager_resource = wl_resource_create(wl_client,
		&zwp_relative_pointer_manager_v1_interface, version, id);
	if (manager_resource == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}

	wl_resource_set_implementation(manager_resource, &rp_manager_impl,
		manager, NULL);
}

static void rp_handle_display_destroy(struct wl_listener *listener, void *data) {
	WyoRelativePointerManager *manager =
		wl_container_of(listener, manager, display_destroy_listener);
	wl_signal_emit_mutable(&manager->events.destroy, manager);

	assert(wl_list_empty(&manager->events.destroy.listener_list));
	assert(wl_list_empty(&manager->events.new_relative_pointer.listener_list));

	wl_list_remove(&manager->display_destroy_listener.link);
	wl_global_destroy(manager->global);
	free(manager);
}

static const struct zwp_relative_pointer_manager_v1_interface rp_manager_impl = {
	.destroy = rp_manager_handle_destroy,
	.get_relative_pointer = rp_manager_handle_get_relative_pointer,
};

static const struct zwp_relative_pointer_v1_interface rp_pointer_impl = {
	.destroy = rp_handle_destroy,
};

WyoRelativePointerManager *wyo_relative_pointer_manager_create(struct wl_display *display) {
	WyoRelativePointerManager *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		return NULL;
	}

	wl_list_init(&manager->relative_pointers);

	manager->global = wl_global_create(display,
		&zwp_relative_pointer_manager_v1_interface, RELATIVE_POINTER_MANAGER_VERSION,
		manager, rp_bind);
	if (manager->global == NULL) {
		free(manager);
		return NULL;
	}

	wl_signal_init(&manager->events.destroy);
	wl_signal_init(&manager->events.new_relative_pointer);

	manager->display_destroy_listener.notify = rp_handle_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy_listener);

	return manager;
}

void wyo_relative_pointer_send_motion(
		WyoRelativePointerManager *manager, struct wyo_seat *seat,
		uint64_t time_usec, double dx, double dy,
		double dx_unaccel, double dy_unaccel) {
	struct wyo_seat_client *focused = seat->pointer_state.focused_client;
	if (focused == NULL) {
		return;
	}

	WyoRelativePointer *pointer;
	wl_list_for_each(pointer, &manager->relative_pointers, link) {
		struct wyo_seat_client *seat_client =
			wyo_seat_client_from_pointer_resource(pointer->pointer_resource);
		if (!pointer->seat || seat != pointer->seat || focused != seat_client) {
			continue;
		}

		zwp_relative_pointer_v1_send_relative_motion(pointer->resource,
			(uint32_t)(time_usec >> 32), (uint32_t)time_usec,
			wl_fixed_from_double(dx), wl_fixed_from_double(dy),
			wl_fixed_from_double(dx_unaccel), wl_fixed_from_double(dy_unaccel));
	}
}

#pragma GCC diagnostic pop

/*
 * Pointer constraints, ported in-tree from wlroots 0.20.2 (MIT).
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

static const struct zwp_locked_pointer_v1_interface locked_pointer_impl;
static const struct zwp_confined_pointer_v1_interface confined_pointer_impl;
static const struct zwp_pointer_constraints_v1_interface pointer_constraints_impl;
static void pointer_constraint_destroy(struct wyo_pointer_constraint_v1 *constraint);

static struct wyo_pointer_constraint_v1 *pointer_constraint_from_resource(
		struct wl_resource *resource) {
	assert(
		wl_resource_instance_of(
			resource, &zwp_confined_pointer_v1_interface,
				&confined_pointer_impl) ||
		wl_resource_instance_of(
			resource, &zwp_locked_pointer_v1_interface,
				&locked_pointer_impl));
	return wl_resource_get_user_data(resource);
}

static struct wyo_pointer_constraints_v1 *pointer_constraints_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &zwp_pointer_constraints_v1_interface,
		&pointer_constraints_impl));
	return wl_resource_get_user_data(resource);
}

static void resource_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void pointer_constraint_destroy(struct wyo_pointer_constraint_v1 *constraint) {
	if (constraint == NULL || constraint->destroying) {
		return;
	}

	// Calling wyo_pointer_constraint_v1_send_deactivated() for a oneshot constraint
	// that is being destroyed results in another pointer_constraint_destroy() call.
	// Avoid finalizing the state twice by setting a flag.
	constraint->destroying = true;

	fprintf(stderr, "destroying constraint %p", constraint);

	wl_signal_emit_mutable(&constraint->events.destroy, constraint);

	assert(wl_list_empty(&constraint->events.set_region.listener_list));
	assert(wl_list_empty(&constraint->events.destroy.listener_list));

	wl_resource_set_user_data(constraint->resource, NULL);
	wyo_surface_synced_finish(&constraint->synced);
	wl_list_remove(&constraint->link);
	wl_list_remove(&constraint->surface_destroy.link);
	wl_list_remove(&constraint->seat_destroy.link);
	pixman_region32_fini(&constraint->region);
	free(constraint);
}

static void pointer_constraint_destroy_resource(struct wl_resource *resource) {
	struct wyo_pointer_constraint_v1 *constraint =
		pointer_constraint_from_resource(resource);

	pointer_constraint_destroy(constraint);
}

static void pointer_constraint_handle_set_region(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *region_resource) {
	struct wyo_pointer_constraint_v1 *constraint =
		pointer_constraint_from_resource(resource);
	if (constraint == NULL) {
		return;
	}

	pixman_region32_clear(&constraint->pending.region);
	if (region_resource) {
		const pixman_region32_t *region = wyo_region_from_resource(region_resource);
		pixman_region32_copy(&constraint->pending.region, region);
	}

	constraint->pending.committed |= WYO_POINTER_CONSTRAINT_V1_STATE_REGION;
}

static void pointer_constraint_set_cursor_position_hint(struct wl_client *client,
		struct wl_resource *resource, wl_fixed_t x, wl_fixed_t y) {
	struct wyo_pointer_constraint_v1 *constraint =
		pointer_constraint_from_resource(resource);
	if (constraint == NULL) {
		return;
	}

	constraint->pending.cursor_hint.enabled = true;
	constraint->pending.cursor_hint.x = wl_fixed_to_double(x);
	constraint->pending.cursor_hint.y = wl_fixed_to_double(y);
	constraint->pending.committed |= WYO_POINTER_CONSTRAINT_V1_STATE_CURSOR_HINT;
}

// Returns true if the region has changed
static bool update_region(struct wyo_pointer_constraint_v1 *constraint) {
	pixman_region32_t region;
	pixman_region32_init(&region);

	if (!pixman_region32_empty(&constraint->current.region)) {
		pixman_region32_intersect(&region,
			&constraint->surface->input_region, &constraint->current.region);
	} else {
		pixman_region32_copy(&region, &constraint->surface->input_region);
	}

	if (pixman_region32_equal(&region, &constraint->region)) {
		pixman_region32_fini(&region);
		return false;
	}

	pixman_region32_fini(&constraint->region);
	constraint->region = region;

	return true;
}

static void handle_surface_destroy(struct wl_listener *listener, void *data) {
	struct wyo_pointer_constraint_v1 *constraint =
		wl_container_of(listener, constraint, surface_destroy);

	pointer_constraint_destroy(constraint);
}

static void handle_seat_destroy(struct wl_listener *listener, void *data) {
	struct wyo_pointer_constraint_v1 *constraint =
		wl_container_of(listener, constraint, seat_destroy);

	pointer_constraint_destroy(constraint);
}

static const struct zwp_confined_pointer_v1_interface confined_pointer_impl = {
	.destroy = resource_destroy,
	.set_region = pointer_constraint_handle_set_region,
};

static const struct zwp_locked_pointer_v1_interface locked_pointer_impl = {
	.destroy = resource_destroy,
	.set_region = pointer_constraint_handle_set_region,
	.set_cursor_position_hint = pointer_constraint_set_cursor_position_hint,
};

static void surface_synced_init_state(void *_state) {
	struct wyo_pointer_constraint_v1_state *state = _state;
	pixman_region32_init(&state->region);
}

static void surface_synced_finish_state(void *_state) {
	struct wyo_pointer_constraint_v1_state *state = _state;
	pixman_region32_fini(&state->region);
}

static void surface_synced_move_state(void *_dst, void *_src) {
	struct wyo_pointer_constraint_v1_state *dst = _dst, *src = _src;

	if (src->committed & WYO_POINTER_CONSTRAINT_V1_STATE_REGION) {
		pixman_region32_copy(&dst->region, &src->region);
	}
	if (src->committed & WYO_POINTER_CONSTRAINT_V1_STATE_CURSOR_HINT) {
		dst->cursor_hint = src->cursor_hint;
	}

	dst->committed = src->committed;
	src->committed = 0;
}

static void surface_synced_commit(struct wyo_surface_synced *synced) {
	struct wyo_pointer_constraint_v1 *constraint = wl_container_of(synced, constraint, synced);

	if (update_region(constraint)) {
		wl_signal_emit_mutable(&constraint->events.set_region, NULL);
	}
}

static const struct wyo_surface_synced_impl surface_synced_impl = {
	.state_size = sizeof(struct wyo_pointer_constraint_v1_state),
	.init_state = surface_synced_init_state,
	.finish_state = surface_synced_finish_state,
	.move_state = surface_synced_move_state,
	.commit = surface_synced_commit,
};

static void pointer_constraint_create(struct wl_client *client,
		struct wl_resource *pointer_constraints_resource, uint32_t id,
		struct wl_resource *surface_resource,
		struct wl_resource *pointer_resource,
		struct wl_resource *region_resource,
		enum zwp_pointer_constraints_v1_lifetime lifetime,
		enum wyo_pointer_constraint_v1_type type) {
	struct wyo_pointer_constraints_v1 *pointer_constraints =
		pointer_constraints_from_resource(pointer_constraints_resource);

	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_pointer_resource(pointer_resource);

	uint32_t version = wl_resource_get_version(pointer_constraints_resource);

	bool locked_pointer = type == WYO_POINTER_CONSTRAINT_V1_LOCKED;

	struct wl_resource *resource = locked_pointer ?
		wl_resource_create(client, &zwp_locked_pointer_v1_interface, version, id) :
		wl_resource_create(client, &zwp_confined_pointer_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	void *impl = locked_pointer ?
		(void *)&locked_pointer_impl : (void *)&confined_pointer_impl;
	wl_resource_set_implementation(resource, impl, NULL,
		pointer_constraint_destroy_resource);

	if (seat_client == NULL) {
		// Leave the resource inert
		return;
	}

	struct wyo_seat *seat = seat_client->seat;

	if (wyo_pointer_constraints_v1_constraint_for_surface(pointer_constraints,
			surface, seat)) {
		wl_resource_destroy(resource);
		wl_resource_post_error(pointer_constraints_resource,
			ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED,
			"a pointer constraint with a wl_pointer of the same wl_seat"
			" is already on this surface");
		return;
	}

	struct wyo_pointer_constraint_v1 *constraint = calloc(1, sizeof(*constraint));
	if (constraint == NULL) {
		wl_resource_destroy(resource);
		wl_client_post_no_memory(client);
		return;
	}

	if (!wyo_surface_synced_init(&constraint->synced, surface,
			&surface_synced_impl, &constraint->pending, &constraint->current)) {
		free(constraint);
		wl_resource_destroy(resource);
		wl_client_post_no_memory(client);
		return;
	}

	constraint->resource = resource;
	constraint->surface = surface;
	constraint->seat = seat;
	constraint->lifetime = lifetime;
	constraint->type = type;
	constraint->pointer_constraints = pointer_constraints;

	wl_signal_init(&constraint->events.set_region);
	wl_signal_init(&constraint->events.destroy);

	pixman_region32_init(&constraint->region);

	if (region_resource) {
		pixman_region32_copy(&constraint->current.region,
			wyo_region_from_resource(region_resource));
		update_region(constraint);
	}

	constraint->surface_destroy.notify = handle_surface_destroy;
	wl_signal_add(&surface->events.destroy, &constraint->surface_destroy);

	constraint->seat_destroy.notify = handle_seat_destroy;
	wl_signal_add(&seat->events.destroy, &constraint->seat_destroy);

	wl_resource_set_user_data(resource, constraint);

	fprintf(stderr, "new %s_pointer %p (res %p)",
		locked_pointer ? "locked" : "confined",
		constraint, constraint->resource);

	wl_list_insert(&pointer_constraints->constraints, &constraint->link);

	wl_signal_emit_mutable(&pointer_constraints->events.new_constraint,
		constraint);
}

static void pointer_constraints_lock_pointer(struct wl_client *client,
		struct wl_resource *cons_resource, uint32_t id,
		struct wl_resource *surface, struct wl_resource *pointer,
		struct wl_resource *region, enum zwp_pointer_constraints_v1_lifetime lifetime) {
	pointer_constraint_create(client, cons_resource, id, surface, pointer,
		region, lifetime, WYO_POINTER_CONSTRAINT_V1_LOCKED);
}

static void pointer_constraints_confine_pointer(struct wl_client *client,
		struct wl_resource *cons_resource, uint32_t id,
		struct wl_resource *surface, struct wl_resource *pointer,
		struct wl_resource *region,
		enum zwp_pointer_constraints_v1_lifetime lifetime) {
	pointer_constraint_create(client, cons_resource, id, surface, pointer,
		region, lifetime, WYO_POINTER_CONSTRAINT_V1_CONFINED);
}

static const struct zwp_pointer_constraints_v1_interface
		pointer_constraints_impl = {
	.destroy = resource_destroy,
	.lock_pointer = pointer_constraints_lock_pointer,
	.confine_pointer = pointer_constraints_confine_pointer,
};

static void pointer_constraints_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wyo_pointer_constraints_v1 *pointer_constraints = data;

	struct wl_resource *resource = wl_resource_create(client,
		&zwp_pointer_constraints_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(resource, &pointer_constraints_impl,
		pointer_constraints, NULL);
}

static void input_handle_display_destroy(struct wl_listener *listener, void *data) {
	struct wyo_pointer_constraints_v1 *pointer_constraints =
		wl_container_of(listener, pointer_constraints, display_destroy);
	wl_signal_emit_mutable(&pointer_constraints->events.destroy, NULL);

	assert(wl_list_empty(&pointer_constraints->events.destroy.listener_list));
	assert(wl_list_empty(&pointer_constraints->events.new_constraint.listener_list));

	wl_list_remove(&pointer_constraints->display_destroy.link);
	wl_global_destroy(pointer_constraints->global);
	free(pointer_constraints);
}

struct wyo_pointer_constraints_v1 *wyo_pointer_constraints_v1_create(
		struct wl_display *display) {
	struct wyo_pointer_constraints_v1 *pointer_constraints =
		calloc(1, sizeof(*pointer_constraints));
	if (!pointer_constraints) {
		return NULL;
	}

	struct wl_global *wl_global = wl_global_create(display,
		&zwp_pointer_constraints_v1_interface, 1, pointer_constraints,
		pointer_constraints_bind);
	if (!wl_global) {
		free(pointer_constraints);
		return NULL;
	}
	pointer_constraints->global = wl_global;

	wl_list_init(&pointer_constraints->constraints);

	wl_signal_init(&pointer_constraints->events.destroy);
	wl_signal_init(&pointer_constraints->events.new_constraint);

	pointer_constraints->display_destroy.notify = input_handle_display_destroy;
	wl_display_add_destroy_listener(display,
		&pointer_constraints->display_destroy);

	return pointer_constraints;
}

struct wyo_pointer_constraint_v1 *
		wyo_pointer_constraints_v1_constraint_for_surface(
		struct wyo_pointer_constraints_v1 *pointer_constraints,
		struct wyo_surface *surface, struct wyo_seat *seat) {
	struct wyo_pointer_constraint_v1 *constraint;
	wl_list_for_each(constraint, &pointer_constraints->constraints, link) {
		if (constraint->surface == surface && constraint->seat == seat) {
			return constraint;
		}
	}

	return NULL;
}

void wyo_pointer_constraint_v1_send_activated(
		struct wyo_pointer_constraint_v1 *constraint) {
	fprintf(stderr, "constrained %p", constraint);
	if (constraint->type == WYO_POINTER_CONSTRAINT_V1_LOCKED) {
		zwp_locked_pointer_v1_send_locked(constraint->resource);
	} else {
		zwp_confined_pointer_v1_send_confined(constraint->resource);
	}
}

void wyo_pointer_constraint_v1_send_deactivated(
		struct wyo_pointer_constraint_v1 *constraint) {
	fprintf(stderr, "unconstrained %p", constraint);
	if (constraint->type == WYO_POINTER_CONSTRAINT_V1_LOCKED) {
		zwp_locked_pointer_v1_send_unlocked(constraint->resource);
	} else {
		zwp_confined_pointer_v1_send_unconfined(constraint->resource);
	}

	if (constraint->lifetime ==
			ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT) {
		pointer_constraint_destroy(constraint);
	}
}

#pragma GCC diagnostic pop

/*
 * Pointer gestures, ported in-tree from wlroots 0.20.2 (MIT).
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define POINTER_GESTURES_VERSION 3

static void resource_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void resource_remove_from_list(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
}

static const struct zwp_pointer_gestures_v1_interface gestures_impl;
static const struct zwp_pointer_gesture_swipe_v1_interface swipe_impl;
static const struct zwp_pointer_gesture_pinch_v1_interface pinch_impl;
static const struct zwp_pointer_gesture_hold_v1_interface hold_impl;

static struct wyo_pointer_gestures_v1 *pointer_gestures_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
				&zwp_pointer_gestures_v1_interface, &gestures_impl));
	return wl_resource_get_user_data(resource);
}

static struct wyo_seat *seat_from_pointer_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
				&zwp_pointer_gesture_swipe_v1_interface, &swipe_impl) ||
			wl_resource_instance_of(resource,
				&zwp_pointer_gesture_pinch_v1_interface, &pinch_impl) ||
			wl_resource_instance_of(resource,
				&zwp_pointer_gesture_hold_v1_interface, &hold_impl));
	return wl_resource_get_user_data(resource);
}

void wyo_pointer_gestures_v1_send_swipe_begin(
		struct wyo_pointer_gestures_v1 *gestures,
		struct wyo_seat *seat,
		uint32_t time_msec,
		uint32_t fingers) {
	struct wyo_surface *focus = seat->pointer_state.focused_surface;
	struct wyo_seat_client *focus_seat_client =
		seat->pointer_state.focused_client;
	if (focus == NULL || focus_seat_client == NULL) {
		return;
	}

	struct wl_client *focus_client = focus_seat_client->client;
	uint32_t serial = wyo_seat_client_next_serial(focus_seat_client);

	struct wl_resource *gesture;
	wl_resource_for_each(gesture, &gestures->swipes) {
		struct wyo_seat *gesture_seat = seat_from_pointer_resource(gesture);
		struct wl_client *gesture_client = wl_resource_get_client(gesture);
		if (gesture_seat != seat || gesture_client != focus_client) {
			continue;
		}
		zwp_pointer_gesture_swipe_v1_send_begin(gesture, serial,
				time_msec, focus->resource, fingers);
	}
}

void wyo_pointer_gestures_v1_send_swipe_update(
		struct wyo_pointer_gestures_v1 *gestures,
		struct wyo_seat *seat,
		uint32_t time_msec,
		double dx,
		double dy) {
	struct wyo_surface *focus = seat->pointer_state.focused_surface;
	struct wyo_seat_client *focus_seat_client =
		seat->pointer_state.focused_client;
	if (focus == NULL || focus_seat_client == NULL) {
		return;
	}

	struct wl_client *focus_client = focus_seat_client->client;

	struct wl_resource *gesture;
	wl_resource_for_each(gesture, &gestures->swipes) {
		struct wyo_seat *gesture_seat = seat_from_pointer_resource(gesture);
		struct wl_client *gesture_client = wl_resource_get_client(gesture);
		if (gesture_seat != seat || gesture_client != focus_client) {
			continue;
		}
		zwp_pointer_gesture_swipe_v1_send_update(gesture, time_msec,
				wl_fixed_from_double(dx), wl_fixed_from_double(dy));
	}
}

void wyo_pointer_gestures_v1_send_swipe_end(
		struct wyo_pointer_gestures_v1 *gestures,
		struct wyo_seat *seat,
		uint32_t time_msec,
		bool cancelled) {
	struct wyo_surface *focus = seat->pointer_state.focused_surface;
	struct wyo_seat_client *focus_seat_client =
		seat->pointer_state.focused_client;
	if (focus == NULL || focus_seat_client == NULL) {
		return;
	}

	struct wl_client *focus_client = focus_seat_client->client;
	uint32_t serial = wyo_seat_client_next_serial(focus_seat_client);

	struct wl_resource *gesture;
	wl_resource_for_each(gesture, &gestures->swipes) {
		struct wyo_seat *gesture_seat = seat_from_pointer_resource(gesture);
		struct wl_client *gesture_client = wl_resource_get_client(gesture);
		if (gesture_seat != seat || gesture_client != focus_client) {
			continue;
		}
		zwp_pointer_gesture_swipe_v1_send_end(gesture, serial,
				time_msec, cancelled);
	}
}

static const struct zwp_pointer_gesture_swipe_v1_interface swipe_impl = {
	.destroy = resource_handle_destroy,
};

static void get_swipe_gesture(struct wl_client *client,
		struct wl_resource *gestures_resource,
		uint32_t id,
		struct wl_resource *pointer_resource) {
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_pointer_resource(pointer_resource);
	struct wyo_seat *seat = NULL;

	if (seat_client != NULL) {
		seat = seat_client->seat;
	}
	// Otherwise, the resource will be inert
	// (NULL seat, so all seat comparisons will fail)

	struct wyo_pointer_gestures_v1 *gestures =
		pointer_gestures_from_resource(gestures_resource);

	struct wl_resource *gesture = wl_resource_create(client,
		&zwp_pointer_gesture_swipe_v1_interface,
		wl_resource_get_version(gestures_resource),
		id);
	if (gesture == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(gesture, &swipe_impl, seat,
			resource_remove_from_list);
	wl_list_insert(&gestures->swipes, wl_resource_get_link(gesture));
}

void wyo_pointer_gestures_v1_send_pinch_begin(
		struct wyo_pointer_gestures_v1 *gestures,
		struct wyo_seat *seat,
		uint32_t time_msec,
		uint32_t fingers) {
	struct wyo_surface *focus = seat->pointer_state.focused_surface;
	struct wyo_seat_client *focus_seat_client =
		seat->pointer_state.focused_client;
	if (focus == NULL || focus_seat_client == NULL) {
		return;
	}

	struct wl_client *focus_client = focus_seat_client->client;
	uint32_t serial = wyo_seat_client_next_serial(focus_seat_client);

	struct wl_resource *gesture;
	wl_resource_for_each(gesture, &gestures->pinches) {
		struct wyo_seat *gesture_seat = seat_from_pointer_resource(gesture);
		struct wl_client *gesture_client = wl_resource_get_client(gesture);
		if (gesture_seat != seat || gesture_client != focus_client) {
			continue;
		}
		zwp_pointer_gesture_pinch_v1_send_begin(gesture, serial,
				time_msec, focus->resource, fingers);
	}
}

void wyo_pointer_gestures_v1_send_pinch_update(
		struct wyo_pointer_gestures_v1 *gestures,
		struct wyo_seat *seat,
		uint32_t time_msec,
		double dx,
		double dy,
		double scale,
		double rotation) {
	struct wyo_surface *focus = seat->pointer_state.focused_surface;
	struct wyo_seat_client *focus_seat_client =
		seat->pointer_state.focused_client;
	if (focus == NULL || focus_seat_client == NULL) {
		return;
	}

	struct wl_client *focus_client = focus_seat_client->client;

	struct wl_resource *gesture;
	wl_resource_for_each(gesture, &gestures->pinches) {
		struct wyo_seat *gesture_seat = seat_from_pointer_resource(gesture);
		struct wl_client *gesture_client = wl_resource_get_client(gesture);
		if (gesture_seat != seat || gesture_client != focus_client) {
			continue;
		}
		zwp_pointer_gesture_pinch_v1_send_update(gesture, time_msec,
				wl_fixed_from_double(dx), wl_fixed_from_double(dy),
				wl_fixed_from_double(scale),
				wl_fixed_from_double(rotation));
	}
}

void wyo_pointer_gestures_v1_send_pinch_end(
		struct wyo_pointer_gestures_v1 *gestures,
		struct wyo_seat *seat,
		uint32_t time_msec,
		bool cancelled) {
	struct wyo_surface *focus = seat->pointer_state.focused_surface;
	struct wyo_seat_client *focus_seat_client =
		seat->pointer_state.focused_client;
	if (focus == NULL || focus_seat_client == NULL) {
		return;
	}

	struct wl_client *focus_client = focus_seat_client->client;
	uint32_t serial = wyo_seat_client_next_serial(focus_seat_client);

	struct wl_resource *gesture;
	wl_resource_for_each(gesture, &gestures->pinches) {
		struct wyo_seat *gesture_seat = seat_from_pointer_resource(gesture);
		struct wl_client *gesture_client = wl_resource_get_client(gesture);
		if (gesture_seat != seat || gesture_client != focus_client) {
			continue;
		}
		zwp_pointer_gesture_pinch_v1_send_end(gesture, serial,
				time_msec, cancelled);
	}
}

static const struct zwp_pointer_gesture_pinch_v1_interface pinch_impl = {
	.destroy = resource_handle_destroy,
};

static void get_pinch_gesture(struct wl_client *client,
		struct wl_resource *gestures_resource,
		uint32_t id,
		struct wl_resource *pointer_resource) {
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_pointer_resource(pointer_resource);
	struct wyo_seat *seat = NULL;

	if (seat_client != NULL) {
		seat = seat_client->seat;
	}
	// Otherwise, the resource will be inert
	// (NULL seat, so all seat comparisons will fail)

	struct wyo_pointer_gestures_v1 *gestures =
		pointer_gestures_from_resource(gestures_resource);

	struct wl_resource *gesture = wl_resource_create(client,
		&zwp_pointer_gesture_pinch_v1_interface,
		wl_resource_get_version(gestures_resource),
		id);
	if (gesture == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(gesture, &pinch_impl, seat,
			resource_remove_from_list);
	wl_list_insert(&gestures->pinches, wl_resource_get_link(gesture));
}

static void pointer_gestures_release(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

void wyo_pointer_gestures_v1_send_hold_begin(
		struct wyo_pointer_gestures_v1 *gestures,
		struct wyo_seat *seat,
		uint32_t time_msec,
		uint32_t fingers) {
	struct wyo_surface *focus = seat->pointer_state.focused_surface;
	struct wyo_seat_client *focus_seat_client =
		seat->pointer_state.focused_client;
	if (focus == NULL || focus_seat_client == NULL) {
		return;
	}

	struct wl_client *focus_client = focus_seat_client->client;
	uint32_t serial = wyo_seat_client_next_serial(focus_seat_client);

	struct wl_resource *gesture;
	wl_resource_for_each(gesture, &gestures->holds) {
		struct wyo_seat *gesture_seat = seat_from_pointer_resource(gesture);
		struct wl_client *gesture_client = wl_resource_get_client(gesture);
		if (gesture_seat != seat || gesture_client != focus_client) {
			continue;
		}
		zwp_pointer_gesture_hold_v1_send_begin(gesture, serial,
				time_msec, focus->resource, fingers);
	}
}

void wyo_pointer_gestures_v1_send_hold_end(
		struct wyo_pointer_gestures_v1 *gestures,
		struct wyo_seat *seat,
		uint32_t time_msec,
		bool cancelled) {
	struct wyo_surface *focus = seat->pointer_state.focused_surface;
	struct wyo_seat_client *focus_seat_client =
		seat->pointer_state.focused_client;
	if (focus == NULL || focus_seat_client == NULL) {
		return;
	}

	struct wl_client *focus_client = focus_seat_client->client;
	uint32_t serial = wyo_seat_client_next_serial(focus_seat_client);

	struct wl_resource *gesture;
	wl_resource_for_each(gesture, &gestures->holds) {
		struct wyo_seat *gesture_seat = seat_from_pointer_resource(gesture);
		struct wl_client *gesture_client = wl_resource_get_client(gesture);
		if (gesture_seat != seat || gesture_client != focus_client) {
			continue;
		}
		zwp_pointer_gesture_hold_v1_send_end(gesture, serial,
				time_msec, cancelled);
	}
}

static const struct zwp_pointer_gesture_hold_v1_interface hold_impl = {
	.destroy = resource_handle_destroy,
};

static void get_hold_gesture(struct wl_client *client,
		struct wl_resource *gestures_resource,
		uint32_t id,
		struct wl_resource *pointer_resource) {
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_pointer_resource(pointer_resource);
	struct wyo_seat *seat = NULL;

	if (seat_client != NULL) {
		seat = seat_client->seat;
	}
	// Otherwise, the resource will be inert
	// (NULL seat, so all seat comparisons will fail)

	struct wyo_pointer_gestures_v1 *gestures =
		pointer_gestures_from_resource(gestures_resource);

	struct wl_resource *gesture = wl_resource_create(client,
		&zwp_pointer_gesture_hold_v1_interface,
		wl_resource_get_version(gestures_resource),
		id);
	if (gesture == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(gesture, &hold_impl, seat,
			resource_remove_from_list);
	wl_list_insert(&gestures->holds, wl_resource_get_link(gesture));
}

static const struct zwp_pointer_gestures_v1_interface gestures_impl = {
	.get_swipe_gesture = get_swipe_gesture,
	.get_pinch_gesture = get_pinch_gesture,
	.release = pointer_gestures_release,
	.get_hold_gesture = get_hold_gesture,
};

static void pointer_gestures_v1_bind(struct wl_client *wl_client, void *data,
		uint32_t version, uint32_t id) {
	struct wyo_pointer_gestures_v1 *gestures = data;

	struct wl_resource *resource = wl_resource_create(wl_client,
			&zwp_pointer_gestures_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}

	wl_resource_set_implementation(resource,
			&gestures_impl, gestures, NULL);
}

static void pg_handle_display_destroy(struct wl_listener *listener, void *data) {
	struct wyo_pointer_gestures_v1 *gestures =
		wl_container_of(listener, gestures, display_destroy);
	wl_signal_emit_mutable(&gestures->events.destroy, NULL);

	assert(wl_list_empty(&gestures->events.destroy.listener_list));

	wl_list_remove(&gestures->display_destroy.link);
	wl_global_destroy(gestures->global);
	free(gestures);
}

struct wyo_pointer_gestures_v1 *wyo_pointer_gestures_v1_create(
		struct wl_display *display) {
	struct wyo_pointer_gestures_v1 *gestures = calloc(1, sizeof(*gestures));
	if (!gestures) {
		return NULL;
	}

	wl_list_init(&gestures->swipes);
	wl_list_init(&gestures->pinches);
	wl_list_init(&gestures->holds);

	gestures->global = wl_global_create(display,
			&zwp_pointer_gestures_v1_interface, POINTER_GESTURES_VERSION,
			gestures, pointer_gestures_v1_bind);
	if (gestures->global == NULL) {
		free(gestures);
		return NULL;
	}

	wl_signal_init(&gestures->events.destroy);

	gestures->display_destroy.notify = pg_handle_display_destroy;
	wl_display_add_destroy_listener(display, &gestures->display_destroy);

	return gestures;
}

#pragma GCC diagnostic pop

/* Idle inhibit, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

static const struct zwp_idle_inhibit_manager_v1_interface idle_inhibit_impl;

static const struct zwp_idle_inhibitor_v1_interface idle_inhibitor_impl;

static struct wyo_idle_inhibit_manager_v1 *
wyo_idle_inhibit_manager_v1_from_resource(struct wl_resource *manager_resource) {
	assert(wl_resource_instance_of(manager_resource,
		&zwp_idle_inhibit_manager_v1_interface,
		&idle_inhibit_impl));
	return wl_resource_get_user_data(manager_resource);
}

static struct wyo_idle_inhibitor_v1 *
wyo_idle_inhibitor_v1_from_resource(struct wl_resource *inhibitor_resource) {
	assert(wl_resource_instance_of(inhibitor_resource,
		&zwp_idle_inhibitor_v1_interface,
		&idle_inhibitor_impl));
	return wl_resource_get_user_data(inhibitor_resource);
}

static void idle_inhibitor_v1_destroy(struct wyo_idle_inhibitor_v1 *inhibitor) {
	if (!inhibitor) {
		return;
	}

	wl_signal_emit_mutable(&inhibitor->events.destroy, inhibitor->surface);

	assert(wl_list_empty(&inhibitor->events.destroy.listener_list));

	wl_resource_set_user_data(inhibitor->resource, NULL);
	wl_list_remove(&inhibitor->link);
	wl_list_remove(&inhibitor->surface_destroy.link);
	free(inhibitor);
}

static void idle_inhibitor_v1_handle_resource_destroy(
		struct wl_resource *inhibitor_resource) {
	struct wyo_idle_inhibitor_v1 *inhibitor =
		wyo_idle_inhibitor_v1_from_resource(inhibitor_resource);
	idle_inhibitor_v1_destroy(inhibitor);
}

static void idle_inhibitor_handle_surface_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_idle_inhibitor_v1 *inhibitor =
		wl_container_of(listener, inhibitor, surface_destroy);
	idle_inhibitor_v1_destroy(inhibitor);
}

static void idle_inhibitor_v1_handle_destroy(struct wl_client *client,
		struct wl_resource *inhibitor_resource) {
	wl_resource_destroy(inhibitor_resource);
}

static const struct zwp_idle_inhibitor_v1_interface idle_inhibitor_impl = {
	.destroy = idle_inhibitor_v1_handle_destroy,
};

static void manager_handle_create_inhibitor(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id,
		struct wl_resource *surface_resource) {
	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);
	struct wyo_idle_inhibit_manager_v1 *manager =
		wyo_idle_inhibit_manager_v1_from_resource(manager_resource);

	struct wyo_idle_inhibitor_v1 *inhibitor = calloc(1, sizeof(*inhibitor));
	if (!inhibitor) {
		wl_client_post_no_memory(client);
		return;
	}

	uint32_t version = wl_resource_get_version(manager_resource);
	struct wl_resource *inhibitor_resource = wl_resource_create(client,
		&zwp_idle_inhibitor_v1_interface, version, id);
	if (!inhibitor_resource) {
		wl_client_post_no_memory(client);
		free(inhibitor);
		return;
	}

	inhibitor->resource = inhibitor_resource;
	inhibitor->surface = surface;

	wl_signal_init(&inhibitor->events.destroy);

	inhibitor->surface_destroy.notify = idle_inhibitor_handle_surface_destroy;
	wl_signal_add(&surface->events.destroy, &inhibitor->surface_destroy);

	wl_resource_set_implementation(inhibitor_resource, &idle_inhibitor_impl,
		inhibitor, idle_inhibitor_v1_handle_resource_destroy);

	wl_list_insert(&manager->inhibitors, &inhibitor->link);
	wl_signal_emit_mutable(&manager->events.new_inhibitor, inhibitor);
}

static void manager_handle_destroy(struct wl_client *client,
		struct wl_resource *manager_resource) {
	wl_resource_destroy(manager_resource);
}

static const struct zwp_idle_inhibit_manager_v1_interface idle_inhibit_impl = {
	.destroy = manager_handle_destroy,
	.create_inhibitor = manager_handle_create_inhibitor,
};

static void ii_handle_display_destroy(struct wl_listener *listener, void *data) {
	struct wyo_idle_inhibit_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	wl_signal_emit_mutable(&manager->events.destroy, manager);

	assert(wl_list_empty(&manager->events.new_inhibitor.listener_list));
	assert(wl_list_empty(&manager->events.destroy.listener_list));

	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

static void idle_inhibit_bind(struct wl_client *wl_client, void *data,
		uint32_t version, uint32_t id) {
	struct wyo_idle_inhibit_manager_v1 *manager = data;

	struct wl_resource *manager_resource  = wl_resource_create(wl_client,
		&zwp_idle_inhibit_manager_v1_interface, version, id);
	if (!manager_resource) {
		wl_client_post_no_memory(wl_client);
		return;
	}

	wl_resource_set_implementation(manager_resource, &idle_inhibit_impl,
		manager, NULL);
}

static struct wyo_idle_inhibit_manager_v1 *idle_inhibit_manager_instance;

struct wyo_idle_inhibit_manager_v1 *wlr_idle_inhibit_v1_create(struct wl_display *display) {
	struct wyo_idle_inhibit_manager_v1 *manager = calloc(1, sizeof(*manager));
	if (!manager) {
		return NULL;
	}
	idle_inhibit_manager_instance = manager;

	wl_list_init(&manager->inhibitors);

	wl_signal_init(&manager->events.new_inhibitor);
	wl_signal_init(&manager->events.destroy);

	manager->global = wl_global_create(display,
		&zwp_idle_inhibit_manager_v1_interface, 1,
		manager, idle_inhibit_bind);
	if (!manager->global) {
		free(manager);
		return NULL;
	}

	manager->display_destroy.notify = ii_handle_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

#pragma GCC diagnostic pop

/* Seat, ported in-tree from wlroots 0.20.2 (MIT). */
void seat_client_send_selection(struct wyo_seat_client *seat_client);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"


extern const struct wyo_pointer_grab_interface default_pointer_grab_impl;
extern const struct wyo_keyboard_grab_interface default_keyboard_grab_impl;
extern const struct wyo_touch_grab_interface default_touch_grab_impl;

void seat_client_create_pointer(struct wyo_seat_client *seat_client,
	uint32_t version, uint32_t id);
void seat_client_create_inert_pointer(struct wl_client *client,
		uint32_t version, uint32_t id);
void seat_client_destroy_pointer(struct wl_resource *resource);
void seat_client_send_pointer_leave_raw(struct wyo_seat_client *seat_client,
	struct wyo_surface *surface);

void seat_client_create_keyboard(struct wyo_seat_client *seat_client,
	uint32_t version, uint32_t id);
void seat_client_create_inert_keyboard(struct wl_client *client,
		uint32_t version, uint32_t id);
void seat_client_destroy_keyboard(struct wl_resource *resource);
void seat_client_send_keyboard_leave_raw(struct wyo_seat_client *seat_client,
	struct wyo_surface *surface);

void seat_client_create_touch(struct wyo_seat_client *seat_client,
	uint32_t version, uint32_t id);
void seat_client_create_inert_touch(struct wl_client *client,
		uint32_t version, uint32_t id);
void seat_client_destroy_touch(struct wl_resource *resource);

struct destroy_global_data {
	struct wl_global *global;
	struct wl_event_source *event_source;
	struct wl_listener display_destroy;
};

static void destroy_global(struct destroy_global_data *data) {
	wl_list_remove(&data->display_destroy.link);
	wl_global_destroy(data->global);
	wl_event_source_remove(data->event_source);
	free(data);
}

static int handle_timer_event(void *data) {
	destroy_global(data);
	return 0;
}

static void ihd_destroy_s3(struct wl_listener *listener, void *_data) {
	struct destroy_global_data *data =
		wl_container_of(listener, data, display_destroy);
	destroy_global(data);
}

void wyo_global_destroy_safe(struct wl_global *global) {
	// Don't destroy the global immediately. If the global has been created
	// recently, clients might try to bind to it after we've destroyed it.
	// Instead, remove the global so that clients stop seeing it and wait an
	// arbitrary amount of time before destroying the global as a workaround.
	// See: https://gitlab.freedesktop.org/wayland/wayland/issues/10

	wl_global_remove(global);
	wl_global_set_user_data(global, NULL); // safety net

	struct wl_display *display = wl_global_get_display(global);
	struct wl_event_loop *event_loop = wl_display_get_event_loop(display);
	struct destroy_global_data *data = calloc(1, sizeof(*data));
	if (data == NULL) {
		wl_global_destroy(global);
		return;
	}
	data->global = global;
	data->event_source =
		wl_event_loop_add_timer(event_loop, handle_timer_event, data);
	if (data->event_source == NULL) {
		free(data);
		wl_global_destroy(global);
		return;
	}
	wl_event_source_timer_update(data->event_source, 5000);

	data->display_destroy.notify = ihd_destroy_s3;
	wl_display_add_destroy_listener(display, &data->display_destroy);
}

#define SEAT_VERSION 9

static void seat_handle_get_pointer(struct wl_client *client,
		struct wl_resource *seat_resource, uint32_t id) {
	uint32_t version = wl_resource_get_version(seat_resource);
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_resource(seat_resource);
	if (!seat_client) {
		// The client still needs a resource, so here's a dummy:
		seat_client_create_inert_pointer(client, version, id);
		return;
	}
	if (!(seat_client->seat->accumulated_capabilities & WL_SEAT_CAPABILITY_POINTER)) {
		wl_resource_post_error(seat_resource, WL_SEAT_ERROR_MISSING_CAPABILITY,
				"wl_seat.get_pointer called when no pointer capability has existed");
		return;
	}

	seat_client_create_pointer(seat_client, version, id);
}

static void seat_handle_get_keyboard(struct wl_client *client,
		struct wl_resource *seat_resource, uint32_t id) {
	uint32_t version = wl_resource_get_version(seat_resource);
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_resource(seat_resource);
	if (!seat_client) {
		seat_client_create_inert_keyboard(client, version, id);
		return;
	}
	if (!(seat_client->seat->accumulated_capabilities & WL_SEAT_CAPABILITY_KEYBOARD)) {
		wl_resource_post_error(seat_resource, WL_SEAT_ERROR_MISSING_CAPABILITY,
				"wl_seat.get_keyboard called when no keyboard capability has existed");
		return;
	}

	seat_client_create_keyboard(seat_client, version, id);
}

static void seat_handle_get_touch(struct wl_client *client,
		struct wl_resource *seat_resource, uint32_t id) {
	uint32_t version = wl_resource_get_version(seat_resource);
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_resource(seat_resource);
	if (!seat_client) {
		seat_client_create_inert_touch(client, version, id);
		return;
	}
	if (!(seat_client->seat->accumulated_capabilities & WL_SEAT_CAPABILITY_TOUCH)) {
		wl_resource_post_error(seat_resource, WL_SEAT_ERROR_MISSING_CAPABILITY,
				"wl_seat.get_touch called when no touch capability has existed");
		return;
	}

	seat_client_create_touch(seat_client, version, id);
}

static void seat_client_destroy(struct wyo_seat_client *client) {
	wl_signal_emit_mutable(&client->events.destroy, client);

	assert(wl_list_empty(&client->events.destroy.listener_list));

	if (client == client->seat->pointer_state.focused_client) {
		client->seat->pointer_state.focused_client = NULL;
	}
	if (client == client->seat->keyboard_state.focused_client) {
		client->seat->keyboard_state.focused_client = NULL;
	}

	if (client->seat->drag && client == client->seat->drag->seat_client) {
		client->seat->drag->seat_client = NULL;
	}

	struct wl_resource *resource, *tmp;
	wl_resource_for_each_safe(resource, tmp, &client->pointers) {
		seat_client_destroy_pointer(resource);
	}
	wl_resource_for_each_safe(resource, tmp, &client->keyboards) {
		seat_client_destroy_keyboard(resource);
	}
	wl_resource_for_each_safe(resource, tmp, &client->touches) {
		seat_client_destroy_touch(resource);
	}
	wl_resource_for_each_safe(resource, tmp, &client->data_devices) {
		// Make the data device inert
		wl_list_remove(wl_resource_get_link(resource));
		wl_list_init(wl_resource_get_link(resource));
		wl_resource_set_user_data(resource, NULL);
	}
	wl_resource_for_each_safe(resource, tmp, &client->resources) {
		// Make the seat resource inert
		wl_list_remove(wl_resource_get_link(resource));
		wl_list_init(wl_resource_get_link(resource));
		wl_resource_set_user_data(resource, NULL);
	}

	wl_list_remove(&client->link);
	free(client);
}

static void seat_client_handle_resource_destroy(
		struct wl_resource *seat_resource) {
	struct wyo_seat_client *client =
		wyo_seat_client_from_resource(seat_resource);
	if (!client) {
		return;
	}

	wl_list_remove(wl_resource_get_link(seat_resource));
	if (!wl_list_empty(&client->resources)) {
		return;
	}

	seat_client_destroy(client);
}

static void seat_handle_release(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wl_seat_interface seat_impl = {
	.get_pointer = seat_handle_get_pointer,
	.get_keyboard = seat_handle_get_keyboard,
	.get_touch = seat_handle_get_touch,
	.release = seat_handle_release,
};

static struct wyo_seat_client *seat_client_create(struct wyo_seat *wyo_seat,
		struct wl_client *client, struct wl_resource *wl_resource) {
	struct wyo_seat_client *seat_client = calloc(1, sizeof(*seat_client));
	if (!seat_client) {
		return NULL;
	}

	seat_client->client = client;
	seat_client->seat = wyo_seat;
	wl_list_init(&seat_client->resources);
	wl_list_init(&seat_client->pointers);
	wl_list_init(&seat_client->keyboards);
	wl_list_init(&seat_client->touches);
	wl_list_init(&seat_client->data_devices);

	wl_signal_init(&seat_client->events.destroy);

	wl_list_insert(&wyo_seat->clients, &seat_client->link);

	struct wyo_surface *pointer_focus =
		wyo_seat->pointer_state.focused_surface;
	if (pointer_focus != NULL &&
			wl_resource_get_client(pointer_focus->resource) == client) {
		wyo_seat->pointer_state.focused_client = seat_client;
	}

	struct wyo_surface *keyboard_focus =
		wyo_seat->keyboard_state.focused_surface;
	if (keyboard_focus != NULL &&
			wl_resource_get_client(keyboard_focus->resource) == client) {
		wyo_seat->keyboard_state.focused_client = seat_client;
	}

	return seat_client;
}

static void seat_handle_bind(struct wl_client *client, void *_wlr_seat,
		uint32_t version, uint32_t id) {
	// `wyo_seat` can be NULL if the seat global is being destroyed
	struct wyo_seat *wyo_seat = _wlr_seat;

	struct wl_resource *wl_resource =
		wl_resource_create(client, &wl_seat_interface, version, id);
	if (wl_resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(wl_resource, &seat_impl, NULL,
		seat_client_handle_resource_destroy);
	wl_list_init(wl_resource_get_link(wl_resource));
	if (wyo_seat == NULL) {
		return;
	}

	struct wyo_seat_client *seat_client =
		wyo_seat_client_for_wl_client(wyo_seat, client);
	if (!seat_client) {
		seat_client = seat_client_create(wyo_seat, client, wl_resource);
	}

	if (seat_client == NULL) {
		wl_resource_destroy(wl_resource);
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_user_data(wl_resource, seat_client);
	wl_list_insert(&seat_client->resources, wl_resource_get_link(wl_resource));
	if (version >= WL_SEAT_NAME_SINCE_VERSION) {
		wl_seat_send_name(wl_resource, wyo_seat->name);
	}
	wl_seat_send_capabilities(wl_resource, wyo_seat->capabilities);
}

void wyo_seat_destroy(struct wyo_seat *seat) {
	if (!seat) {
		return;
	}

	wyo_seat_pointer_clear_focus(seat);
	wyo_seat_keyboard_clear_focus(seat);

	wyo_seat_set_keyboard(seat, NULL);

	struct wyo_touch_point *point;
	wl_list_for_each(point, &seat->touch_state.touch_points, link) {
		wyo_seat_touch_point_clear_focus(seat, 0, point->touch_id);
	}

	wl_signal_emit_mutable(&seat->events.destroy, seat);

	assert(wl_list_empty(&seat->pointer_state.events.focus_change.listener_list));

	assert(wl_list_empty(&seat->keyboard_state.events.focus_change.listener_list));

	assert(wl_list_empty(&seat->events.request_start_drag.listener_list));
	assert(wl_list_empty(&seat->events.start_drag.listener_list));

	assert(wl_list_empty(&seat->events.request_set_cursor.listener_list));

	assert(wl_list_empty(&seat->events.request_set_selection.listener_list));
	assert(wl_list_empty(&seat->events.set_selection.listener_list));
	assert(wl_list_empty(&seat->events.request_set_primary_selection.listener_list));
	assert(wl_list_empty(&seat->events.set_primary_selection.listener_list));

	assert(wl_list_empty(&seat->events.pointer_grab_begin.listener_list));
	assert(wl_list_empty(&seat->events.pointer_grab_end.listener_list));

	assert(wl_list_empty(&seat->events.keyboard_grab_begin.listener_list));
	assert(wl_list_empty(&seat->events.keyboard_grab_end.listener_list));

	assert(wl_list_empty(&seat->events.touch_grab_begin.listener_list));
	assert(wl_list_empty(&seat->events.touch_grab_end.listener_list));

	assert(wl_list_empty(&seat->events.destroy.listener_list));

	wl_list_remove(&seat->display_destroy.link);

	wyo_data_source_destroy(seat->selection_source);
	wyo_primary_selection_source_destroy((struct wyo_primary_selection_source *)seat->primary_selection_source);

	struct wyo_seat_client *client, *tmp;
	wl_list_for_each_safe(client, tmp, &seat->clients, link) {
		seat_client_destroy(client);
	}

	wyo_global_destroy_safe(seat->global);
	free(seat->pointer_state.default_grab);
	free(seat->keyboard_state.default_grab);
	free(seat->touch_state.default_grab);
	free(seat->name);
	free(seat);
}

static void ihd_destroy_s3b(struct wl_listener *listener, void *data) {
	struct wyo_seat *seat =
		wl_container_of(listener, seat, display_destroy);
	wyo_seat_destroy(seat);
}

struct wyo_seat *wyo_seat_create(struct wl_display *display, const char *name) {
	struct wyo_seat *seat = calloc(1, sizeof(*seat));
	if (!seat) {
		return NULL;
	}

	// pointer state
	seat->pointer_state.seat = seat;
	wl_list_init(&seat->pointer_state.surface_destroy.link);

	struct wyo_seat_pointer_grab *pointer_grab = calloc(1, sizeof(*pointer_grab));
	if (!pointer_grab) {
		free(seat);
		return NULL;
	}
	pointer_grab->interface = &default_pointer_grab_impl;
	pointer_grab->seat = seat;
	seat->pointer_state.default_grab = pointer_grab;
	seat->pointer_state.grab = pointer_grab;

	wl_signal_init(&seat->pointer_state.events.focus_change);

	// keyboard state
	struct wyo_seat_keyboard_grab *keyboard_grab = calloc(1, sizeof(*keyboard_grab));
	if (!keyboard_grab) {
		free(pointer_grab);
		free(seat);
		return NULL;
	}
	keyboard_grab->interface = &default_keyboard_grab_impl;
	keyboard_grab->seat = seat;
	seat->keyboard_state.default_grab = keyboard_grab;
	seat->keyboard_state.grab = keyboard_grab;

	seat->keyboard_state.seat = seat;
	wl_list_init(&seat->keyboard_state.surface_destroy.link);

	wl_signal_init(&seat->keyboard_state.events.focus_change);

	// touch state
	struct wyo_seat_touch_grab *touch_grab = calloc(1, sizeof(*touch_grab));
	if (!touch_grab) {
		free(pointer_grab);
		free(keyboard_grab);
		free(seat);
		return NULL;
	}
	touch_grab->interface = &default_touch_grab_impl;
	touch_grab->seat = seat;
	seat->touch_state.default_grab = touch_grab;
	seat->touch_state.grab = touch_grab;

	seat->touch_state.seat = seat;
	wl_list_init(&seat->touch_state.touch_points);

	seat->global = wl_global_create(display, &wl_seat_interface,
		SEAT_VERSION, seat, seat_handle_bind);
	if (seat->global == NULL) {
		free(touch_grab);
		free(pointer_grab);
		free(keyboard_grab);
		free(seat);
		return NULL;
	}
	seat->display = display;
	seat->name = strdup(name);
	wl_list_init(&seat->clients);
	wl_list_init(&seat->selection_offers);
	wl_list_init(&seat->drag_offers);

	wl_signal_init(&seat->events.request_start_drag);
	wl_signal_init(&seat->events.start_drag);

	wl_signal_init(&seat->events.request_set_cursor);

	wl_signal_init(&seat->events.request_set_selection);
	wl_signal_init(&seat->events.set_selection);
	wl_signal_init(&seat->events.request_set_primary_selection);
	wl_signal_init(&seat->events.set_primary_selection);

	wl_signal_init(&seat->events.pointer_grab_begin);
	wl_signal_init(&seat->events.pointer_grab_end);

	wl_signal_init(&seat->events.keyboard_grab_begin);
	wl_signal_init(&seat->events.keyboard_grab_end);

	wl_signal_init(&seat->events.touch_grab_begin);
	wl_signal_init(&seat->events.touch_grab_end);

	wl_signal_init(&seat->events.destroy);

	seat->display_destroy.notify = ihd_destroy_s3b;
	wl_display_add_destroy_listener(display, &seat->display_destroy);

	return seat;
}

struct wyo_seat_client *wyo_seat_client_for_wl_client(struct wyo_seat *wyo_seat,
		struct wl_client *wl_client) {
	struct wyo_seat_client *seat_client;
	wl_list_for_each(seat_client, &wyo_seat->clients, link) {
		if (seat_client->client == wl_client) {
			return seat_client;
		}
	}
	return NULL;
}

void wyo_seat_set_capabilities(struct wyo_seat *wyo_seat,
		uint32_t capabilities) {
	// if the capabilities haven't changed (i.e a redundant mouse was removed),
	// we don't actually have to do anything
	if (capabilities == wyo_seat->capabilities) {
		return;
	}
	wyo_seat->capabilities = capabilities;
	wyo_seat->accumulated_capabilities |= capabilities;

	struct wyo_seat_client *client;
	wl_list_for_each(client, &wyo_seat->clients, link) {
		// Make resources inert if necessary
		if ((capabilities & WL_SEAT_CAPABILITY_POINTER) == 0) {
			struct wyo_seat_client *focused_client =
				wyo_seat->pointer_state.focused_client;
			struct wyo_surface *focused_surface =
				wyo_seat->pointer_state.focused_surface;

			if (focused_client != NULL && focused_surface != NULL) {
				seat_client_send_pointer_leave_raw(focused_client, focused_surface);
			}

			// Note: we don't set focused client/surface to NULL since we need
			// them to send the enter event if the pointer is recreated

			struct wl_resource *resource, *tmp;
			wl_resource_for_each_safe(resource, tmp, &client->pointers) {
				seat_client_destroy_pointer(resource);
			}
		}
		if ((capabilities & WL_SEAT_CAPABILITY_KEYBOARD) == 0) {
			struct wyo_seat_client *focused_client =
				wyo_seat->keyboard_state.focused_client;
			struct wyo_surface *focused_surface =
				wyo_seat->keyboard_state.focused_surface;

			if (focused_client != NULL && focused_surface != NULL) {
				seat_client_send_keyboard_leave_raw(focused_client,
						focused_surface);
			}

			// Note: we don't set focused client/surface to NULL since we need
			// them to send the enter event if the keyboard is recreated

			struct wl_resource *resource, *tmp;
			wl_resource_for_each_safe(resource, tmp, &client->keyboards) {
				seat_client_destroy_keyboard(resource);
			}
		}
		if ((capabilities & WL_SEAT_CAPABILITY_TOUCH) == 0) {
			struct wl_resource *resource, *tmp;
			wl_resource_for_each_safe(resource, tmp, &client->touches) {
				seat_client_destroy_touch(resource);
			}
		}

		struct wl_resource *resource;
		wl_resource_for_each(resource, &client->resources) {
			wl_seat_send_capabilities(resource, capabilities);
		}
	}
}

void wyo_seat_set_name(struct wyo_seat *wyo_seat, const char *name) {
	free(wyo_seat->name);
	wyo_seat->name = strdup(name);
	struct wyo_seat_client *client;
	wl_list_for_each(client, &wyo_seat->clients, link) {
		struct wl_resource *resource;
		wl_resource_for_each(resource, &client->resources) {
			wl_seat_send_name(resource, name);
		}
	}
}

struct wyo_seat_client *wyo_seat_client_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wl_seat_interface,
		&seat_impl));
	return wl_resource_get_user_data(resource);
}

uint32_t wyo_seat_client_next_serial(struct wyo_seat_client *client) {
	struct wl_display *display = wl_client_get_display(client->client);
	uint32_t serial = wl_display_next_serial(display);
	if (serial == 0) {
		serial = wl_display_next_serial(display);
	}

	struct wlr_serial_ringset *set = &client->serials;
	if (set->count == 0) {
		set->data[0].min_incl = serial;
		set->data[0].max_incl = serial;
		set->count = 1;
		set->end = 0;
	} else if (set->data[set->end].max_incl + 1 != serial) {
		if (set->count < WLR_SERIAL_RINGSET_SIZE) {
			set->count++;
		}
		set->end = (set->end + 1) % WLR_SERIAL_RINGSET_SIZE;
		set->data[set->end].min_incl = serial;
		set->data[set->end].max_incl = serial;
	} else {
		set->data[set->end].max_incl = serial;
	}

	return serial;
}

bool wyo_seat_client_validate_event_serial(struct wyo_seat_client *client, uint32_t serial) {
	uint32_t cur = wl_display_get_serial(wl_client_get_display(client->client));
	struct wlr_serial_ringset *set = &client->serials;
	uint32_t rev_dist = cur - serial;

	if (rev_dist >= UINT32_MAX / 2) {
		// serial is closer to being 'newer' instead of 'older' than
		// the current serial, so it's either invalid or incredibly old
		return false;
	}

	for (int i = 0; i < set->count; i++) {
		int j = (set->end - i + WLR_SERIAL_RINGSET_SIZE) % WLR_SERIAL_RINGSET_SIZE;
		if (rev_dist < cur - set->data[j].max_incl) {
			return false;
		}
		if (rev_dist <= cur - set->data[j].min_incl) {
			return true;
		}
	}

	// Iff the set is full, then `rev_dist` is large enough that serial
	// could already have been recycled out of the set.
	return set->count == WLR_SERIAL_RINGSET_SIZE;
}

static void default_keyboard_enter(struct wyo_seat_keyboard_grab *grab,
		struct wyo_surface *surface, const uint32_t keycodes[], size_t num_keycodes,
		const struct wlr_keyboard_modifiers *modifiers) {
	wyo_seat_keyboard_enter(grab->seat, surface, keycodes, num_keycodes, modifiers);
}

static void default_keyboard_clear_focus(struct wyo_seat_keyboard_grab *grab) {
	wyo_seat_keyboard_clear_focus(grab->seat);
}

static void default_keyboard_key(struct wyo_seat_keyboard_grab *grab,
		uint32_t time, uint32_t key, uint32_t state) {
	wyo_seat_keyboard_send_key(grab->seat, time, key, state);
}

static void default_keyboard_modifiers(struct wyo_seat_keyboard_grab *grab,
		const struct wlr_keyboard_modifiers *modifiers) {
	wyo_seat_keyboard_send_modifiers(grab->seat, modifiers);
}

static void default_keyboard_cancel(struct wyo_seat_keyboard_grab *grab) {
	// cannot be cancelled
}

const struct wyo_keyboard_grab_interface default_keyboard_grab_impl = {
	.enter = default_keyboard_enter,
	.clear_focus = default_keyboard_clear_focus,
	.key = default_keyboard_key,
	.modifiers = default_keyboard_modifiers,
	.cancel = default_keyboard_cancel,
};


static void keyboard_release(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wl_keyboard_interface keyboard_impl = {
	.release = keyboard_release,
};

static struct wyo_seat_client *seat_client_from_keyboard_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wl_keyboard_interface,
		&keyboard_impl));
	return wl_resource_get_user_data(resource);
}

static void keyboard_handle_resource_destroy(struct wl_resource *resource) {
	seat_client_destroy_keyboard(resource);
}


void wyo_seat_keyboard_send_key(struct wyo_seat *wyo_seat, uint32_t time,
		uint32_t key, uint32_t state) {
	struct wyo_seat_client *client = wyo_seat->keyboard_state.focused_client;
	if (!client) {
		return;
	}

	uint32_t serial = wyo_seat_client_next_serial(client);
	struct wl_resource *resource;
	wl_resource_for_each(resource, &client->keyboards) {
		if (seat_client_from_keyboard_resource(resource) == NULL) {
			continue;
		}

		wl_keyboard_send_key(resource, serial, time, key, state);
	}
}

static void seat_client_send_keymap(struct wyo_seat_client *client,
	struct wlr_keyboard *keyboard);

static void handle_keyboard_keymap(struct wl_listener *listener, void *data) {
	struct wyo_seat_keyboard_state *state =
		wl_container_of(listener, state, keyboard_keymap);
	struct wyo_seat_client *client;
	wl_list_for_each(client, &state->seat->clients, link) {
		seat_client_send_keymap(client, state->keyboard);
	}
}

static void seat_client_send_repeat_info(struct wyo_seat_client *client,
	struct wlr_keyboard *keyboard);

static void handle_keyboard_repeat_info(struct wl_listener *listener,
		void *data) {
	struct wyo_seat_keyboard_state *state =
		wl_container_of(listener, state, keyboard_repeat_info);
	struct wyo_seat_client *client;
	wl_list_for_each(client, &state->seat->clients, link) {
		seat_client_send_repeat_info(client, state->keyboard);
	}
}

static void ihk_destroy_s3(struct wl_listener *listener, void *data) {
	struct wyo_seat_keyboard_state *state =
		wl_container_of(listener, state, keyboard_destroy);
	wyo_seat_set_keyboard(state->seat, NULL);
}

void wyo_seat_set_keyboard(struct wyo_seat *seat,
		struct wlr_keyboard *keyboard) {
	// TODO call this on device key event before the event reaches the
	// compositor and set a pending keyboard and then send the new keyboard
	// state on the next keyboard notify event.
	if (seat->keyboard_state.keyboard == keyboard) {
		return;
	}

	// send the keymap only if it has changed
	bool needs_keymap_update =
		!seat->keyboard_state.keyboard || !keyboard ||
		seat->keyboard_state.keyboard->keymap != keyboard->keymap;

	if (seat->keyboard_state.keyboard) {
		wl_list_remove(&seat->keyboard_state.keyboard_destroy.link);
		wl_list_remove(&seat->keyboard_state.keyboard_keymap.link);
		wl_list_remove(&seat->keyboard_state.keyboard_repeat_info.link);
		seat->keyboard_state.keyboard = NULL;
	}

	if (keyboard) {
		seat->keyboard_state.keyboard = keyboard;

		wl_signal_add(&keyboard->base.events.destroy,
			&seat->keyboard_state.keyboard_destroy);
		seat->keyboard_state.keyboard_destroy.notify = ihk_destroy_s3;
		wl_signal_add(&keyboard->events.keymap,
			&seat->keyboard_state.keyboard_keymap);
		seat->keyboard_state.keyboard_keymap.notify = handle_keyboard_keymap;
		wl_signal_add(&keyboard->events.repeat_info,
			&seat->keyboard_state.keyboard_repeat_info);
		seat->keyboard_state.keyboard_repeat_info.notify =
			handle_keyboard_repeat_info;

		struct wyo_seat_client *client;
		wl_list_for_each(client, &seat->clients, link) {
			if (needs_keymap_update) {
				seat_client_send_keymap(client, keyboard);
			}
			seat_client_send_repeat_info(client, keyboard);
		}

		wyo_seat_keyboard_send_modifiers(seat, &keyboard->modifiers);

		/* If a surface was focused before this keyboard existed
		 * (hotplug, virtual keyboard), re-enter it so the
		 * client actually receives key events. */
		if (seat->keyboard_state.focused_surface) {
			seat->keyboard_state.grab->interface->enter(
				seat->keyboard_state.grab,
				seat->keyboard_state.focused_surface,
				keyboard->keycodes, keyboard->num_keycodes,
				&keyboard->modifiers);
		}
	} else {
		seat->keyboard_state.keyboard = NULL;
	}
}

struct wlr_keyboard *wyo_seat_get_keyboard(struct wyo_seat *seat) {
	return seat->keyboard_state.keyboard;
}

void wyo_seat_keyboard_start_grab(struct wyo_seat *wyo_seat,
		struct wyo_seat_keyboard_grab *grab) {
	grab->seat = wyo_seat;
	wyo_seat->keyboard_state.grab = grab;

	wl_signal_emit_mutable(&wyo_seat->events.keyboard_grab_begin, grab);
}

void wyo_seat_keyboard_end_grab(struct wyo_seat *wyo_seat) {
	struct wyo_seat_keyboard_grab *grab = wyo_seat->keyboard_state.grab;

	if (grab != wyo_seat->keyboard_state.default_grab) {
		wyo_seat->keyboard_state.grab = wyo_seat->keyboard_state.default_grab;
		wl_signal_emit_mutable(&wyo_seat->events.keyboard_grab_end, grab);
		if (grab->interface->cancel) {
			grab->interface->cancel(grab);
		}
	}
}

static void seat_keyboard_handle_surface_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_seat_keyboard_state *state = wl_container_of(
			listener, state, surface_destroy);
	wl_list_remove(&state->surface_destroy.link);
	wl_list_init(&state->surface_destroy.link);
	wyo_seat_keyboard_clear_focus(state->seat);
}

void wyo_seat_keyboard_send_modifiers(struct wyo_seat *seat,
		const struct wlr_keyboard_modifiers *modifiers) {
	struct wyo_seat_client *client = seat->keyboard_state.focused_client;
	if (client == NULL) {
		return;
	}

	uint32_t serial = wyo_seat_client_next_serial(client);
	struct wl_resource *resource;
	wl_resource_for_each(resource, &client->keyboards) {
		if (seat_client_from_keyboard_resource(resource) == NULL) {
			continue;
		}

		if (modifiers == NULL) {
			wl_keyboard_send_modifiers(resource, serial, 0, 0, 0, 0);
		} else {
			wl_keyboard_send_modifiers(resource, serial,
				modifiers->depressed, modifiers->latched,
				modifiers->locked, modifiers->group);
		}
	}
}

void seat_client_send_keyboard_leave_raw(struct wyo_seat_client *seat_client,
		struct wyo_surface *surface) {
	uint32_t serial = wyo_seat_client_next_serial(seat_client);
	struct wl_resource *resource;
	wl_resource_for_each(resource, &seat_client->keyboards) {
		if (seat_client_from_keyboard_resource(resource) == NULL) {
			continue;
		}
		wl_keyboard_send_leave(resource, serial, surface->resource);
	}
}

void wyo_seat_keyboard_enter(struct wyo_seat *seat,
		struct wyo_surface *surface, const uint32_t keycodes[], size_t num_keycodes,
		const struct wlr_keyboard_modifiers *modifiers) {
	if (seat->keyboard_state.focused_surface == surface) {
		// this surface already got an enter notify
		return;
	}

	struct wyo_seat_client *client = NULL;

	if (surface) {
		struct wl_client *wl_client = wl_resource_get_client(surface->resource);
		client = wyo_seat_client_for_wl_client(seat, wl_client);
	}

	struct wyo_seat_client *focused_client =
		seat->keyboard_state.focused_client;
	struct wyo_surface *focused_surface =
		seat->keyboard_state.focused_surface;

	// leave the previously entered surface
	if (focused_client != NULL && focused_surface != NULL) {
		seat_client_send_keyboard_leave_raw(focused_client, focused_surface);
	}

	// enter the current surface
	if (client != NULL) {
		struct wl_array keys = {
			.data = (void *)keycodes,
			.size = num_keycodes * sizeof(keycodes[0]),
		};
		uint32_t serial = wyo_seat_client_next_serial(client);
		struct wl_resource *resource;
		wl_resource_for_each(resource, &client->keyboards) {
			if (seat_client_from_keyboard_resource(resource) == NULL) {
				continue;
			}
			wl_keyboard_send_enter(resource, serial, surface->resource, &keys);
		}
	}

	// reinitialize the focus destroy events
	wl_list_remove(&seat->keyboard_state.surface_destroy.link);
	wl_list_init(&seat->keyboard_state.surface_destroy.link);
	if (surface) {
		wl_signal_add(&surface->events.destroy,
			&seat->keyboard_state.surface_destroy);
		seat->keyboard_state.surface_destroy.notify =
			seat_keyboard_handle_surface_destroy;
	}

	seat->keyboard_state.focused_client = client;
	seat->keyboard_state.focused_surface = surface;

	if (client != NULL) {
		// tell new client about any modifier change last,
		// as it targets seat->keyboard_state.focused_client
		wyo_seat_keyboard_send_modifiers(seat, modifiers);

		seat_client_send_selection(client);
	}

	struct wyo_seat_keyboard_focus_change_event event = {
		.seat = seat,
		.old_surface = focused_surface,
		.new_surface = surface,
	};
	wl_signal_emit_mutable(&seat->keyboard_state.events.focus_change, &event);
}

void wyo_seat_keyboard_notify_enter(struct wyo_seat *seat,
		struct wyo_surface *surface, const uint32_t keycodes[], size_t num_keycodes,
		const struct wlr_keyboard_modifiers *modifiers) {
	// NULL surfaces are prohibited in the grab-compatible API. Use
	// wyo_seat_keyboard_notify_clear_focus() instead.
	assert(surface);
	struct wyo_seat_keyboard_grab *grab = seat->keyboard_state.grab;
	grab->interface->enter(grab, surface, keycodes, num_keycodes, modifiers);
}

void wyo_seat_keyboard_clear_focus(struct wyo_seat *seat) {
	wyo_seat_keyboard_enter(seat, NULL, NULL, 0, NULL);
}

void wyo_seat_keyboard_notify_clear_focus(struct wyo_seat *seat) {
	struct wyo_seat_keyboard_grab *grab = seat->keyboard_state.grab;
	grab->interface->clear_focus(grab);
}

bool wyo_seat_keyboard_has_grab(struct wyo_seat *seat) {
	return seat->keyboard_state.grab->interface != &default_keyboard_grab_impl;
}

void wyo_seat_keyboard_notify_modifiers(struct wyo_seat *seat,
		const struct wlr_keyboard_modifiers *modifiers) {
	struct wyo_seat_keyboard_grab *grab = seat->keyboard_state.grab;
	grab->interface->modifiers(grab, modifiers);
}

void wyo_seat_keyboard_notify_key(struct wyo_seat *seat, uint32_t time,
		uint32_t key, uint32_t state) {
	struct wyo_seat_keyboard_grab *grab = seat->keyboard_state.grab;
	grab->interface->key(grab, time, key, state);
}

static void seat_client_send_keymap(struct wyo_seat_client *client,
		struct wlr_keyboard *keyboard) {
	if (!keyboard) {
		return;
	}

	enum wl_keyboard_keymap_format format;
	int fd, devnull = -1;
	uint32_t size;
	if (keyboard->keymap != NULL) {
		format = WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1;
		fd = keyboard->keymap_fd;
		size = keyboard->keymap_size;
	} else {
		format = WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP;
		devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
		if (devnull < 0) {
			fprintf(stderr, "Failed to open /dev/null");
			return;
		}
		fd = devnull;
		size = 0;
	}

	// TODO: We should probably lift all of the keys set by the other
	// keyboard
	struct wl_resource *resource;
	wl_resource_for_each(resource, &client->keyboards) {
		if (seat_client_from_keyboard_resource(resource) == NULL) {
			continue;
		}

		wl_keyboard_send_keymap(resource, format, fd, size);
	}

	if (devnull >= 0) {
		close(devnull);
	}
}

static void seat_client_send_repeat_info(struct wyo_seat_client *client,
		struct wlr_keyboard *keyboard) {
	if (!keyboard) {
		return;
	}

	struct wl_resource *resource;
	wl_resource_for_each(resource, &client->keyboards) {
		if (seat_client_from_keyboard_resource(resource) == NULL) {
			continue;
		}

		if (wl_resource_get_version(resource) >=
				WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION) {
			wl_keyboard_send_repeat_info(resource,
				keyboard->repeat_info.rate, keyboard->repeat_info.delay);
		}
	}
}

void seat_client_create_keyboard(struct wyo_seat_client *seat_client,
		uint32_t version, uint32_t id) {
	struct wl_resource *resource = wl_resource_create(seat_client->client,
		&wl_keyboard_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(seat_client->client);
		return;
	}
	wl_resource_set_implementation(resource, &keyboard_impl, seat_client,
		keyboard_handle_resource_destroy);
	wl_list_insert(&seat_client->keyboards, wl_resource_get_link(resource));

	if ((seat_client->seat->capabilities & WL_SEAT_CAPABILITY_KEYBOARD) == 0) {
		wl_resource_set_user_data(resource, NULL);
		return;
	}

	struct wlr_keyboard *keyboard = seat_client->seat->keyboard_state.keyboard;
	if (keyboard == NULL) {
		return;
	}
	seat_client_send_keymap(seat_client, keyboard);
	seat_client_send_repeat_info(seat_client, keyboard);

	struct wyo_seat_client *focused_client =
		seat_client->seat->keyboard_state.focused_client;
	struct wyo_surface *focused_surface =
		seat_client->seat->keyboard_state.focused_surface;

	// Send an enter event if there is a focused client/surface stored
	if (focused_client == seat_client && focused_surface != NULL) {
		uint32_t *keycodes = keyboard->keycodes;
		size_t num_keycodes = keyboard->num_keycodes;

		struct wl_array keys;
		wl_array_init(&keys);
		for (size_t i = 0; i < num_keycodes; ++i) {
			uint32_t *p = wl_array_add(&keys, sizeof(uint32_t));
			if (!p) {
				fprintf(stderr, "Cannot allocate memory, skipping keycode: %" PRIu32 "\n",
					keycodes[i]);
				continue;
			}
			*p = keycodes[i];
		}

		uint32_t serial = wyo_seat_client_next_serial(focused_client);
		struct wl_resource *resource;
		wl_resource_for_each(resource, &focused_client->keyboards) {
			if (wl_resource_get_id(resource) == id) {
				if (seat_client_from_keyboard_resource(resource) == NULL) {
					continue;
				}
				wl_keyboard_send_enter(resource, serial,
						focused_surface->resource, &keys);
			}
		}

		wl_array_release(&keys);

		wyo_seat_keyboard_send_modifiers(seat_client->seat,
			&keyboard->modifiers);
	}
}

void seat_client_create_inert_keyboard(struct wl_client *client,
		uint32_t version, uint32_t id) {
	struct wl_resource *resource =
		wl_resource_create(client, &wl_keyboard_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &keyboard_impl, NULL, NULL);
}

void seat_client_destroy_keyboard(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
	wl_list_init(wl_resource_get_link(resource));
	wl_resource_set_user_data(resource, NULL);
}

static void default_pointer_enter(struct wyo_seat_pointer_grab *grab,
		struct wyo_surface *surface, double sx, double sy) {
	wyo_seat_pointer_enter(grab->seat, surface, sx, sy);
}

static void default_pointer_clear_focus(struct wyo_seat_pointer_grab *grab) {
	wyo_seat_pointer_clear_focus(grab->seat);
}

static void default_pointer_motion(struct wyo_seat_pointer_grab *grab,
		uint32_t time, double sx, double sy) {
	wyo_seat_pointer_send_motion(grab->seat, time, sx, sy);
}

static uint32_t default_pointer_button(struct wyo_seat_pointer_grab *grab,
		uint32_t time, uint32_t button, enum wl_pointer_button_state state) {
	return wyo_seat_pointer_send_button(grab->seat, time, button, state);
}

static void default_pointer_axis(struct wyo_seat_pointer_grab *grab,
		uint32_t time, enum wl_pointer_axis orientation, double value,
		int32_t value_discrete, enum wl_pointer_axis_source source,
		enum wl_pointer_axis_relative_direction relative_direction) {
	wyo_seat_pointer_send_axis(grab->seat, time, orientation, value,
		value_discrete, source, relative_direction);
}

static void default_pointer_frame(struct wyo_seat_pointer_grab *grab) {
	wyo_seat_pointer_send_frame(grab->seat);
}

static void default_pointer_cancel(struct wyo_seat_pointer_grab *grab) {
	// cannot be cancelled
}

const struct wyo_pointer_grab_interface default_pointer_grab_impl = {
	.enter = default_pointer_enter,
	.clear_focus = default_pointer_clear_focus,
	.motion = default_pointer_motion,
	.button = default_pointer_button,
	.axis = default_pointer_axis,
	.frame = default_pointer_frame,
	.cancel = default_pointer_cancel,
};


static void pointer_send_frame(struct wl_resource *resource) {
	if (wl_resource_get_version(resource) >=
			WL_POINTER_FRAME_SINCE_VERSION) {
		wl_pointer_send_frame(resource);
	}
}

static const struct wl_pointer_interface pointer_impl;

struct wyo_seat_client *wyo_seat_client_from_pointer_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wl_pointer_interface,
		&pointer_impl));
	return wl_resource_get_user_data(resource);
}

static void pointer_cursor_surface_handle_commit(struct wyo_surface *surface) {
	pixman_region32_clear(&surface->input_region);
	if (wyo_surface_has_buffer(surface)) {
		wyo_surface_map(surface);
	}
}

static const struct wyo_surface_role pointer_cursor_surface_role = {
	.name = "wl_pointer-cursor",
	.no_object = true,
	.commit = pointer_cursor_surface_handle_commit,
};

static void pointer_set_cursor(struct wl_client *client,
		struct wl_resource *pointer_resource, uint32_t serial,
		struct wl_resource *surface_resource,
		int32_t hotspot_x, int32_t hotspot_y) {
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_pointer_resource(pointer_resource);
	if (seat_client == NULL) {
		return;
	}

	struct wyo_surface *surface = NULL;
	if (surface_resource != NULL) {
		surface = wyo_surface_from_resource(surface_resource);
		if (!wyo_surface_set_role(surface, &pointer_cursor_surface_role,
				surface_resource, WL_POINTER_ERROR_ROLE)) {
			return;
		}

		pointer_cursor_surface_handle_commit(surface);
	}

	struct wyo_seat_pointer_request_set_cursor_event event = {
		.seat_client = seat_client,
		.surface = surface,
		.serial = serial,
		.hotspot_x = hotspot_x,
		.hotspot_y = hotspot_y,
	};
	wl_signal_emit_mutable(&seat_client->seat->events.request_set_cursor, &event);
}

static void pointer_release(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wl_pointer_interface pointer_impl = {
	.set_cursor = pointer_set_cursor,
	.release = pointer_release,
};

static void pointer_handle_resource_destroy(struct wl_resource *resource) {
	seat_client_destroy_pointer(resource);
}


bool wyo_seat_pointer_surface_has_focus(struct wyo_seat *wyo_seat,
		struct wyo_surface *surface) {
	return surface == wyo_seat->pointer_state.focused_surface;
}

static void seat_pointer_handle_surface_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_seat_pointer_state *state =
		wl_container_of(listener, state, surface_destroy);
	wl_list_remove(&state->surface_destroy.link);
	wl_list_init(&state->surface_destroy.link);
	wyo_seat_pointer_clear_focus(state->seat);
}

void seat_client_send_pointer_leave_raw(struct wyo_seat_client *seat_client,
		struct wyo_surface *surface) {
	uint32_t serial = wyo_seat_client_next_serial(seat_client);
	struct wl_resource *resource;
	wl_resource_for_each(resource, &seat_client->pointers) {
		if (wyo_seat_client_from_pointer_resource(resource) == NULL) {
			continue;
		}

		wl_pointer_send_leave(resource, serial, surface->resource);
		pointer_send_frame(resource);
	}
}

void wyo_seat_pointer_enter(struct wyo_seat *wyo_seat,
		struct wyo_surface *surface, double sx, double sy) {
	if (wyo_seat->pointer_state.focused_surface == surface) {
		// this surface already got an enter notify
		return;
	}

	struct wyo_seat_client *client = NULL;
	if (surface) {
		struct wl_client *wl_client = wl_resource_get_client(surface->resource);
		client = wyo_seat_client_for_wl_client(wyo_seat, wl_client);
	}

	struct wyo_seat_client *focused_client =
		wyo_seat->pointer_state.focused_client;
	struct wyo_surface *focused_surface =
		wyo_seat->pointer_state.focused_surface;

	// leave the previously entered surface
	if (focused_client != NULL && focused_surface != NULL) {
		seat_client_send_pointer_leave_raw(focused_client, focused_surface);
	}

	// enter the current surface
	if (client != NULL && surface != NULL) {
		uint32_t serial = wyo_seat_client_next_serial(client);
		struct wl_resource *resource;
		wl_resource_for_each(resource, &client->pointers) {
			if (wyo_seat_client_from_pointer_resource(resource) == NULL) {
				continue;
			}

			wl_pointer_send_enter(resource, serial, surface->resource,
				wl_fixed_from_double(sx), wl_fixed_from_double(sy));
			pointer_send_frame(resource);
		}
	}

	// reinitialize the focus destroy events
	wl_list_remove(&wyo_seat->pointer_state.surface_destroy.link);
	wl_list_init(&wyo_seat->pointer_state.surface_destroy.link);
	if (surface != NULL) {
		wl_signal_add(&surface->events.destroy,
			&wyo_seat->pointer_state.surface_destroy);
		wyo_seat->pointer_state.surface_destroy.notify =
			seat_pointer_handle_surface_destroy;
	}

	wyo_seat->pointer_state.focused_client = client;
	wyo_seat->pointer_state.focused_surface = surface;
	if (surface != NULL) {
		wyo_seat_pointer_warp(wyo_seat, sx, sy);
	} else {
		wyo_seat_pointer_warp(wyo_seat, NAN, NAN);
	}

	struct wyo_seat_pointer_focus_change_event event = {
		.seat = wyo_seat,
		.new_surface = surface,
		.old_surface = focused_surface,
		.sx = sx,
		.sy = sy,
	};
	wl_signal_emit_mutable(&wyo_seat->pointer_state.events.focus_change, &event);
}

void wyo_seat_pointer_clear_focus(struct wyo_seat *wyo_seat) {
	wyo_seat_pointer_enter(wyo_seat, NULL, 0, 0);
}

void wyo_seat_pointer_warp(struct wyo_seat *wyo_seat, double sx, double sy) {
	wyo_seat->pointer_state.sx = sx;
	wyo_seat->pointer_state.sy = sy;
}

void wyo_seat_pointer_send_motion(struct wyo_seat *wyo_seat, uint32_t time,
		double sx, double sy) {
	struct wyo_seat_client *client = wyo_seat->pointer_state.focused_client;
	if (client == NULL) {
		return;
	}

	// Ensure we don't send duplicate motion events. Instead of comparing with an
	// epsilon, chop off some precision by converting to a `wl_fixed_t` first,
	// since that is what a client receives.
	wl_fixed_t sx_fixed = wl_fixed_from_double(sx);
	wl_fixed_t sy_fixed = wl_fixed_from_double(sy);
	if (wl_fixed_from_double(wyo_seat->pointer_state.sx) != sx_fixed ||
			wl_fixed_from_double(wyo_seat->pointer_state.sy) != sy_fixed) {
		struct wl_resource *resource;
		wl_resource_for_each(resource, &client->pointers) {
			if (wyo_seat_client_from_pointer_resource(resource) == NULL) {
				continue;
			}

			wl_pointer_send_motion(resource, time, sx_fixed, sy_fixed);
		}
	}

	wyo_seat_pointer_warp(wyo_seat, sx, sy);
}

uint32_t wyo_seat_pointer_send_button(struct wyo_seat *wyo_seat, uint32_t time,
		uint32_t button, enum wl_pointer_button_state state) {
	struct wyo_seat_client *client = wyo_seat->pointer_state.focused_client;
	if (client == NULL) {
		return 0;
	}

	uint32_t serial = wyo_seat_client_next_serial(client);
	struct wl_resource *resource;
	wl_resource_for_each(resource, &client->pointers) {
		if (wyo_seat_client_from_pointer_resource(resource) == NULL) {
			continue;
		}

		wl_pointer_send_button(resource, serial, time, button, state);
	}
	return serial;
}

static bool should_reset_value120_accumulators(int32_t current, int32_t last) {
	if (last == 0) {
		return true;
	}

	return (current < 0 && last > 0) || (current > 0 && last < 0);
}

static void update_value120_accumulators(struct wyo_seat_client *client,
		enum wl_pointer_axis orientation,
		double value, int32_t value_discrete,
		double *low_res_value, int32_t *low_res_value_discrete) {
	if (value_discrete == 0) {
		// Continuous scrolling has no effect on accumulators
		return;
	}

	int32_t *acc_discrete = &client->value120.acc_discrete[orientation];
	int32_t *last_discrete = &client->value120.last_discrete[orientation];
	double *acc_axis = &client->value120.acc_axis[orientation];

	if (should_reset_value120_accumulators(value_discrete, *last_discrete)) {
		*acc_discrete = 0;
		*acc_axis = 0;
	}
	*acc_discrete += value_discrete;
	*last_discrete = value_discrete;
	*acc_axis += value;

	// Compute low resolution event values for older clients and reset
	// the accumulators if needed
	*low_res_value_discrete = *acc_discrete / WLR_POINTER_AXIS_DISCRETE_STEP;
	if (*low_res_value_discrete == 0) {
		*low_res_value = 0;
	} else {
		*acc_discrete -= *low_res_value_discrete * WLR_POINTER_AXIS_DISCRETE_STEP;
		*low_res_value = *acc_axis;
		*acc_axis = 0;
	}
}

void wyo_seat_pointer_send_axis(struct wyo_seat *wyo_seat, uint32_t time,
		enum wl_pointer_axis orientation, double value,
		int32_t value_discrete, enum wl_pointer_axis_source source,
		enum wl_pointer_axis_relative_direction relative_direction) {
	struct wyo_seat_client *client = wyo_seat->pointer_state.focused_client;
	if (client == NULL) {
		return;
	}

	bool send_source = false;
	if (wyo_seat->pointer_state.sent_axis_source) {
		assert(wyo_seat->pointer_state.cached_axis_source == source);
	} else {
		wyo_seat->pointer_state.sent_axis_source = true;
		wyo_seat->pointer_state.cached_axis_source = source;
		send_source = true;
	}

	double low_res_value = 0.0;
	int32_t low_res_value_discrete = 0;
	update_value120_accumulators(client, orientation, value, value_discrete,
		&low_res_value, &low_res_value_discrete);

	struct wl_resource *resource;
	wl_resource_for_each(resource, &client->pointers) {
		if (wyo_seat_client_from_pointer_resource(resource) == NULL) {
			continue;
		}

		uint32_t version = wl_resource_get_version(resource);

		if (version < WL_POINTER_AXIS_VALUE120_SINCE_VERSION &&
				value_discrete != 0 && low_res_value_discrete == 0) {
			// The client doesn't support high resolution discrete scrolling
			// and we haven't accumulated enough wheel clicks for a single
			// low resolution event. Don't send anything.
			continue;
		}

		if (send_source && version >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION) {
			wl_pointer_send_axis_source(resource, source);
		}
		if (value) {
			if (version >= WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION) {
				wl_pointer_send_axis_relative_direction(resource,
					orientation, relative_direction);
			}
			if (value_discrete) {
				if (version >= WL_POINTER_AXIS_VALUE120_SINCE_VERSION) {
					// High resolution discrete scrolling
					wl_pointer_send_axis_value120(resource, orientation,
						value_discrete);
					wl_pointer_send_axis(resource, time, orientation,
						wl_fixed_from_double(value));
				} else {
					// Low resolution discrete scrolling
					if (version >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION) {
						wl_pointer_send_axis_discrete(resource, orientation,
							low_res_value_discrete);
					}
					wl_pointer_send_axis(resource, time, orientation,
						wl_fixed_from_double(low_res_value));
				}
			} else {
				// Continuous scrolling
				wl_pointer_send_axis(resource, time, orientation,
					wl_fixed_from_double(value));
			}
		} else if (version >= WL_POINTER_AXIS_STOP_SINCE_VERSION) {
			wl_pointer_send_axis_stop(resource, time, orientation);
		}
	}
}

void wyo_seat_pointer_send_frame(struct wyo_seat *wyo_seat) {
	struct wyo_seat_client *client = wyo_seat->pointer_state.focused_client;
	if (client == NULL) {
		return;
	}

	wyo_seat->pointer_state.sent_axis_source = false;

	struct wl_resource *resource;
	wl_resource_for_each(resource, &client->pointers) {
		if (wyo_seat_client_from_pointer_resource(resource) == NULL) {
			continue;
		}

		pointer_send_frame(resource);
	}
}

void wyo_seat_pointer_start_grab(struct wyo_seat *wyo_seat,
		struct wyo_seat_pointer_grab *grab) {
	assert(wyo_seat);
	grab->seat = wyo_seat;
	wyo_seat->pointer_state.grab = grab;

	wl_signal_emit_mutable(&wyo_seat->events.pointer_grab_begin, grab);
}

void wyo_seat_pointer_end_grab(struct wyo_seat *wyo_seat) {
	struct wyo_seat_pointer_grab *grab = wyo_seat->pointer_state.grab;
	if (grab != wyo_seat->pointer_state.default_grab) {
		wyo_seat->pointer_state.grab = wyo_seat->pointer_state.default_grab;
		wl_signal_emit_mutable(&wyo_seat->events.pointer_grab_end, grab);
		if (grab->interface->cancel) {
			grab->interface->cancel(grab);
		}
	}
}

// Switching focus means the new surface doesn't know about the currently
// pressed buttons. This function allows to reset them.
static void reset_buttons(struct wyo_seat *wyo_seat) {
	wyo_seat->pointer_state.button_count = 0;
}

void wyo_seat_pointer_notify_enter(struct wyo_seat *wyo_seat,
		struct wyo_surface *surface, double sx, double sy) {
	// NULL surfaces are prohibited in the grab-compatible API. Use
	// wyo_seat_pointer_notify_clear_focus() instead.
	assert(surface);
	struct wyo_seat_pointer_grab *grab = wyo_seat->pointer_state.grab;
	struct wyo_surface *focused_surface = wyo_seat->pointer_state.focused_surface;

	grab->interface->enter(grab, surface, sx, sy);

	if (focused_surface != wyo_seat->pointer_state.focused_surface) {
		reset_buttons(wyo_seat);
	}
}

void wyo_seat_pointer_notify_clear_focus(struct wyo_seat *wyo_seat) {
	struct wyo_seat_pointer_grab *grab = wyo_seat->pointer_state.grab;
	struct wyo_surface *focused_surface = wyo_seat->pointer_state.focused_surface;

	grab->interface->clear_focus(grab);

	if (focused_surface != wyo_seat->pointer_state.focused_surface) {
		reset_buttons(wyo_seat);
	}
}

void wyo_seat_pointer_notify_motion(struct wyo_seat *wyo_seat, uint32_t time,
		double sx, double sy) {
	struct wyo_seat_pointer_grab *grab = wyo_seat->pointer_state.grab;
	grab->interface->motion(grab, time, sx, sy);
}

uint32_t wyo_seat_pointer_notify_button(struct wyo_seat *wyo_seat,
		uint32_t time, uint32_t button, enum wl_pointer_button_state state) {
	struct wyo_seat_pointer_state* pointer_state = &wyo_seat->pointer_state;

	if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
		if (pointer_state->button_count == 0) {
			pointer_state->grab_button = button;
			pointer_state->grab_time = time;
		}
		for (size_t i = 0; i < pointer_state->button_count; i++) {
			struct wyo_seat_pointer_button *pointer_button = &pointer_state->buttons[i];
			if (pointer_button->button == button) {
				++pointer_button->n_pressed;
				return 0;
			}
		}
		if (pointer_state->button_count == WYO_POINTER_BUTTONS_CAP) {
			return 0;
		}
		pointer_state->buttons[pointer_state->button_count++] = (struct wyo_seat_pointer_button){
			.button = button,
			.n_pressed = 1,
		};
	} else {
		bool found = false;
		for (size_t i = 0; i < pointer_state->button_count; i++) {
			struct wyo_seat_pointer_button *pointer_button = &pointer_state->buttons[i];
			if (pointer_button->button == button) {
				if (--pointer_button->n_pressed > 0) {
					return 0;
				}
				*pointer_button = pointer_state->buttons[--pointer_state->button_count];
				found = true;
				break;
			}
		}
		if (!found) {
			return 0;
		}
	}

	struct wyo_seat_pointer_grab *grab = pointer_state->grab;
	uint32_t serial = grab->interface->button(grab, time, button, state);

	if (serial && pointer_state->button_count == 1 &&
			state == WL_POINTER_BUTTON_STATE_PRESSED) {
		pointer_state->grab_serial = serial;
	}

	return serial;
}

void wyo_seat_pointer_notify_axis(struct wyo_seat *wyo_seat, uint32_t time,
		enum wl_pointer_axis orientation, double value,
		int32_t value_discrete, enum wl_pointer_axis_source source,
		enum wl_pointer_axis_relative_direction relative_direction) {
	struct wyo_seat_pointer_grab *grab = wyo_seat->pointer_state.grab;
	grab->interface->axis(grab, time, orientation, value, value_discrete,
		source, relative_direction);
}

void wyo_seat_pointer_notify_frame(struct wyo_seat *wyo_seat) {
	struct wyo_seat_pointer_grab *grab = wyo_seat->pointer_state.grab;
	if (grab->interface->frame) {
		grab->interface->frame(grab);
	}
}

bool wyo_seat_pointer_has_grab(struct wyo_seat *seat) {
	return seat->pointer_state.grab->interface != &default_pointer_grab_impl;
}

void seat_client_create_pointer(struct wyo_seat_client *seat_client,
		uint32_t version, uint32_t id) {
	struct wl_resource *resource = wl_resource_create(seat_client->client,
		&wl_pointer_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(seat_client->client);
		return;
	}
	wl_resource_set_implementation(resource, &pointer_impl, seat_client,
		&pointer_handle_resource_destroy);
	wl_list_insert(&seat_client->pointers, wl_resource_get_link(resource));

	if ((seat_client->seat->capabilities & WL_SEAT_CAPABILITY_POINTER) == 0) {
		wl_resource_set_user_data(resource, NULL);
		return;
	}

	struct wyo_seat_client *focused_client =
		seat_client->seat->pointer_state.focused_client;
	struct wyo_surface *focused_surface =
		seat_client->seat->pointer_state.focused_surface;

	// Send an enter event if there is a focused client/surface stored
	if (focused_client == seat_client && focused_surface != NULL) {
		double sx = seat_client->seat->pointer_state.sx;
		double sy = seat_client->seat->pointer_state.sy;

		uint32_t serial = wyo_seat_client_next_serial(focused_client);
		struct wl_resource *resource;
		wl_resource_for_each(resource, &focused_client->pointers) {
			if (wl_resource_get_id(resource) == id) {
				if (wyo_seat_client_from_pointer_resource(resource) == NULL) {
					continue;
				}

				wl_pointer_send_enter(resource, serial, focused_surface->resource,
					wl_fixed_from_double(sx), wl_fixed_from_double(sy));
				pointer_send_frame(resource);
			}
		}
	}
}

void seat_client_create_inert_pointer(struct wl_client *client,
		uint32_t version, uint32_t id) {
	struct wl_resource *resource =
		wl_resource_create(client, &wl_pointer_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &pointer_impl, NULL, NULL);
}

void seat_client_destroy_pointer(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
	wl_list_init(wl_resource_get_link(resource));
	wl_resource_set_user_data(resource, NULL);
}

bool wyo_seat_validate_pointer_grab_serial(struct wyo_seat *seat,
		struct wyo_surface *origin, uint32_t serial) {
	if (seat->pointer_state.button_count != 1 ||
			seat->pointer_state.grab_serial != serial) {
		fprintf(stderr, "Pointer grab serial validation failed: "
			"button_count=%zu grab_serial=%"PRIu32" (got %"PRIu32")",
			seat->pointer_state.button_count,
			seat->pointer_state.grab_serial, serial);
		return false;
	}

	if (origin != NULL && seat->pointer_state.focused_surface != origin) {
		fprintf(stderr, "Pointer grab serial validation failed: "
			"invalid origin surface");
		return false;
	}

	return true;
}

static uint32_t default_touch_down(struct wyo_seat_touch_grab *grab,
		uint32_t time, struct wyo_touch_point *point) {
	return wyo_seat_touch_send_down(grab->seat, point->surface, time,
			point->touch_id, point->sx, point->sy);
}

static uint32_t default_touch_up(struct wyo_seat_touch_grab *grab, uint32_t time,
		struct wyo_touch_point *point) {
	return wyo_seat_touch_send_up(grab->seat, time, point->touch_id);
}

static void default_touch_motion(struct wyo_seat_touch_grab *grab,
		uint32_t time, struct wyo_touch_point *point) {
	if (!point->focus_surface || point->focus_surface == point->surface) {
		wyo_seat_touch_send_motion(grab->seat, time, point->touch_id, point->sx,
			point->sy);
	}
}

static void default_touch_enter(struct wyo_seat_touch_grab *grab,
		uint32_t time, struct wyo_touch_point *point) {
	// not handled by default
}

static void default_touch_frame(struct wyo_seat_touch_grab *grab) {
	wyo_seat_touch_send_frame(grab->seat);
}

static void default_touch_cancel(struct wyo_seat_touch_grab *grab) {
	// cannot be cancelled
}

static void default_touch_wl_cancel(struct wyo_seat_touch_grab *grab,
		struct wyo_seat_client *seat_client) {
	wyo_seat_touch_send_cancel(grab->seat, seat_client);
}

static void default_touch_clear_focus(struct wyo_seat_touch_grab *grab, uint32_t time_msec,
		struct wyo_touch_point *point) {
	wyo_seat_touch_point_clear_focus(grab->seat, time_msec, point->touch_id);
}


const struct wyo_touch_grab_interface default_touch_grab_impl = {
	.down = default_touch_down,
	.up = default_touch_up,
	.motion = default_touch_motion,
	.enter = default_touch_enter,
	.frame = default_touch_frame,
	.cancel = default_touch_cancel,
	.wl_cancel = default_touch_wl_cancel,
	.clear_focus = default_touch_clear_focus,
};


static void touch_release(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wl_touch_interface touch_impl = {
	.release = touch_release,
};

static void touch_handle_resource_destroy(struct wl_resource *resource) {
	seat_client_destroy_touch(resource);
}

static struct wyo_seat_client *seat_client_from_touch_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wl_touch_interface,
		&touch_impl));
	return wl_resource_get_user_data(resource);
}


void wyo_seat_touch_start_grab(struct wyo_seat *wyo_seat,
		struct wyo_seat_touch_grab *grab) {
	grab->seat = wyo_seat;
	wyo_seat->touch_state.grab = grab;

	wl_signal_emit_mutable(&wyo_seat->events.touch_grab_begin, grab);
}

void wyo_seat_touch_end_grab(struct wyo_seat *wyo_seat) {
	struct wyo_seat_touch_grab *grab = wyo_seat->touch_state.grab;

	if (grab != wyo_seat->touch_state.default_grab) {
		wyo_seat->touch_state.grab = wyo_seat->touch_state.default_grab;
		wl_signal_emit_mutable(&wyo_seat->events.touch_grab_end, grab);
		if (grab->interface->cancel) {
			grab->interface->cancel(grab);
		}
	}
}

static void touch_point_clear_focus(struct wyo_touch_point *point) {
	if (point->focus_surface) {
		wl_list_remove(&point->focus_surface_destroy.link);
		point->focus_client = NULL;
		point->focus_surface = NULL;
	}
}

static void touch_point_destroy(struct wyo_touch_point *point) {
	wl_signal_emit_mutable(&point->events.destroy, point);

	assert(wl_list_empty(&point->events.destroy.listener_list));

	touch_point_clear_focus(point);
	wl_list_remove(&point->surface_destroy.link);
	wl_list_remove(&point->client_destroy.link);
	wl_list_remove(&point->link);
	free(point);
}

static void touch_point_handle_surface_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_touch_point *point =
		wl_container_of(listener, point, surface_destroy);
	// Touch point itself is destroyed on up event
	point->surface = NULL;
	wl_list_remove(&point->surface_destroy.link);
	wl_list_init(&point->surface_destroy.link);
}

static void touch_point_handle_client_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_touch_point *point =
		wl_container_of(listener, point, client_destroy);
	touch_point_destroy(point);
}

static struct wyo_touch_point *touch_point_create(
		struct wyo_seat *seat, int32_t touch_id,
		struct wyo_surface *surface, double sx, double sy) {
	struct wl_client *wl_client = wl_resource_get_client(surface->resource);
	struct wyo_seat_client *client =
		wyo_seat_client_for_wl_client(seat, wl_client);

	if (client == NULL || wl_list_empty(&client->touches)) {
		// touch points are not valid without a connected client with touch
		return NULL;
	}

	struct wyo_touch_point *point = calloc(1, sizeof(*point));
	if (!point) {
		return NULL;
	}

	point->touch_id = touch_id;
	point->surface = surface;
	point->client = client;

	point->sx = sx;
	point->sy = sy;

	wl_signal_init(&point->events.destroy);

	wl_signal_add(&surface->events.destroy, &point->surface_destroy);
	point->surface_destroy.notify = touch_point_handle_surface_destroy;
	wl_signal_add(&client->events.destroy, &point->client_destroy);
	point->client_destroy.notify = touch_point_handle_client_destroy;
	wl_list_insert(&seat->touch_state.touch_points, &point->link);

	return point;
}

struct wyo_touch_point *wyo_seat_touch_get_point(
		struct wyo_seat *seat, int32_t touch_id) {
	struct wyo_touch_point *point = NULL;
	wl_list_for_each(point, &seat->touch_state.touch_points, link) {
		if (point->touch_id == touch_id) {
			return point;
		}
	}

	return NULL;
}

uint32_t wyo_seat_touch_notify_down(struct wyo_seat *seat,
		struct wyo_surface *surface, uint32_t time, int32_t touch_id, double sx,
		double sy) {
	ext_idle_activity(seat);
	struct wyo_seat_touch_grab *grab = seat->touch_state.grab;
	struct wyo_touch_point *point =
		touch_point_create(seat, touch_id, surface, sx, sy);
	if (!point) {
		fprintf(stderr, "could not create touch point");
		return 0;
	}

	uint32_t serial = grab->interface->down(grab, time, point);

	if (!serial) {
		touch_point_destroy(point);
		return 0;
	}

	if (serial && wyo_seat_touch_num_points(seat) == 1) {
		seat->touch_state.grab_serial = serial;
		seat->touch_state.grab_id = touch_id;
	}

	return serial;
}

uint32_t wyo_seat_touch_notify_up(struct wyo_seat *seat, uint32_t time,
		int32_t touch_id) {
	struct wyo_seat_touch_grab *grab = seat->touch_state.grab;
	struct wyo_touch_point *point = wyo_seat_touch_get_point(seat, touch_id);
	if (!point) {
		return 0;
	}

	uint32_t serial = grab->interface->up(grab, time, point);

	touch_point_destroy(point);
	return serial;
}

void wyo_seat_touch_notify_motion(struct wyo_seat *seat, uint32_t time,
		int32_t touch_id, double sx, double sy) {
	ext_idle_activity(seat);
	struct wyo_seat_touch_grab *grab = seat->touch_state.grab;
	struct wyo_touch_point *point = wyo_seat_touch_get_point(seat, touch_id);
	if (!point) {
		return;
	}

	point->sx = sx;
	point->sy = sy;

	grab->interface->motion(grab, time, point);
}

void wyo_seat_touch_notify_frame(struct wyo_seat *seat) {
	struct wyo_seat_touch_grab *grab = seat->touch_state.grab;
	if (grab->interface->frame) {
		grab->interface->frame(grab);
	}
}

void wyo_seat_touch_notify_cancel(struct wyo_seat *seat,
		struct wyo_seat_client *seat_client) {
	struct wyo_seat_touch_grab *grab = seat->touch_state.grab;
	if (grab->interface->wl_cancel) {
		grab->interface->wl_cancel(grab, seat_client);
	}

	struct wyo_touch_point *point, *tmp;
	wl_list_for_each_safe(point, tmp, &seat->touch_state.touch_points, link) {
		if (point->client == seat_client) {
			touch_point_destroy(point);
		}
	}
}

void wyo_seat_touch_notify_clear_focus(struct wyo_seat *seat,
		uint32_t time, int32_t touch_id) {
	struct wyo_seat_touch_grab *grab = seat->touch_state.grab;
	struct wyo_touch_point *point = wyo_seat_touch_get_point(seat, touch_id);
	if (!point) {
		return;
	}

	if (grab->interface->clear_focus) {
		grab->interface->clear_focus(grab, time, point);
	}
}

static void handle_point_focus_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_touch_point *point =
		wl_container_of(listener, point, focus_surface_destroy);
	touch_point_clear_focus(point);
}

static void touch_point_set_focus(struct wyo_touch_point *point,
		struct wyo_surface *surface, double sx, double sy) {
	if (point->focus_surface == surface) {
		return;
	}

	touch_point_clear_focus(point);

	if (surface && surface->resource) {
		struct wyo_seat_client *client =
			wyo_seat_client_for_wl_client(point->client->seat,
				wl_resource_get_client(surface->resource));

		if (client && !wl_list_empty(&client->touches)) {
			wl_signal_add(&surface->events.destroy, &point->focus_surface_destroy);
			point->focus_surface_destroy.notify = handle_point_focus_destroy;
			point->focus_surface = surface;
			point->focus_client = client;
			point->sx = sx;
			point->sy = sy;
		}
	}
}

void wyo_seat_touch_point_focus(struct wyo_seat *seat,
		struct wyo_surface *surface, uint32_t time, int32_t touch_id, double sx,
		double sy) {
	assert(surface);
	struct wyo_touch_point *point = wyo_seat_touch_get_point(seat, touch_id);
	if (!point) {
		fprintf(stderr, "got touch point focus for unknown touch point");
		return;
	}
	struct wyo_surface *focus = point->focus_surface;
	touch_point_set_focus(point, surface, sx, sy);

	if (focus != point->focus_surface) {
		struct wyo_seat_touch_grab *grab = seat->touch_state.grab;
		grab->interface->enter(grab, time, point);
	}
}

void wyo_seat_touch_point_clear_focus(struct wyo_seat *seat, uint32_t time,
		int32_t touch_id) {
	struct wyo_touch_point *point = wyo_seat_touch_get_point(seat, touch_id);
	if (!point) {
		fprintf(stderr, "got touch point focus for unknown touch point");
		return;
	}

	touch_point_clear_focus(point);
}

uint32_t wyo_seat_touch_send_down(struct wyo_seat *seat,
		struct wyo_surface *surface, uint32_t time, int32_t touch_id, double sx,
		double sy) {
	struct wyo_touch_point *point = wyo_seat_touch_get_point(seat, touch_id);
	if (!point) {
		fprintf(stderr, "got touch down for unknown touch point");
		return 0;
	}

	uint32_t serial = wyo_seat_client_next_serial(point->client);
	struct wl_resource *resource;
	wl_resource_for_each(resource, &point->client->touches) {
		if (seat_client_from_touch_resource(resource) == NULL) {
			continue;
		}
		wl_touch_send_down(resource, serial, time, surface->resource,
			touch_id, wl_fixed_from_double(sx), wl_fixed_from_double(sy));
	}

	point->client->needs_touch_frame = true;

	return serial;
}

uint32_t wyo_seat_touch_send_up(struct wyo_seat *seat, uint32_t time, int32_t touch_id) {
	struct wyo_touch_point *point = wyo_seat_touch_get_point(seat, touch_id);
	if (!point) {
		fprintf(stderr, "got touch up for unknown touch point");
		return 0;
	}

	uint32_t serial = wyo_seat_client_next_serial(point->client);
	struct wl_resource *resource;
	wl_resource_for_each(resource, &point->client->touches) {
		if (seat_client_from_touch_resource(resource) == NULL) {
			continue;
		}
		wl_touch_send_up(resource, serial, time, touch_id);
	}

	point->client->needs_touch_frame = true;
	return serial;
}

void wyo_seat_touch_send_motion(struct wyo_seat *seat, uint32_t time, int32_t touch_id,
		double sx, double sy) {
	struct wyo_touch_point *point = wyo_seat_touch_get_point(seat, touch_id);
	if (!point) {
		fprintf(stderr, "got touch motion for unknown touch point");
		return;
	}

	struct wl_resource *resource;
	wl_resource_for_each(resource, &point->client->touches) {
		if (seat_client_from_touch_resource(resource) == NULL) {
			continue;
		}
		wl_touch_send_motion(resource, time, touch_id, wl_fixed_from_double(sx),
			wl_fixed_from_double(sy));
	}

	point->client->needs_touch_frame = true;
}

void wyo_seat_touch_send_frame(struct wyo_seat *seat) {
	struct wyo_seat_client *seat_client;
	wl_list_for_each(seat_client, &seat->clients, link) {
		if (!seat_client->needs_touch_frame) {
			continue;
		}

		struct wl_resource *resource;
		wl_resource_for_each(resource, &seat_client->touches) {
			wl_touch_send_frame(resource);
		}
		seat_client->needs_touch_frame = false;
	}
}

void wyo_seat_touch_send_cancel(struct wyo_seat *seat,
		struct wyo_seat_client *seat_client) {
	struct wl_resource *resource;
	wl_resource_for_each(resource, &seat_client->touches) {
		if (seat_client_from_touch_resource(resource) == NULL) {
			continue;
		}
		wl_touch_send_cancel(resource);
	}
}

int wyo_seat_touch_num_points(struct wyo_seat *seat) {
	return wl_list_length(&seat->touch_state.touch_points);
}

bool wyo_seat_touch_has_grab(struct wyo_seat *seat) {
	return seat->touch_state.grab->interface != &default_touch_grab_impl;
}


void seat_client_create_touch(struct wyo_seat_client *seat_client,
		uint32_t version, uint32_t id) {
	struct wl_resource *resource = wl_resource_create(seat_client->client,
		&wl_touch_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(seat_client->client);
		return;
	}
	wl_resource_set_implementation(resource, &touch_impl, seat_client,
		&touch_handle_resource_destroy);
	wl_list_insert(&seat_client->touches, wl_resource_get_link(resource));

	if ((seat_client->seat->capabilities & WL_SEAT_CAPABILITY_TOUCH) == 0) {
		wl_resource_set_user_data(resource, NULL);
	}
}

void seat_client_create_inert_touch(struct wl_client *client, uint32_t version,
		uint32_t id) {
	struct wl_resource *resource =
		wl_resource_create(client, &wl_touch_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &touch_impl, NULL, NULL);
}

void seat_client_destroy_touch(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
	wl_list_init(wl_resource_get_link(resource));
	wl_resource_set_user_data(resource, NULL);
}

bool wyo_seat_validate_touch_grab_serial(struct wyo_seat *seat,
		struct wyo_surface *origin, uint32_t serial,
		struct wyo_touch_point **point_ptr) {
	if (wyo_seat_touch_num_points(seat) != 1 ||
			seat->touch_state.grab_serial != serial) {
		fprintf(stderr, "Touch grab serial validation failed: "
			"num_points=%d grab_serial=%"PRIu32" (got %"PRIu32")",
			wyo_seat_touch_num_points(seat),
			seat->touch_state.grab_serial, serial);
		return false;
	}

	struct wyo_touch_point *point;
	wl_list_for_each(point, &seat->touch_state.touch_points, link) {
		if (origin == NULL || point->surface == origin) {
			if (point_ptr != NULL) {
				*point_ptr = point;
			}
			return true;
		}
	}

	fprintf(stderr, "Touch grab serial validation failed: "
		"invalid origin surface");
	return false;
}

bool wyo_surface_accepts_touch(struct wyo_surface *surface, struct wyo_seat *wyo_seat) {
	struct wl_client *client = wl_resource_get_client(surface->resource);
	struct wyo_seat_client *seat_client = wyo_seat_client_for_wl_client(wyo_seat, client);
	if (!seat_client) {
		return false;
	}
	return !wl_list_empty(&seat_client->touches);
}

#pragma GCC diagnostic pop

/* Data device, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define DATA_DEVICE_MANAGER_VERSION 3

static const struct wl_data_device_interface data_device_impl;

struct wyo_seat_client *seat_client_from_data_device_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wl_data_device_interface,
		&data_device_impl));
	return wl_resource_get_user_data(resource);
}

static void data_device_set_selection(struct wl_client *client,
		struct wl_resource *device_resource,
		struct wl_resource *source_resource, uint32_t serial) {
	struct wyo_seat_client *seat_client =
		seat_client_from_data_device_resource(device_resource);
	if (seat_client == NULL) {
		return;
	}

	struct wlr_client_data_source *source = NULL;
	if (source_resource != NULL) {
		source = client_data_source_from_resource(source_resource);
	}

	if (source != NULL) {
		source->finalized = true;
	}

	struct wyo_data_source *wlr_source =
		source != NULL ? &source->source : NULL;
	wyo_seat_request_set_selection(seat_client->seat, seat_client, wlr_source, serial);
}

static void data_device_start_drag(struct wl_client *client,
		struct wl_resource *device_resource,
		struct wl_resource *source_resource,
		struct wl_resource *origin_resource, struct wl_resource *icon_resource,
		uint32_t serial) {
	struct wyo_seat_client *seat_client =
		seat_client_from_data_device_resource(device_resource);
	if (seat_client == NULL) {
		return;
	}

	struct wyo_surface *origin = wyo_surface_from_resource(origin_resource);

	struct wlr_client_data_source *source = NULL;
	if (source_resource != NULL) {
		source = client_data_source_from_resource(source_resource);
	}

	struct wyo_surface *icon = NULL;
	if (icon_resource) {
		icon = wyo_surface_from_resource(icon_resource);
		if (!wyo_surface_set_role(icon, &drag_icon_surface_role,
				icon_resource, WL_DATA_DEVICE_ERROR_ROLE)) {
			return;
		}
	}

	struct wyo_data_source *wlr_source =
		source != NULL ? &source->source : NULL;
	struct wyo_drag *drag = wyo_drag_create(seat_client, wlr_source, icon);
	if (drag == NULL) {
		wl_resource_post_no_memory(device_resource);
		return;
	}

	if (source != NULL) {
		source->finalized = true;
	}

	wyo_seat_request_start_drag(seat_client->seat, drag, origin, serial);
}

static void data_device_release(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wl_data_device_interface data_device_impl = {
	.start_drag = data_device_start_drag,
	.set_selection = data_device_set_selection,
	.release = data_device_release,
};

static void data_device_handle_resource_destroy(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
	wl_list_init(wl_resource_get_link(resource));
}

static void device_resource_send_selection(struct wl_resource *device_resource) {
	struct wyo_seat_client *seat_client =
		seat_client_from_data_device_resource(device_resource);
	assert(seat_client != NULL);

	struct wyo_data_source *source = seat_client->seat->selection_source;
	if (source != NULL) {
		struct wyo_data_offer *offer = data_offer_create(device_resource,
			source, WLR_DATA_OFFER_SELECTION);
		if (offer == NULL) {
			wl_client_post_no_memory(seat_client->client);
			return;
		}

		wl_data_device_send_selection(device_resource, offer->resource);
	} else {
		wl_data_device_send_selection(device_resource, NULL);
	}
}

void seat_client_send_selection(struct wyo_seat_client *seat_client) {
	struct wyo_data_source *source = seat_client->seat->selection_source;
	if (source != NULL) {
		source->accepted = false;
	}

	// Make all current offers inert
	struct wyo_data_offer *offer, *tmp;
	wl_list_for_each_safe(offer, tmp,
			&seat_client->seat->selection_offers, link) {
		data_offer_destroy(offer);
	}

	struct wl_resource *device_resource;
	wl_resource_for_each(device_resource, &seat_client->data_devices) {
		device_resource_send_selection(device_resource);
	}
}

void wyo_seat_request_set_selection(struct wyo_seat *seat,
		struct wyo_seat_client *client,
		struct wyo_data_source *source, uint32_t serial) {
	if (client && !wyo_seat_client_validate_event_serial(client, serial)) {
		fprintf(stderr, "Rejecting set_selection request, "
			"serial %"PRIu32" was never given to client", serial);
		return;
	}

	if (seat->selection_source &&
			serial - seat->selection_serial > UINT32_MAX / 2) {
		fprintf(stderr, "Rejecting set_selection request, serial indicates superseded "
			"(%"PRIu32" < %"PRIu32")", serial, seat->selection_serial);
		return;
	}

	struct wyo_seat_request_set_selection_event event = {
		.source = source,
		.serial = serial,
	};
	wl_signal_emit_mutable(&seat->events.request_set_selection, &event);
}

static void seat_handle_selection_source_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_seat *seat =
		wl_container_of(listener, seat, selection_source_destroy);

	wl_list_remove(&seat->selection_source_destroy.link);
	seat->selection_source = NULL;

	struct wyo_seat_client *focused_client =
		seat->keyboard_state.focused_client;
	if (focused_client != NULL) {
		seat_client_send_selection(focused_client);
	}

	wl_signal_emit_mutable(&seat->events.set_selection, seat);
}

void wyo_seat_set_selection(struct wyo_seat *seat,
		struct wyo_data_source *source, uint32_t serial) {
	if (seat->selection_source == source) {
		seat->selection_serial = serial;
		return;
	}

	if (seat->selection_source) {
		wl_list_remove(&seat->selection_source_destroy.link);
		wyo_data_source_destroy(seat->selection_source);
		seat->selection_source = NULL;
	}

	seat->selection_source = source;
	seat->selection_serial = serial;

	if (source) {
		seat->selection_source_destroy.notify =
			seat_handle_selection_source_destroy;
		wl_signal_add(&source->events.destroy,
			&seat->selection_source_destroy);
	}

	struct wyo_seat_client *focused_client =
		seat->keyboard_state.focused_client;
	if (focused_client) {
		seat_client_send_selection(focused_client);
	}

	wl_signal_emit_mutable(&seat->events.set_selection, seat);
}


static const struct wl_data_device_manager_interface data_device_manager_impl;

static struct wyo_data_device_manager *data_device_manager_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wl_data_device_manager_interface,
		&data_device_manager_impl));
	return wl_resource_get_user_data(resource);
}

static void data_device_manager_get_data_device(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id,
		struct wl_resource *seat_resource) {
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_resource(seat_resource);

	uint32_t version = wl_resource_get_version(manager_resource);
	struct wl_resource *resource = wl_resource_create(client,
		&wl_data_device_interface, version, id);
	if (resource == NULL) {
		wl_resource_post_no_memory(manager_resource);
		return;
	}
	wl_resource_set_implementation(resource, &data_device_impl, seat_client,
		data_device_handle_resource_destroy);
	if (seat_client == NULL) {
		wl_list_init(wl_resource_get_link(resource));
		return;
	}
	wl_list_insert(&seat_client->data_devices, wl_resource_get_link(resource));

	struct wyo_seat_client *focused_client =
		seat_client->seat->keyboard_state.focused_client;
	if (focused_client == seat_client) {
		device_resource_send_selection(resource);
	}
}

static void data_device_manager_create_data_source(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id) {
	struct wyo_data_device_manager *manager =
		data_device_manager_from_resource(manager_resource);

	client_data_source_create(client, wl_resource_get_version(manager_resource),
		id, &manager->data_sources);
}

static const struct wl_data_device_manager_interface
		data_device_manager_impl = {
	.create_data_source = data_device_manager_create_data_source,
	.get_data_device = data_device_manager_get_data_device,
};

static void data_device_manager_bind(struct wl_client *client,
		void *data, uint32_t version, uint32_t id) {
	struct wyo_data_device_manager *manager = data;

	struct wl_resource *resource = wl_resource_create(client,
		&wl_data_device_manager_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &data_device_manager_impl,
		manager, NULL);
}

static void ihd_destroy_s5(struct wl_listener *listener, void *data) {
	struct wyo_data_device_manager *manager =
		wl_container_of(listener, manager, display_destroy);
	wl_signal_emit_mutable(&manager->events.destroy, manager);

	assert(wl_list_empty(&manager->events.destroy.listener_list));

	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

struct wyo_data_device_manager *wyo_data_device_manager_create(
		struct wl_display *display) {
	struct wyo_data_device_manager *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		fprintf(stderr, "could not create data device manager");
		return NULL;
	}

	wl_list_init(&manager->data_sources);
	wl_signal_init(&manager->events.destroy);

	manager->global =
		wl_global_create(display, &wl_data_device_manager_interface,
			DATA_DEVICE_MANAGER_VERSION, manager, data_device_manager_bind);
	if (!manager->global) {
		fprintf(stderr, "could not create data device manager wl_global");
		free(manager);
		return NULL;
	}

	manager->display_destroy.notify = ihd_destroy_s5;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

void wyo_data_source_init(struct wyo_data_source *source,
		const struct wyo_data_source_impl *impl) {
	assert(impl->send);

	*source = (struct wyo_data_source){
		.impl = impl,
		.actions = -1,
	};
	wl_array_init(&source->mime_types);
	wl_signal_init(&source->events.destroy);
}

void wyo_data_source_send(struct wyo_data_source *source, const char *mime_type,
		int32_t fd) {
	source->impl->send(source, mime_type, fd);
}

void wyo_data_source_accept(struct wyo_data_source *source, uint32_t serial,
		const char *mime_type) {
	source->accepted = (mime_type != NULL);
	if (source->impl->accept) {
		source->impl->accept(source, serial, mime_type);
	}
}

void wyo_data_source_destroy(struct wyo_data_source *source) {
	if (source == NULL) {
		return;
	}

	wl_signal_emit_mutable(&source->events.destroy, source);

	assert(wl_list_empty(&source->events.destroy.listener_list));

	char **p;
	wl_array_for_each(p, &source->mime_types) {
		free(*p);
	}
	wl_array_release(&source->mime_types);

	if (source->impl->destroy) {
		source->impl->destroy(source);
	} else {
		free(source);
	}
}

void wyo_data_source_dnd_drop(struct wyo_data_source *source) {
	if (source->impl->dnd_drop) {
		source->impl->dnd_drop(source);
	}
}

void wyo_data_source_dnd_finish(struct wyo_data_source *source) {
	if (source->impl->dnd_finish) {
		source->impl->dnd_finish(source);
	}
}

void wyo_data_source_dnd_action(struct wyo_data_source *source,
		enum wl_data_device_manager_dnd_action action) {
	source->current_dnd_action = action;
	if (source->impl->dnd_action) {
		source->impl->dnd_action(source, action);
	}
}


static const struct wl_data_source_interface data_source_impl;

struct wlr_client_data_source *client_data_source_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wl_data_source_interface,
		&data_source_impl));
	return wl_resource_get_user_data(resource);
}

static void client_data_source_accept(struct wyo_data_source *wlr_source,
	uint32_t serial, const char *mime_type);

static struct wlr_client_data_source *client_data_source_from_wlr_data_source(
		struct wyo_data_source *wlr_source) {
	assert(wlr_source->impl->accept == client_data_source_accept);
	struct wlr_client_data_source *source = wl_container_of(wlr_source, source, source);
	return source;
}

static void client_data_source_accept(struct wyo_data_source *wlr_source,
		uint32_t serial, const char *mime_type) {
	struct wlr_client_data_source *source =
		client_data_source_from_wlr_data_source(wlr_source);
	wl_data_source_send_target(source->resource, mime_type);
}

static void client_data_source_send(struct wyo_data_source *wlr_source,
		const char *mime_type, int32_t fd) {
	struct wlr_client_data_source *source =
		client_data_source_from_wlr_data_source(wlr_source);
	wl_data_source_send_send(source->resource, mime_type, fd);
	close(fd);
}

static void client_data_source_destroy(struct wyo_data_source *wlr_source) {
	struct wlr_client_data_source *source =
		client_data_source_from_wlr_data_source(wlr_source);
	wl_data_source_send_cancelled(source->resource);
	wl_resource_set_user_data(source->resource, NULL);
	free(source);
}

static void client_data_source_dnd_drop(struct wyo_data_source *wlr_source) {
	struct wlr_client_data_source *source =
		client_data_source_from_wlr_data_source(wlr_source);
	assert(wl_resource_get_version(source->resource) >=
		WL_DATA_SOURCE_DND_DROP_PERFORMED_SINCE_VERSION);
	wl_data_source_send_dnd_drop_performed(source->resource);
}

static void client_data_source_dnd_finish(struct wyo_data_source *wlr_source) {
	struct wlr_client_data_source *source =
		client_data_source_from_wlr_data_source(wlr_source);
	assert(wl_resource_get_version(source->resource) >=
		WL_DATA_SOURCE_DND_FINISHED_SINCE_VERSION);
	wl_data_source_send_dnd_finished(source->resource);
}

static void client_data_source_dnd_action(struct wyo_data_source *wlr_source,
		enum wl_data_device_manager_dnd_action action) {
	struct wlr_client_data_source *source =
		client_data_source_from_wlr_data_source(wlr_source);
	assert(wl_resource_get_version(source->resource) >=
		WL_DATA_SOURCE_ACTION_SINCE_VERSION);
	wl_data_source_send_action(source->resource, action);
}

static void data_source_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void data_source_set_actions(struct wl_client *client,
		struct wl_resource *resource, uint32_t dnd_actions) {
	struct wlr_client_data_source *source =
		client_data_source_from_resource(resource);
	if (source == NULL) {
		return;
	}

	if (source->source.actions >= 0) {
		wl_resource_post_error(source->resource,
			WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK,
			"cannot set actions more than once");
		return;
	}

	if (dnd_actions & ~DATA_DEVICE_ALL_ACTIONS) {
		wl_resource_post_error(source->resource,
			WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK,
			"invalid action mask %x", dnd_actions);
		return;
	}

	if (source->finalized) {
		wl_resource_post_error(source->resource,
			WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK,
			"invalid action change after wl_data_device.start_drag");
		return;
	}

	source->source.actions = dnd_actions;
}

static void data_source_offer(struct wl_client *client,
		struct wl_resource *resource, const char *mime_type) {
	struct wlr_client_data_source *source =
		client_data_source_from_resource(resource);
	if (source == NULL) {
		return;
	}
	if (source->finalized) {
		fprintf(stderr, "Offering additional MIME type after "
			"wl_data_device.set_selection");
	}

	const char **mime_type_ptr;
	wl_array_for_each(mime_type_ptr, &source->source.mime_types) {
		if (strcmp(*mime_type_ptr, mime_type) == 0) {
			fprintf(stderr, "Ignoring duplicate MIME type offer %s",
				mime_type);
			return;
		}
	}

	char *dup_mime_type = strdup(mime_type);
	if (dup_mime_type == NULL) {
		wl_resource_post_no_memory(resource);
		return;
	}

	char **p = wl_array_add(&source->source.mime_types, sizeof(*p));
	if (p == NULL) {
		free(dup_mime_type);
		wl_resource_post_no_memory(resource);
		return;
	}

	*p = dup_mime_type;
}

static const struct wl_data_source_interface data_source_impl = {
	.destroy = data_source_destroy,
	.offer = data_source_offer,
	.set_actions = data_source_set_actions,
};

static void data_source_handle_resource_destroy(struct wl_resource *resource) {
	struct wlr_client_data_source *source =
		client_data_source_from_resource(resource);
	if (source != NULL) {
		wyo_data_source_destroy(&source->source);
	}
	wl_list_remove(wl_resource_get_link(resource));
}

struct wlr_client_data_source *client_data_source_create(
		struct wl_client *client, uint32_t version, uint32_t id,
		struct wl_list *resource_list) {
	struct wlr_client_data_source *source = calloc(1, sizeof(*source));
	if (source == NULL) {
		return NULL;
	}

	source->resource = wl_resource_create(client, &wl_data_source_interface,
		version, id);
	if (source->resource == NULL) {
		wl_resource_post_no_memory(source->resource);
		free(source);
		return NULL;
	}
	wl_resource_set_implementation(source->resource, &data_source_impl,
		source, data_source_handle_resource_destroy);
	wl_list_insert(resource_list, wl_resource_get_link(source->resource));

	source->impl.accept = client_data_source_accept;
	source->impl.send = client_data_source_send;
	source->impl.destroy = client_data_source_destroy;

	if (wl_resource_get_version(source->resource) >=
			WL_DATA_SOURCE_DND_DROP_PERFORMED_SINCE_VERSION) {
		source->impl.dnd_drop = client_data_source_dnd_drop;
	}
	if (wl_resource_get_version(source->resource) >=
			WL_DATA_SOURCE_DND_FINISHED_SINCE_VERSION) {
		source->impl.dnd_finish = client_data_source_dnd_finish;
	}
	if (wl_resource_get_version(source->resource) >=
			WL_DATA_SOURCE_ACTION_SINCE_VERSION) {
		source->impl.dnd_action = client_data_source_dnd_action;
	}

	wyo_data_source_init(&source->source, &source->impl);
	return source;
}

#undef _POSIX_C_SOURCE
#define _XOPEN_SOURCE 700 // for ffs()
#include <assert.h>
#include <stdlib.h>
#include <strings.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>

static const struct wl_data_offer_interface data_offer_impl;
static const struct ext_data_control_offer_v1_interface ext_data_control_offer_impl;

static struct wyo_data_offer *data_offer_from_resource(
		struct wl_resource *resource) {
	if (wl_resource_instance_of(resource, &wl_data_offer_interface,
			&data_offer_impl) ||
			wl_resource_instance_of(resource,
				&ext_data_control_offer_v1_interface,
				&ext_data_control_offer_impl)) {
		return wl_resource_get_user_data(resource);
	}
	assert(0 && "data_offer_from_resource: unknown resource type");
	return NULL;
}

static uint32_t data_offer_choose_action(struct wyo_data_offer *offer) {
	uint32_t offer_actions, preferred_action = 0;
	if (wl_resource_get_version(offer->resource) >=
			WL_DATA_OFFER_ACTION_SINCE_VERSION) {
		offer_actions = offer->actions;
		preferred_action = offer->preferred_action;
	} else {
		offer_actions = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
	}

	uint32_t source_actions;
	if (offer->source->actions >= 0) {
		source_actions = offer->source->actions;
	} else {
		source_actions = WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY;
	}

	uint32_t available_actions = offer_actions & source_actions;
	if (!available_actions) {
		return WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
	}

	if (offer->source->compositor_action & available_actions) {
		return offer->source->compositor_action;
	}

	// If the dest side has a preferred DnD action, use it
	if ((preferred_action & available_actions) != 0) {
		return preferred_action;
	}

	// Use the first found action, in bit order
	return 1 << (ffs(available_actions) - 1);
}

void data_offer_update_action(struct wyo_data_offer *offer) {
	assert(offer->type == WLR_DATA_OFFER_DRAG);

	uint32_t action = data_offer_choose_action(offer);
	if (offer->source->current_dnd_action == action) {
		return;
	}
	offer->source->current_dnd_action = action;

	if (offer->in_ask) {
		return;
	}

	wyo_data_source_dnd_action(offer->source, action);

	if (wl_resource_get_version(offer->resource) >=
			WL_DATA_OFFER_ACTION_SINCE_VERSION) {
		wl_data_offer_send_action(offer->resource, action);
	}
}

static void data_offer_handle_accept(struct wl_client *client,
		struct wl_resource *resource, uint32_t serial, const char *mime_type) {
	struct wyo_data_offer *offer = data_offer_from_resource(resource);
	if (offer == NULL) {
		return;
	}

	if (offer->type != WLR_DATA_OFFER_DRAG) {
		fprintf(stderr, "Ignoring wl_data_offer.accept request on a "
			"non-drag-and-drop offer");
		return;
	}

	wyo_data_source_accept(offer->source, serial, mime_type);
}

static void data_offer_handle_receive(struct wl_client *client,
		struct wl_resource *resource, const char *mime_type, int32_t fd) {
	struct wyo_data_offer *offer = data_offer_from_resource(resource);
	if (offer == NULL) {
		close(fd);
		return;
	}

	wyo_data_source_send(offer->source, mime_type, fd);
}

static void data_offer_source_dnd_finish(struct wyo_data_offer *offer) {
	struct wyo_data_source *source = offer->source;
	if (source->actions < 0) {
		return;
	}

	if (offer->in_ask) {
		wyo_data_source_dnd_action(source, source->current_dnd_action);
	}

	wyo_data_source_dnd_finish(source);
}

static void data_offer_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void data_offer_handle_finish(struct wl_client *client,
		struct wl_resource *resource) {
	struct wyo_data_offer *offer = data_offer_from_resource(resource);
	if (offer == NULL) {
		return;
	}

	// TODO: also fail while we have a drag-and-drop grab
	if (offer->type != WLR_DATA_OFFER_DRAG) {
		wl_resource_post_error(offer->resource,
			WL_DATA_OFFER_ERROR_INVALID_FINISH, "Offer is not drag-and-drop");
		return;
	}
	if (!offer->source->accepted) {
		wl_resource_post_error(offer->resource,
			WL_DATA_OFFER_ERROR_INVALID_FINISH, "Premature finish request");
		return;
	}
	enum wl_data_device_manager_dnd_action action =
		offer->source->current_dnd_action;
	if (action == WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE ||
			action == WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK) {
		wl_resource_post_error(offer->resource,
			WL_DATA_OFFER_ERROR_INVALID_FINISH,
			"Offer finished with an invalid action");
		return;
	}

	data_offer_source_dnd_finish(offer);
	data_offer_destroy(offer);
}

static void data_offer_handle_set_actions(struct wl_client *client,
		struct wl_resource *resource, uint32_t actions,
		uint32_t preferred_action) {
	struct wyo_data_offer *offer = data_offer_from_resource(resource);
	if (offer == NULL) {
		return;
	}

	if (actions & ~DATA_DEVICE_ALL_ACTIONS) {
		wl_resource_post_error(offer->resource,
			WL_DATA_OFFER_ERROR_INVALID_ACTION_MASK,
			"invalid action mask %x", actions);
		return;
	}

	if (preferred_action && (!(preferred_action & actions) ||
			__builtin_popcount(preferred_action) > 1)) {
		wl_resource_post_error(offer->resource,
			WL_DATA_OFFER_ERROR_INVALID_ACTION,
			"invalid action %x", preferred_action);
		return;
	}

	if (offer->type != WLR_DATA_OFFER_DRAG) {
		wl_resource_post_error(offer->resource,
			WL_DATA_OFFER_ERROR_INVALID_OFFER,
			"set_action can only be sent to drag-and-drop offers");
		return;
	}

	offer->actions = actions;
	offer->preferred_action = preferred_action;

	data_offer_update_action(offer);
}

void data_offer_destroy(struct wyo_data_offer *offer) {
	if (offer == NULL) {
		return;
	}

	wl_list_remove(&offer->source_destroy.link);
	wl_list_remove(&offer->link);

	if (offer->type == WLR_DATA_OFFER_DRAG && offer->source) {
		// If the drag destination has version < 3, wl_data_offer.finish
		// won't be called, so do this here as a safety net, because
		// we still want the version >= 3 drag source to be happy.
		if (wl_resource_get_version(offer->resource) <
				WL_DATA_OFFER_ACTION_SINCE_VERSION) {
			data_offer_source_dnd_finish(offer);
		} else if (offer->source->impl->dnd_finish) {
			wyo_data_source_destroy(offer->source);
		}
	}

	// Make the resource inert
	wl_resource_set_user_data(offer->resource, NULL);

	free(offer);
}

static const struct wl_data_offer_interface data_offer_impl = {
	.accept = data_offer_handle_accept,
	.receive = data_offer_handle_receive,
	.destroy = data_offer_handle_destroy,
	.finish = data_offer_handle_finish,
	.set_actions = data_offer_handle_set_actions,
};

static void data_offer_handle_resource_destroy(struct wl_resource *resource) {
	struct wyo_data_offer *offer = data_offer_from_resource(resource);
	data_offer_destroy(offer);
}

static void data_offer_handle_source_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_data_offer *offer =
		wl_container_of(listener, offer, source_destroy);
	// Prevent data_offer_destroy from destroying the source again
	offer->source = NULL;
	data_offer_destroy(offer);
}

static struct wyo_data_offer *data_offer_create_inner(
		struct wyo_seat_client *seat_client,
		struct wl_resource *device_resource,
		struct wyo_data_source *source, enum wyo_data_offer_type type,
		const struct wl_interface *offer_interface,
		const void *offer_impl,
		wl_resource_destroy_func_t offer_destroy_cb,
		void (*send_data_offer)(struct wl_resource *, struct wl_resource *),
		void (*send_mime)(struct wl_resource *, const char *)) {
	assert(seat_client != NULL);
	assert(source != NULL); // a NULL source means no selection

	struct wyo_data_offer *offer = calloc(1, sizeof(*offer));
	if (offer == NULL) {
		return NULL;
	}
	offer->source = source;
	offer->type = type;

	struct wl_client *client = wl_resource_get_client(device_resource);
	uint32_t version = wl_resource_get_version(device_resource);
	offer->resource =
		wl_resource_create(client, offer_interface, version, 0);
	if (offer->resource == NULL) {
		free(offer);
		return NULL;
	}
	wl_resource_set_implementation(offer->resource, offer_impl, offer,
		offer_destroy_cb);

	switch (type) {
	case WLR_DATA_OFFER_SELECTION:
		wl_list_insert(&seat_client->seat->selection_offers, &offer->link);
		break;
	case WLR_DATA_OFFER_DRAG:
		wl_list_insert(&seat_client->seat->drag_offers, &offer->link);
		break;
	}

	offer->source_destroy.notify = data_offer_handle_source_destroy;
	wl_signal_add(&source->events.destroy, &offer->source_destroy);

	send_data_offer(device_resource, offer->resource);

	char **p;
	wl_array_for_each(p, &source->mime_types) {
		send_mime(offer->resource, *p);
	}

	return offer;
}

struct wyo_data_offer *data_offer_create(struct wl_resource *device_resource,
		struct wyo_data_source *source, enum wyo_data_offer_type type) {
	struct wyo_seat_client *seat_client =
		seat_client_from_data_device_resource(device_resource);
	return data_offer_create_inner(seat_client, device_resource, source, type,
		&wl_data_offer_interface, &data_offer_impl,
		data_offer_handle_resource_destroy,
		wl_data_device_send_data_offer, wl_data_offer_send_offer);
}

static void drag_handle_seat_client_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_drag *drag =
		wl_container_of(listener, drag, seat_client_destroy);

	drag->focus_client = NULL;
	wl_list_remove(&drag->seat_client_destroy.link);
}

static void drag_set_focus(struct wyo_drag *drag,
	struct wyo_surface *surface, double sx, double sy);

static void drag_handle_focus_destroy(struct wl_listener *listener, void *data) {
	struct wyo_drag *drag = wl_container_of(listener, drag, focus_destroy);
	drag_set_focus(drag, NULL, 0, 0);
}

static void drag_set_focus(struct wyo_drag *drag,
		struct wyo_surface *surface, double sx, double sy) {
	if (drag->focus == surface) {
		return;
	}

	if (drag->focus_client) {
		wl_list_remove(&drag->seat_client_destroy.link);

		// If we're switching focus to another client, we want to destroy all
		// offers without destroying the source. If the drag operation ends, we
		// want to keep the offer around for the data transfer.
		struct wyo_data_offer *offer, *tmp;
		wl_list_for_each_safe(offer, tmp,
				&drag->focus_client->seat->drag_offers, link) {
			struct wl_client *client = wl_resource_get_client(offer->resource);
			if (!drag->dropped && offer->source == drag->source &&
					client == drag->focus_client->client) {
				offer->source = NULL;
				data_offer_destroy(offer);
			}
		}

		struct wl_resource *resource;
		wl_resource_for_each(resource, &drag->focus_client->data_devices) {
			wl_data_device_send_leave(resource);
		}

		drag->focus_client = NULL;
	}

	wl_list_remove(&drag->focus_destroy.link);
	wl_list_init(&drag->focus_destroy.link);
	drag->focus = NULL;

	if (!surface) {
		goto out;
	}

	if (!drag->source && drag->seat_client &&
			wl_resource_get_client(surface->resource) !=
			drag->seat_client->client) {
		goto out;
	}

	struct wyo_seat_client *focus_client = wyo_seat_client_for_wl_client(
		drag->seat, wl_resource_get_client(surface->resource));
	if (!focus_client) {
		goto out;
	}

	if (drag->source != NULL) {
		drag->source->accepted = false;

		uint32_t serial =
			wl_display_next_serial(drag->seat->display);

		struct wl_resource *device_resource;
		wl_resource_for_each(device_resource, &focus_client->data_devices) {
			struct wyo_data_offer *offer = data_offer_create(device_resource,
				drag->source, WLR_DATA_OFFER_DRAG);
			if (offer == NULL) {
				wl_resource_post_no_memory(device_resource);
				return;
			}

			data_offer_update_action(offer);

			if (wl_resource_get_version(offer->resource) >=
					WL_DATA_OFFER_SOURCE_ACTIONS_SINCE_VERSION) {
				wl_data_offer_send_source_actions(offer->resource,
					drag->source->actions);
			}

			wl_data_device_send_enter(device_resource, serial,
				surface->resource,
				wl_fixed_from_double(sx), wl_fixed_from_double(sy),
				offer->resource);
		}
	}

	drag->focus = surface;
	drag->focus_client = focus_client;
	drag->focus_destroy.notify = drag_handle_focus_destroy;
	wl_signal_add(&surface->events.destroy, &drag->focus_destroy);
	drag->seat_client_destroy.notify = drag_handle_seat_client_destroy;
	wl_signal_add(&focus_client->events.destroy, &drag->seat_client_destroy);

out:
	wl_signal_emit_mutable(&drag->events.focus, drag);
}

static void drag_icon_destroy(struct wyo_drag_icon *icon) {
	icon->drag->icon = NULL;
	wl_list_remove(&icon->surface_destroy.link);
	wl_signal_emit_mutable(&icon->events.destroy, icon);

	assert(wl_list_empty(&icon->events.destroy.listener_list));

	free(icon);
}

static void drag_destroy(struct wyo_drag *drag) {
	if (drag->cancelling) {
		return;
	}
	drag->cancelling = true;

	if (drag->started) {
		wyo_seat_keyboard_end_grab(drag->seat);
		switch (drag->grab_type) {
		case WYO_DRAG_GRAB_KEYBOARD:
			break;
		case WYO_DRAG_GRAB_KEYBOARD_POINTER:
			wyo_seat_pointer_end_grab(drag->seat);
			break;
		case WYO_DRAG_GRAB_KEYBOARD_TOUCH:
			wyo_seat_touch_end_grab(drag->seat);
			break;
		}
	}

	if (drag->started) {
		drag_set_focus(drag, NULL, 0, 0);

		assert(drag->seat->drag == drag);
		drag->seat->drag = NULL;
	}

	// We issue destroy after ending the grab to allow focus changes.
	// Furthermore, we wait until after clearing the drag focus in order
	// to ensure that the wl_data_device.leave is sent before emitting the
	// signal. This allows e.g. wl_pointer.enter to be sent in the destroy
	// signal handler.
	wl_signal_emit_mutable(&drag->events.destroy, drag);

	assert(wl_list_empty(&drag->events.focus.listener_list));
	assert(wl_list_empty(&drag->events.motion.listener_list));
	assert(wl_list_empty(&drag->events.drop.listener_list));
	assert(wl_list_empty(&drag->events.destroy.listener_list));

	if (drag->source) {
		wl_list_remove(&drag->source_destroy.link);
	}
	wl_list_remove(&drag->focus_destroy.link);

	if (drag->icon != NULL) {
		drag_icon_destroy(drag->icon);
	}
	free(drag);
}

static void drag_handle_pointer_enter(struct wyo_seat_pointer_grab *grab,
		struct wyo_surface *surface, double sx, double sy) {
	struct wyo_drag *drag = grab->data;
	drag_set_focus(drag, surface, sx, sy);
}

static void drag_handle_pointer_clear_focus(struct wyo_seat_pointer_grab *grab) {
	struct wyo_drag *drag = grab->data;
	drag_set_focus(drag, NULL, 0, 0);
}

static void drag_handle_pointer_motion(struct wyo_seat_pointer_grab *grab,
		uint32_t time, double sx, double sy) {
	struct wyo_drag *drag = grab->data;
	if (drag->focus != NULL && drag->focus_client != NULL) {
		struct wl_resource *resource;
		wl_resource_for_each(resource, &drag->focus_client->data_devices) {
			wl_data_device_send_motion(resource, time, wl_fixed_from_double(sx),
				wl_fixed_from_double(sy));
		}

		struct wyo_drag_motion_event event = {
			.drag = drag,
			.time = time,
			.sx = sx,
			.sy = sy,
		};
		wl_signal_emit_mutable(&drag->events.motion, &event);
	}
}

static void drag_drop(struct wyo_drag *drag, uint32_t time) {
	assert(drag->focus_client);

	drag->dropped = true;

	struct wl_resource *resource;
	wl_resource_for_each(resource, &drag->focus_client->data_devices) {
		wl_data_device_send_drop(resource);
	}
	if (drag->source) {
		wyo_data_source_dnd_drop(drag->source);
	}

	struct wyo_drag_drop_event event = {
		.drag = drag,
		.time = time,
	};
	wl_signal_emit_mutable(&drag->events.drop, &event);
}

static uint32_t drag_handle_pointer_button(struct wyo_seat_pointer_grab *grab,
		uint32_t time, uint32_t button, uint32_t state) {
	struct wyo_drag *drag = grab->data;

	if (drag->source &&
			grab->seat->pointer_state.grab_button == button &&
			state == WL_POINTER_BUTTON_STATE_RELEASED) {
		if (drag->focus_client && drag->source->current_dnd_action &&
				drag->source->accepted) {
			drag_drop(drag, time);
		} else if (drag->source->impl->dnd_finish) {
			// This will end the grab and free `drag`
			wyo_data_source_destroy(drag->source);
			return 0;
		}
	}

	if (grab->seat->pointer_state.button_count == 0 &&
			state == WL_POINTER_BUTTON_STATE_RELEASED) {
		drag_destroy(drag);
	}

	return 0;
}

static void drag_handle_pointer_axis(struct wyo_seat_pointer_grab *grab,
		uint32_t time, enum wl_pointer_axis orientation, double value,
		int32_t value_discrete, enum wl_pointer_axis_source source,
		enum wl_pointer_axis_relative_direction relative_direction) {
	// This space is intentionally left blank
}

static void drag_handle_pointer_cancel(struct wyo_seat_pointer_grab *grab) {
	struct wyo_drag *drag = grab->data;
	drag_destroy(drag);
}

static const struct wyo_pointer_grab_interface
		data_device_pointer_drag_interface = {
	.enter = drag_handle_pointer_enter,
	.clear_focus = drag_handle_pointer_clear_focus,
	.motion = drag_handle_pointer_motion,
	.button = drag_handle_pointer_button,
	.axis = drag_handle_pointer_axis,
	.cancel = drag_handle_pointer_cancel,
};

static uint32_t drag_handle_touch_down(struct wyo_seat_touch_grab *grab,
		uint32_t time, struct wyo_touch_point *point) {
	// eat the event
	return 0;
}

static uint32_t drag_handle_touch_up(struct wyo_seat_touch_grab *grab,
		uint32_t time, struct wyo_touch_point *point) {
	struct wyo_drag *drag = grab->data;
	if (drag->grab_touch_id != point->touch_id) {
		return 0;
	}

	if (drag->focus_client && drag->source->current_dnd_action &&
			drag->source->accepted) {
		drag_drop(drag, time);
	} else if (drag->source->impl->dnd_finish) {
		// This will end the grab and free `drag`
		wyo_data_source_destroy(drag->source);
		return 0;
	}

	drag_destroy(drag);
	return 0;
}

static void drag_handle_touch_motion(struct wyo_seat_touch_grab *grab,
		uint32_t time, struct wyo_touch_point *point) {
	struct wyo_drag *drag = grab->data;
	if (drag->focus && drag->focus_client) {
		struct wl_resource *resource;
		wl_resource_for_each(resource, &drag->focus_client->data_devices) {
			wl_data_device_send_motion(resource, time,
				wl_fixed_from_double(point->sx),
				wl_fixed_from_double(point->sy));
		}

		struct wyo_drag_motion_event event = {
			.drag = drag,
			.time = time,
			.sx = point->sx,
			.sy = point->sy,
		};
		wl_signal_emit_mutable(&drag->events.motion, &event);
	}
}

static void drag_handle_touch_enter(struct wyo_seat_touch_grab *grab,
		uint32_t time, struct wyo_touch_point *point) {
	struct wyo_drag *drag = grab->data;
	drag_set_focus(drag, point->focus_surface, point->sx, point->sy);
}

static void drag_handle_touch_cancel(struct wyo_seat_touch_grab *grab) {
	struct wyo_drag *drag = grab->data;
	drag_destroy(drag);
}

static void drag_handle_clear_focus(struct wyo_seat_touch_grab *grab, uint32_t time_msec,
		struct wyo_touch_point *point) {
	struct wyo_drag *drag = grab->data;
	drag_set_focus(drag, NULL, 0, 0);
}

static const struct wyo_touch_grab_interface
		data_device_touch_drag_interface = {
	.down = drag_handle_touch_down,
	.up = drag_handle_touch_up,
	.motion = drag_handle_touch_motion,
	.enter = drag_handle_touch_enter,
	.cancel = drag_handle_touch_cancel,
	.clear_focus = drag_handle_clear_focus,
};

static void drag_handle_keyboard_enter(struct wyo_seat_keyboard_grab *grab,
		struct wyo_surface *surface, const uint32_t keycodes[], size_t num_keycodes,
		const struct wlr_keyboard_modifiers *modifiers) {
	// nothing has keyboard focus during drags
}

static void drag_handle_keyboard_clear_focus(struct wyo_seat_keyboard_grab *grab) {
	// nothing has keyboard focus during drags
}

static void drag_handle_keyboard_key(struct wyo_seat_keyboard_grab *grab,
		uint32_t time, uint32_t key, uint32_t state) {
	// no keyboard input during drags
}

static void drag_handle_keyboard_modifiers(struct wyo_seat_keyboard_grab *grab,
		const struct wlr_keyboard_modifiers *modifiers) {
	//struct wlr_keyboard *keyboard = grab->seat->keyboard_state.keyboard;
	// TODO change the dnd action based on what modifier is pressed on the
	// keyboard
}

static void drag_handle_keyboard_cancel(struct wyo_seat_keyboard_grab *grab) {
	struct wyo_drag *drag = grab->data;
	drag_destroy(drag);
}

static const struct wyo_keyboard_grab_interface
		data_device_keyboard_drag_interface = {
	.enter = drag_handle_keyboard_enter,
	.clear_focus = drag_handle_keyboard_clear_focus,
	.key = drag_handle_keyboard_key,
	.modifiers = drag_handle_keyboard_modifiers,
	.cancel = drag_handle_keyboard_cancel,
};

static void drag_handle_icon_destroy(struct wl_listener *listener, void *data) {
	struct wyo_drag *drag = wl_container_of(listener, drag, icon_destroy);
	drag->icon = NULL;
	wl_list_remove(&drag->icon_destroy.link);
}

static void drag_handle_drag_source_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_drag *drag = wl_container_of(listener, drag, source_destroy);
	drag_destroy(drag);
}

static void drag_icon_surface_role_commit(struct wyo_surface *surface) {
	assert(surface->role == &drag_icon_surface_role);

	pixman_region32_clear(&surface->input_region);
	if (wyo_surface_has_buffer(surface)) {
		wyo_surface_map(surface);
	}
}

const struct wyo_surface_role drag_icon_surface_role = {
	.name = "wl_data_device-icon",
	.no_object = true,
	.commit = drag_icon_surface_role_commit,
};

static void drag_icon_handle_surface_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_drag_icon *icon =
		wl_container_of(listener, icon, surface_destroy);
	drag_icon_destroy(icon);
}

static struct wyo_drag_icon *drag_icon_create(struct wyo_drag *drag,
		struct wyo_surface *surface) {
	struct wyo_drag_icon *icon = calloc(1, sizeof(*icon));
	if (!icon) {
		return NULL;
	}

	icon->drag = drag;
	icon->surface = surface;

	wl_signal_init(&icon->events.destroy);

	icon->surface_destroy.notify = drag_icon_handle_surface_destroy;
	wl_signal_add(&surface->events.destroy, &icon->surface_destroy);

	drag_icon_surface_role_commit(surface);

	return icon;
}

struct wyo_drag *wyo_drag_create(struct wyo_seat_client *seat_client,
		struct wyo_data_source *source, struct wyo_surface *icon_surface) {
	struct wyo_drag *drag = calloc(1, sizeof(*drag));
	if (drag == NULL) {
		return NULL;
	}

	wl_signal_init(&drag->events.focus);
	wl_signal_init(&drag->events.motion);
	wl_signal_init(&drag->events.drop);
	wl_signal_init(&drag->events.destroy);

	wl_list_init(&drag->focus_destroy.link);

	drag->seat = seat_client->seat;
	drag->seat_client = seat_client;

	if (icon_surface) {
		struct wyo_drag_icon *icon = drag_icon_create(drag, icon_surface);
		if (icon == NULL) {
			free(drag);
			return NULL;
		}

		drag->icon = icon;

		drag->icon_destroy.notify = drag_handle_icon_destroy;
		wl_signal_add(&icon->events.destroy, &drag->icon_destroy);
	}

	drag->source = source;
	if (source != NULL) {
		drag->source_destroy.notify = drag_handle_drag_source_destroy;
		wl_signal_add(&source->events.destroy, &drag->source_destroy);
	}

	drag->pointer_grab.data = drag;
	drag->pointer_grab.interface = &data_device_pointer_drag_interface;

	drag->touch_grab.data = drag;
	drag->touch_grab.interface = &data_device_touch_drag_interface;

	drag->keyboard_grab.data = drag;
	drag->keyboard_grab.interface = &data_device_keyboard_drag_interface;

	return drag;
}

void wyo_seat_request_start_drag(struct wyo_seat *seat, struct wyo_drag *drag,
		struct wyo_surface *origin, uint32_t serial) {
	assert(drag->seat == seat);

	if (seat->drag != NULL) {
		fprintf(stderr, "Rejecting start_drag request, "
			"another drag-and-drop operation is already in progress");
		return;
	}

	struct wyo_seat_request_start_drag_event event = {
		.drag = drag,
		.origin = origin,
		.serial = serial,
	};
	wl_signal_emit_mutable(&seat->events.request_start_drag, &event);
}

static void seat_handle_drag_source_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_seat *seat =
		wl_container_of(listener, seat, drag_source_destroy);
	wl_list_remove(&seat->drag_source_destroy.link);
	seat->drag_source = NULL;
}

void wyo_seat_start_drag(struct wyo_seat *seat, struct wyo_drag *drag,
		uint32_t serial) {
	assert(drag->seat == seat);
	assert(!drag->started);
	drag->started = true;

	wyo_seat_keyboard_start_grab(seat, &drag->keyboard_grab);

	seat->drag = drag;
	seat->drag_serial = serial;

	// We need to destroy the previous source, because listeners only expect one
	// active drag source at a time.
	wyo_data_source_destroy(seat->drag_source);
	seat->drag_source = drag->source;
	if (drag->source != NULL) {
		seat->drag_source_destroy.notify = seat_handle_drag_source_destroy;
		wl_signal_add(&drag->source->events.destroy, &seat->drag_source_destroy);
	}

	wl_signal_emit_mutable(&seat->events.start_drag, drag);
}

void wyo_seat_start_pointer_drag(struct wyo_seat *seat, struct wyo_drag *drag,
		uint32_t serial) {
	drag->grab_type = WYO_DRAG_GRAB_KEYBOARD_POINTER;

	wyo_seat_pointer_clear_focus(seat);
	wyo_seat_pointer_start_grab(seat, &drag->pointer_grab);

	wyo_seat_start_drag(seat, drag, serial);
}

void wyo_seat_start_touch_drag(struct wyo_seat *seat, struct wyo_drag *drag,
		uint32_t serial, struct wyo_touch_point *point) {
	drag->grab_type = WYO_DRAG_GRAB_KEYBOARD_TOUCH;
	drag->grab_touch_id = seat->touch_state.grab_id;
	drag->touch_id = point->touch_id;

	wyo_seat_touch_start_grab(seat, &drag->touch_grab);
	drag_set_focus(drag, point->surface, point->sx, point->sy);

	wyo_seat_start_drag(seat, drag, serial);
}

#pragma GCC diagnostic pop

/* Primary selection, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define DEVICE_MANAGER_VERSION 1

static const struct zwp_primary_selection_offer_v1_interface offer_impl;

static struct wyo_primary_selection_v1_device *device_from_offer_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwp_primary_selection_offer_v1_interface, &offer_impl));
	return wl_resource_get_user_data(resource);
}

static void offer_handle_receive(struct wl_client *client,
		struct wl_resource *resource, const char *mime_type, int32_t fd) {
	struct wyo_primary_selection_v1_device *device =
		device_from_offer_resource(resource);
	if (device == NULL || device->seat->primary_selection_source == NULL) {
		close(fd);
		return;
	}

	wyo_primary_selection_source_send((struct wyo_primary_selection_source *)device->seat->primary_selection_source,
		mime_type, fd);
}

static void offer_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zwp_primary_selection_offer_v1_interface offer_impl = {
	.receive = offer_handle_receive,
	.destroy = offer_handle_destroy,
};

static void offer_handle_resource_destroy(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
}

static struct wyo_primary_selection_v1_device *device_from_resource(
	struct wl_resource *resource);

static void create_offer(struct wl_resource *device_resource,
		struct wyo_primary_selection_source *source) {
	struct wyo_primary_selection_v1_device *device =
		device_from_resource(device_resource);
	assert(device != NULL);

	struct wl_client *client = wl_resource_get_client(device_resource);
	uint32_t version = wl_resource_get_version(device_resource);
	struct wl_resource *resource = wl_resource_create(client,
		&zwp_primary_selection_offer_v1_interface, version, 0);
	if (resource == NULL) {
		wl_resource_post_no_memory(device_resource);
		return;
	}
	wl_resource_set_implementation(resource, &offer_impl, device,
		offer_handle_resource_destroy);

	wl_list_insert(&device->offers, wl_resource_get_link(resource));

	zwp_primary_selection_device_v1_send_data_offer(device_resource, resource);

	char **p;
	wl_array_for_each(p, &source->mime_types) {
		zwp_primary_selection_offer_v1_send_offer(resource, *p);
	}

	zwp_primary_selection_device_v1_send_selection(device_resource, resource);
}

static void destroy_offer(struct wl_resource *resource) {
	if (device_from_offer_resource(resource) == NULL) {
		return;
	}

	// Make the offer inert
	wl_resource_set_user_data(resource, NULL);

	struct wl_list *link = wl_resource_get_link(resource);
	wl_list_remove(link);
	wl_list_init(link);
}


struct client_data_source {
	struct wyo_primary_selection_source source;
	struct wl_resource *resource;
	bool finalized;
};

static void client_source_send(
		struct wyo_primary_selection_source *wlr_source,
		const char *mime_type, int fd) {
	struct client_data_source *source = wl_container_of(wlr_source, source, source);
	zwp_primary_selection_source_v1_send_send(source->resource, mime_type, fd);
	close(fd);
}

static void client_source_destroy(
		struct wyo_primary_selection_source *wlr_source) {
	struct client_data_source *source = wl_container_of(wlr_source, source, source);
	zwp_primary_selection_source_v1_send_cancelled(source->resource);
	// Make the source resource inert
	wl_resource_set_user_data(source->resource, NULL);
	free(source);
}

static const struct wyo_primary_selection_source_impl client_source_impl = {
	.send = client_source_send,
	.destroy = client_source_destroy,
};

static const struct zwp_primary_selection_source_v1_interface source_impl;

static struct client_data_source *ps_client_data_source_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwp_primary_selection_source_v1_interface, &source_impl));
	return wl_resource_get_user_data(resource);
}

static void source_handle_offer(struct wl_client *client,
		struct wl_resource *resource, const char *mime_type) {
	struct client_data_source *source =
		ps_client_data_source_from_resource(resource);
	if (source == NULL) {
		return;
	}
	if (source->finalized) {
		fprintf(stderr, "Offering additional MIME type after set_selection");
	}

	const char **mime_type_ptr;
	wl_array_for_each(mime_type_ptr, &source->source.mime_types) {
		if (strcmp(*mime_type_ptr, mime_type) == 0) {
			fprintf(stderr, "Ignoring duplicate MIME type offer %s",
				mime_type);
			return;
		}
	}

	char *dup_mime_type = strdup(mime_type);
	if (dup_mime_type == NULL) {
		wl_resource_post_no_memory(resource);
		return;
	}

	char **p = wl_array_add(&source->source.mime_types, sizeof(*p));
	if (p == NULL) {
		free(dup_mime_type);
		wl_resource_post_no_memory(resource);
		return;
	}

	*p = dup_mime_type;
}

static void source_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zwp_primary_selection_source_v1_interface source_impl = {
	.offer = source_handle_offer,
	.destroy = source_handle_destroy,
};

static void source_resource_handle_destroy(struct wl_resource *resource) {
	struct client_data_source *source =
		ps_client_data_source_from_resource(resource);
	if (source == NULL) {
		return;
	}
	wyo_primary_selection_source_destroy(&source->source);
}


static const struct zwp_primary_selection_device_v1_interface device_impl;

static struct wyo_primary_selection_v1_device *device_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwp_primary_selection_device_v1_interface, &device_impl));
	return wl_resource_get_user_data(resource);
}

static void device_handle_set_selection(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *source_resource,
		uint32_t serial) {
	struct wyo_primary_selection_v1_device *device =
		device_from_resource(resource);
	if (device == NULL) {
		return;
	}

	struct client_data_source *client_source = NULL;
	if (source_resource != NULL) {
		client_source = ps_client_data_source_from_resource(source_resource);
	}

	struct wyo_primary_selection_source *source = NULL;
	if (client_source != NULL) {
		client_source->finalized = true;
		source = &client_source->source;
	}

	struct wyo_seat_client *seat_client =
		wyo_seat_client_for_wl_client(device->seat, client);

	wyo_seat_request_set_primary_selection(device->seat, seat_client, source, serial);
}

static void device_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zwp_primary_selection_device_v1_interface device_impl = {
	.set_selection = device_handle_set_selection,
	.destroy = device_handle_destroy,
};

static void device_handle_resource_destroy(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
}


static void ps_device_resource_send_selection(struct wl_resource *resource,
		struct wyo_primary_selection_source *source) {
	assert(device_from_resource(resource) != NULL);

	if (source != NULL) {
		create_offer(resource, source);
	} else {
		zwp_primary_selection_device_v1_send_selection(resource, NULL);
	}
}

static void device_send_selection(
		struct wyo_primary_selection_v1_device *device) {
	struct wyo_seat_client *seat_client =
		device->seat->keyboard_state.focused_client;
	if (seat_client == NULL) {
		return;
	}

	struct wl_resource *resource;
	wl_resource_for_each(resource, &device->resources) {
		if (wl_resource_get_client(resource) == seat_client->client) {
			ps_device_resource_send_selection(resource,
				device->seat->primary_selection_source);
		}
	}
}

static void device_destroy(struct wyo_primary_selection_v1_device *device);

static void device_handle_seat_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_primary_selection_v1_device *device =
		wl_container_of(listener, device, seat_destroy);
	device_destroy(device);
}

static void device_handle_seat_focus_change(struct wl_listener *listener,
		void *data) {
	struct wyo_primary_selection_v1_device *device =
		wl_container_of(listener, device, seat_focus_change);
	// TODO: maybe make previous offers inert, or set a NULL selection for
	// previous client?
	device_send_selection(device);
}

static void device_handle_seat_set_primary_selection(
		struct wl_listener *listener, void *data) {
	struct wyo_primary_selection_v1_device *device =
		wl_container_of(listener, device, seat_set_primary_selection);

	struct wl_resource *resource, *tmp;
	wl_resource_for_each_safe(resource, tmp, &device->offers) {
		destroy_offer(resource);
	}

	device_send_selection(device);
}

static struct wyo_primary_selection_v1_device *get_or_create_device(
		struct wyo_primary_selection_v1_device_manager *manager,
		struct wyo_seat *seat) {
	struct wyo_primary_selection_v1_device *device;
	wl_list_for_each(device, &manager->devices, link) {
		if (device->seat == seat) {
			return device;
		}
	}

	device = calloc(1, sizeof(*device));
	if (device == NULL) {
		return NULL;
	}
	device->manager = manager;
	device->seat = seat;

	wl_list_init(&device->resources);
	wl_list_insert(&manager->devices, &device->link);

	wl_list_init(&device->offers);

	device->seat_destroy.notify = device_handle_seat_destroy;
	wl_signal_add(&seat->events.destroy, &device->seat_destroy);

	device->seat_focus_change.notify = device_handle_seat_focus_change;
	wl_signal_add(&seat->keyboard_state.events.focus_change,
		&device->seat_focus_change);

	device->seat_set_primary_selection.notify =
		device_handle_seat_set_primary_selection;
	wl_signal_add(&seat->events.set_primary_selection,
		&device->seat_set_primary_selection);

	return device;
}

static void device_destroy(struct wyo_primary_selection_v1_device *device) {
	if (device == NULL) {
		return;
	}
	wl_list_remove(&device->link);
	wl_list_remove(&device->seat_destroy.link);
	wl_list_remove(&device->seat_focus_change.link);
	wl_list_remove(&device->seat_set_primary_selection.link);
	struct wl_resource *resource, *resource_tmp;
	wl_resource_for_each_safe(resource, resource_tmp, &device->offers) {
		destroy_offer(resource);
	}
	wl_resource_for_each_safe(resource, resource_tmp, &device->resources) {
		// Make the resource inert
		wl_resource_set_user_data(resource, NULL);

		struct wl_list *link = wl_resource_get_link(resource);
		wl_list_remove(link);
		wl_list_init(link);
	}
	free(device);
}


static const struct zwp_primary_selection_device_manager_v1_interface
	device_manager_impl;

static struct wyo_primary_selection_v1_device_manager *manager_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwp_primary_selection_device_manager_v1_interface, &device_manager_impl));
	return wl_resource_get_user_data(resource);
}

static void device_manager_handle_create_source(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id) {
	struct client_data_source *source = calloc(1, sizeof(*source));
	if (source == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wyo_primary_selection_source_init(&source->source, &client_source_impl);

	uint32_t version = wl_resource_get_version(manager_resource);
	source->resource = wl_resource_create(client,
		&zwp_primary_selection_source_v1_interface, version, id);
	if (source->resource == NULL) {
		free(source);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(source->resource, &source_impl, source,
		source_resource_handle_destroy);
}

static void device_manager_handle_get_device(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id,
		struct wl_resource *seat_resource) {
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_resource(seat_resource);
	struct wyo_primary_selection_v1_device_manager *manager =
		manager_from_resource(manager_resource);

	uint32_t version = wl_resource_get_version(manager_resource);
	struct wl_resource *resource = wl_resource_create(client,
		&zwp_primary_selection_device_v1_interface, version, id);
	if (resource == NULL) {
		wl_resource_post_no_memory(manager_resource);
		return;
	}
	wl_resource_set_implementation(resource, &device_impl, NULL,
		device_handle_resource_destroy);
	wl_list_init(wl_resource_get_link(resource));
	if (seat_client == NULL) {
		return;
	}

	struct wyo_primary_selection_v1_device *device =
		get_or_create_device(manager, seat_client->seat);
	if (device == NULL) {
		wl_resource_destroy(resource);
		wl_resource_post_no_memory(manager_resource);
		return;
	}
	wl_resource_set_user_data(resource, device);
	wl_list_insert(&device->resources, wl_resource_get_link(resource));

	if (device->seat->keyboard_state.focused_client == seat_client) {
		ps_device_resource_send_selection(resource,
			device->seat->primary_selection_source);
	}
}

static void device_manager_handle_destroy(struct wl_client *client,
		struct wl_resource *manager_resource) {
	wl_resource_destroy(manager_resource);
}

static const struct zwp_primary_selection_device_manager_v1_interface
		device_manager_impl = {
	.create_source = device_manager_handle_create_source,
	.get_device = device_manager_handle_get_device,
	.destroy = device_manager_handle_destroy,
};


static void primary_selection_device_manager_bind(struct wl_client *client,
		void *data, uint32_t version, uint32_t id) {
	struct wyo_primary_selection_v1_device_manager *manager = data;

	struct wl_resource *resource = wl_resource_create(client,
		&zwp_primary_selection_device_manager_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &device_manager_impl, manager,
		NULL);
}

static void ihd_destroy_s7(struct wl_listener *listener, void *data) {
	struct wyo_primary_selection_v1_device_manager *manager =
		wl_container_of(listener, manager, display_destroy);

	struct wyo_primary_selection_v1_device *device, *tmp;
	wl_list_for_each_safe(device, tmp, &manager->devices, link) {
		device_destroy(device);
	}

	wl_signal_emit_mutable(&manager->events.destroy, manager);

	assert(wl_list_empty(&manager->events.destroy.listener_list));

	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

struct wyo_primary_selection_v1_device_manager *
		wyo_primary_selection_v1_device_manager_create(
		struct wl_display *display) {
	struct wyo_primary_selection_v1_device_manager *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		return NULL;
	}
	manager->global = wl_global_create(display,
		&zwp_primary_selection_device_manager_v1_interface, DEVICE_MANAGER_VERSION,
		manager, primary_selection_device_manager_bind);
	if (manager->global == NULL) {
		free(manager);
		return NULL;
	}

	wl_list_init(&manager->devices);

	wl_signal_init(&manager->events.destroy);

	manager->display_destroy.notify = ihd_destroy_s7;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

void wyo_primary_selection_source_init(
		struct wyo_primary_selection_source *source,
		const struct wyo_primary_selection_source_impl *impl) {
	assert(impl->send);
	*source = (struct wyo_primary_selection_source){
		.impl = impl,
	};
	wl_array_init(&source->mime_types);

	wl_signal_init(&source->events.destroy);
}

void wyo_primary_selection_source_destroy(
		struct wyo_primary_selection_source *source) {
	if (source == NULL) {
		return;
	}

	wl_signal_emit_mutable(&source->events.destroy, source);

	assert(wl_list_empty(&source->events.destroy.listener_list));

	char **p;
	wl_array_for_each(p, &source->mime_types) {
		free(*p);
	}
	wl_array_release(&source->mime_types);

	if (source->impl->destroy) {
		source->impl->destroy(source);
	} else {
		free(source);
	}
}

void wyo_primary_selection_source_send(
		struct wyo_primary_selection_source *source, const char *mime_type,
		int32_t fd) {
	source->impl->send(source, mime_type, fd);
}


void wyo_seat_request_set_primary_selection(struct wyo_seat *seat,
		struct wyo_seat_client *client,
		struct wyo_primary_selection_source *source, uint32_t serial) {
	if (client && !wyo_seat_client_validate_event_serial(client, serial)) {
		fprintf(stderr, "Rejecting set_primary_selection request, "
			"serial %"PRIu32" was never given to client", serial);
		return;
	}

	if (seat->primary_selection_source &&
			serial - seat->primary_selection_serial > UINT32_MAX / 2) {
		fprintf(stderr, "Rejecting set_primary_selection request, "
			"serial indicates superseded (%"PRIu32" < %"PRIu32")",
			serial, seat->primary_selection_serial);
		return;
	}

	struct wyo_seat_request_set_primary_selection_event event = {
		.source = source,
		.serial = serial,
	};
	wl_signal_emit_mutable(&seat->events.request_set_primary_selection, &event);
}

static void seat_handle_primary_selection_source_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_seat *seat =
		wl_container_of(listener, seat, primary_selection_source_destroy);
	wl_list_remove(&seat->primary_selection_source_destroy.link);
	seat->primary_selection_source = NULL;
	wl_signal_emit_mutable(&seat->events.set_primary_selection, seat);
}

void wyo_seat_set_primary_selection(struct wyo_seat *seat,
		struct wyo_primary_selection_source *source, uint32_t serial) {
	if (seat->primary_selection_source == source) {
		seat->primary_selection_serial = serial;
		return;
	}

	if (seat->primary_selection_source != NULL) {
		wl_list_remove(&seat->primary_selection_source_destroy.link);
		wyo_primary_selection_source_destroy((struct wyo_primary_selection_source *)seat->primary_selection_source);
		seat->primary_selection_source = NULL;
	}

	seat->primary_selection_source = source;
	seat->primary_selection_serial = serial;

	if (source != NULL) {
		seat->primary_selection_source_destroy.notify =
			seat_handle_primary_selection_source_destroy;
		wl_signal_add(&source->events.destroy,
			&seat->primary_selection_source_destroy);
	}

	wl_signal_emit_mutable(&seat->events.set_primary_selection, seat);
}

#pragma GCC diagnostic pop

/* Text input v3, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

static void text_input_clear_focused_surface(struct wyo_text_input_v3 *text_input) {
	wl_list_remove(&text_input->surface_destroy.link);
	wl_list_init(&text_input->surface_destroy.link);
	text_input->focused_surface = NULL;
}

static const struct zwp_text_input_v3_interface text_input_impl;

static struct wyo_text_input_v3 *text_input_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &zwp_text_input_v3_interface,
		&text_input_impl));
	return wl_resource_get_user_data(resource);
}

void wyo_text_input_v3_send_enter(struct wyo_text_input_v3 *text_input,
		struct wyo_surface *surface) {
	assert(wl_resource_get_client(text_input->resource)
		== wl_resource_get_client(surface->resource));
	assert(text_input->focused_surface == NULL);
	text_input->focused_surface = surface;
	wl_signal_add(&text_input->focused_surface->events.destroy,
		&text_input->surface_destroy);
	zwp_text_input_v3_send_enter(text_input->resource,
		text_input->focused_surface->resource);
}

void wyo_text_input_v3_send_leave(struct wyo_text_input_v3 *text_input) {
	assert(text_input->focused_surface != NULL);
	zwp_text_input_v3_send_leave(text_input->resource,
		text_input->focused_surface->resource);
	text_input_clear_focused_surface(text_input);
}

void wyo_text_input_v3_send_preedit_string(struct wyo_text_input_v3 *text_input,
		const char *text, int32_t cursor_begin, int32_t cursor_end) {
	zwp_text_input_v3_send_preedit_string(text_input->resource, text,
		cursor_begin, cursor_end);
}

void wyo_text_input_v3_send_commit_string(struct wyo_text_input_v3 *text_input,
		const char *text) {
	zwp_text_input_v3_send_commit_string(text_input->resource, text);
}

void wyo_text_input_v3_send_delete_surrounding_text(
		struct wyo_text_input_v3 *text_input, uint32_t before_length,
		uint32_t after_length) {
	zwp_text_input_v3_send_delete_surrounding_text(text_input->resource,
		before_length, after_length);
}

void wyo_text_input_v3_send_done(struct wyo_text_input_v3 *text_input) {
	zwp_text_input_v3_send_done(text_input->resource,
		text_input->current_serial);
}

static void wlr_text_input_destroy(struct wyo_text_input_v3 *text_input) {
	wl_signal_emit_mutable(&text_input->events.destroy, NULL);

	assert(wl_list_empty(&text_input->events.enable.listener_list));
	assert(wl_list_empty(&text_input->events.commit.listener_list));
	assert(wl_list_empty(&text_input->events.disable.listener_list));
	assert(wl_list_empty(&text_input->events.destroy.listener_list));

	text_input_clear_focused_surface(text_input);
	wl_list_remove(&text_input->seat_destroy.link);
	// remove from manager.text_inputs
	wl_list_remove(&text_input->link);
	free(text_input->current.surrounding.text);
	free(text_input->pending.surrounding.text);
	free(text_input);
}

static void text_input_resource_destroy(struct wl_resource *resource) {
	struct wyo_text_input_v3 *text_input = text_input_from_resource(resource);
	if (!text_input) {
		return;
	}
	wlr_text_input_destroy(text_input);
}

static void text_input_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void text_input_enable(struct wl_client *client,
		struct wl_resource *resource) {
	struct wyo_text_input_v3 *text_input = text_input_from_resource(resource);
	if (!text_input) {
		return;
	}
	struct wyo_text_input_v3_state defaults = {0};
	free(text_input->pending.surrounding.text);
	text_input->pending = defaults;
	text_input->pending_enabled = true;
}

static void text_input_disable(struct wl_client *client,
		struct wl_resource *resource) {
	struct wyo_text_input_v3 *text_input = text_input_from_resource(resource);
	if (!text_input) {
		return;
	}
	text_input->pending_enabled = false;
}

static void text_input_set_surrounding_text(struct wl_client *client,
		struct wl_resource *resource, const char *text, int32_t cursor,
		int32_t anchor) {
	struct wyo_text_input_v3 *text_input = text_input_from_resource(resource);
	if (!text_input) {
		return;
	}
	free(text_input->pending.surrounding.text);
	text_input->pending.surrounding.text = strdup(text);
	if (!text_input->pending.surrounding.text) {
		wl_client_post_no_memory(client);
	}
	text_input->pending.features |= WYO_TEXT_INPUT_V3_FEATURE_SURROUNDING_TEXT;
	text_input->pending.surrounding.cursor = cursor;
	text_input->pending.surrounding.anchor = anchor;
}

static void text_input_set_text_change_cause(struct wl_client *client,
		struct wl_resource *resource, uint32_t cause) {
	struct wyo_text_input_v3 *text_input = text_input_from_resource(resource);
	if (!text_input) {
		return;
	}
	text_input->pending.text_change_cause = cause;
}

static void text_input_set_content_type(struct wl_client *client,
		struct wl_resource *resource, uint32_t hint, uint32_t purpose) {
	struct wyo_text_input_v3 *text_input = text_input_from_resource(resource);
	if (!text_input) {
		return;
	}
	text_input->pending.features |= WYO_TEXT_INPUT_V3_FEATURE_CONTENT_TYPE;
	text_input->pending.content_type.hint = hint;
	text_input->pending.content_type.purpose = purpose;
}

static void text_input_set_cursor_rectangle(struct wl_client *client,
		struct wl_resource *resource, int32_t x, int32_t y, int32_t width,
		int32_t height) {
	struct wyo_text_input_v3 *text_input = text_input_from_resource(resource);
	if (!text_input) {
		return;
	}
	text_input->pending.features |= WYO_TEXT_INPUT_V3_FEATURE_CURSOR_RECTANGLE;
	text_input->pending.cursor_rectangle.x = x;
	text_input->pending.cursor_rectangle.y = y;
	text_input->pending.cursor_rectangle.width = width;
	text_input->pending.cursor_rectangle.height = height;
}

static void text_input_commit(struct wl_client *client,
		struct wl_resource *resource) {
	struct wyo_text_input_v3 *text_input = text_input_from_resource(resource);
	if (!text_input) {
		return;
	}
	free(text_input->current.surrounding.text);
	text_input->current = text_input->pending;
	if (text_input->pending.surrounding.text) {
		text_input->current.surrounding.text =
			strdup(text_input->pending.surrounding.text);
		if (text_input->current.surrounding.text == NULL) {
			wl_client_post_no_memory(client);
			return;
		}
	}

	bool old_enabled = text_input->current_enabled;
	text_input->current_enabled = text_input->pending_enabled;
	text_input->current_serial++;

	if (text_input->focused_surface == NULL) {
		wlr_log(WLR_DEBUG, "Text input commit received without focus");
	}

	if (!old_enabled && text_input->current_enabled) {
		text_input->active_features	= text_input->current.features;
		wl_signal_emit_mutable(&text_input->events.enable, NULL);
	} else if (old_enabled && !text_input->current_enabled) {
		text_input->active_features	= 0;
		wl_signal_emit_mutable(&text_input->events.disable, NULL);
	} else { // including never enabled
		wl_signal_emit_mutable(&text_input->events.commit, NULL);
	}
}

static const struct zwp_text_input_v3_interface text_input_impl = {
	.destroy = text_input_destroy,
	.enable = text_input_enable,
	.disable = text_input_disable,
	.set_surrounding_text = text_input_set_surrounding_text,
	.set_text_change_cause = text_input_set_text_change_cause,
	.set_content_type = text_input_set_content_type,
	.set_cursor_rectangle = text_input_set_cursor_rectangle,
	.commit = text_input_commit,
};

static const struct zwp_text_input_manager_v3_interface text_input_manager_impl;

static struct wyo_text_input_manager_v3 *text_input_manager_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwp_text_input_manager_v3_interface, &text_input_manager_impl));
	return wl_resource_get_user_data(resource);
}

static void text_input_manager_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void text_input_handle_seat_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_text_input_v3 *text_input = wl_container_of(listener, text_input,
		seat_destroy);
	struct wl_resource *resource = text_input->resource;
	wlr_text_input_destroy(text_input);
	wl_resource_set_user_data(resource, NULL);
}

static void text_input_handle_focused_surface_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_text_input_v3 *text_input = wl_container_of(listener, text_input,
		surface_destroy);
	text_input_clear_focused_surface(text_input);
}

static void text_input_manager_get_text_input(struct wl_client *client,
		struct wl_resource *resource, uint32_t id, struct wl_resource *seat) {
	int version = wl_resource_get_version(resource);
	struct wl_resource *text_input_resource = wl_resource_create(client,
		&zwp_text_input_v3_interface, version, id);
	if (text_input_resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(text_input_resource, &text_input_impl,
		NULL, text_input_resource_destroy);

	struct wyo_seat_client *seat_client = wyo_seat_client_from_resource(seat);
	if (seat_client == NULL) {
		return;
	}

	struct wyo_text_input_v3 *text_input = calloc(1, sizeof(*text_input));
	if (text_input == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	wl_signal_init(&text_input->events.enable);
	wl_signal_init(&text_input->events.commit);
	wl_signal_init(&text_input->events.disable);
	wl_signal_init(&text_input->events.destroy);

	text_input->resource = text_input_resource;
	wl_resource_set_user_data(text_input_resource, text_input);

	struct wyo_seat *wyo_seat = seat_client->seat;
	text_input->seat = wyo_seat;
	wl_signal_add(&seat_client->events.destroy,
		&text_input->seat_destroy);
	text_input->seat_destroy.notify =
		text_input_handle_seat_destroy;
	text_input->surface_destroy.notify =
		text_input_handle_focused_surface_destroy;
	wl_list_init(&text_input->surface_destroy.link);

	struct wyo_text_input_manager_v3 *manager =
		text_input_manager_from_resource(resource);
	wl_list_insert(&manager->text_inputs, &text_input->link);

	wl_signal_emit_mutable(&manager->events.new_text_input, text_input);

	/* If the client's surface already has keyboard focus, send
	 * enter now (apps creating their text input on demand after
	 * focus would otherwise never receive it). */
	struct wyo_surface *focused = wyo_seat->keyboard_state.focused_surface;
	if (focused && wl_resource_get_client(focused->resource) == client) {
		wyo_text_input_v3_send_enter(text_input, focused);
	}
}

static const struct zwp_text_input_manager_v3_interface
		text_input_manager_impl = {
	.destroy = text_input_manager_destroy,
	.get_text_input = text_input_manager_get_text_input,
};

static void text_input_manager_bind(struct wl_client *wl_client, void *data,
		uint32_t version, uint32_t id) {
	struct wyo_text_input_manager_v3 *manager = data;

	struct wl_resource *resource = wl_resource_create(wl_client,
		&zwp_text_input_manager_v3_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}
	wl_resource_set_implementation(resource, &text_input_manager_impl,
		manager, NULL);
}

static void ihd_destroy_s9(struct wl_listener *listener, void *data) {
	struct wyo_text_input_manager_v3 *manager =
		wl_container_of(listener, manager, display_destroy);
	wl_signal_emit_mutable(&manager->events.destroy, NULL);

	assert(wl_list_empty(&manager->events.new_text_input.listener_list));
	assert(wl_list_empty(&manager->events.destroy.listener_list));

	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

struct wyo_text_input_manager_v3 *wyo_text_input_manager_v3_create(
		struct wl_display *display) {
	struct wyo_text_input_manager_v3 *manager = calloc(1, sizeof(*manager));
	if (!manager) {
		return NULL;
	}

	wl_list_init(&manager->text_inputs);

	wl_signal_init(&manager->events.new_text_input);
	wl_signal_init(&manager->events.destroy);

	manager->global = wl_global_create(display,
		&zwp_text_input_manager_v3_interface, 1, manager,
		text_input_manager_bind);
	if (!manager->global) {
		free(manager);
		return NULL;
	}

	manager->display_destroy.notify = ihd_destroy_s9;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

#pragma GCC diagnostic pop

/* Input method v2, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

// Note: zwp_input_popup_surface_v2 and zwp_input_method_keyboard_grab_v2 objects
// become inert when the corresponding zwp_input_method_v2 is destroyed

static const struct zwp_input_method_v2_interface input_method_impl;
static const struct zwp_input_method_keyboard_grab_v2_interface keyboard_grab_impl;

static void input_state_reset(struct wyo_input_method_v2_state *state) {
	free(state->commit_text);
	free(state->preedit.text);
	*state = (struct wyo_input_method_v2_state){0};
}

static void popup_surface_destroy(struct wlr_input_popup_surface_v2 *popup_surface) {
	wyo_surface_unmap(popup_surface->surface);

	wl_signal_emit_mutable(&popup_surface->events.destroy, NULL);

	assert(wl_list_empty(&popup_surface->events.destroy.listener_list));

	wl_list_remove(&popup_surface->link);
	wl_resource_set_user_data(popup_surface->resource, NULL);
	free(popup_surface);
}

static struct wyo_input_method_v2 *input_method_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwp_input_method_v2_interface, &input_method_impl));
	return wl_resource_get_user_data(resource);
}

static struct wyo_input_method_keyboard_grab_v2 *keyboard_grab_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwp_input_method_keyboard_grab_v2_interface,
		&keyboard_grab_impl));
	return wl_resource_get_user_data(resource);
}

static void input_method_destroy(struct wyo_input_method_v2 *input_method) {
	struct wlr_input_popup_surface_v2 *popup_surface, *tmp;
	wl_list_for_each_safe(
			popup_surface, tmp, &input_method->popup_surfaces, link) {
		popup_surface_destroy(popup_surface);
	}
	wyo_input_method_keyboard_grab_v2_destroy(input_method->keyboard_grab);
	wl_signal_emit_mutable(&input_method->events.destroy, NULL);

	assert(wl_list_empty(&input_method->events.commit.listener_list));
	assert(wl_list_empty(&input_method->events.new_popup_surface.listener_list));
	assert(wl_list_empty(&input_method->events.grab_keyboard.listener_list));
	assert(wl_list_empty(&input_method->events.destroy.listener_list));

	wl_list_remove(wl_resource_get_link(input_method->resource));
	wl_list_remove(&input_method->seat_client_destroy.link);
	input_state_reset(&input_method->pending);
	input_state_reset(&input_method->current);
	free(input_method);
}

static void input_method_resource_destroy(struct wl_resource *resource) {
	struct wyo_input_method_v2 *input_method =
		input_method_from_resource(resource);
	if (!input_method) {
		return;
	}
	input_method_destroy(input_method);
}

static void im_destroy(struct wl_client *client, struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void im_commit(struct wl_client *client, struct wl_resource *resource,
		uint32_t serial) {
	struct wyo_input_method_v2 *input_method =
		input_method_from_resource(resource);
	if (!input_method) {
		return;
	}
	if (serial != input_method->current_serial) {
		input_state_reset(&input_method->pending);
		return;
	}
	input_state_reset(&input_method->current);

	// This transfers ownership of the current commit_text and
	// preedit.text from pending to current:
	input_method->current = input_method->pending;
	input_method->pending = (struct wyo_input_method_v2_state){0};

	wl_signal_emit_mutable(&input_method->events.commit, NULL);
}

static void im_commit_string(struct wl_client *client,
		struct wl_resource *resource, const char *text) {
	struct wyo_input_method_v2 *input_method =
		input_method_from_resource(resource);
	if (!input_method) {
		return;
	}
	free(input_method->pending.commit_text);
	input_method->pending.commit_text = strdup(text);
	if (input_method->pending.commit_text == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
}

static void im_set_preedit_string(struct wl_client *client,
		struct wl_resource *resource, const char *text, int32_t cursor_begin,
		int32_t cursor_end) {
	struct wyo_input_method_v2 *input_method =
		input_method_from_resource(resource);
	if (!input_method) {
		return;
	}
	input_method->pending.preedit.cursor_begin = cursor_begin;
	input_method->pending.preedit.cursor_end = cursor_end;
	free(input_method->pending.preedit.text);
	input_method->pending.preedit.text = strdup(text);
	if (input_method->pending.preedit.text == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
}

static void im_delete_surrounding_text(struct wl_client *client,
		struct wl_resource *resource,
		uint32_t before_length, uint32_t after_length) {
	struct wyo_input_method_v2 *input_method =
		input_method_from_resource(resource);
	if (!input_method) {
		return;
	}
	input_method->pending.delete.before_length = before_length;
	input_method->pending.delete.after_length = after_length;
}

void wlr_input_popup_surface_v2_send_text_input_rectangle(
		struct wlr_input_popup_surface_v2 *popup_surface,
		struct wlr_box *sbox) {
	zwp_input_popup_surface_v2_send_text_input_rectangle(
		popup_surface->resource, sbox->x, sbox->y, sbox->width, sbox->height);
}

static void popup_surface_update_mapped(struct wlr_input_popup_surface_v2 *popup_surface) {
	if (popup_surface->input_method->client_active) {
		if (wyo_surface_has_buffer(popup_surface->surface)) {
			wyo_surface_map(popup_surface->surface);
		}
	} else {
		wyo_surface_unmap(popup_surface->surface);
	}
}

static void popup_surface_surface_role_commit(struct wyo_surface *surface) {
	struct wlr_input_popup_surface_v2 *popup_surface =
		wlr_input_popup_surface_v2_try_from_wlr_surface(surface);
	if (popup_surface == NULL) {
		return;
	}

	popup_surface_update_mapped(popup_surface);
}

static void popup_surface_surface_role_destroy(struct wyo_surface *surface) {
	struct wlr_input_popup_surface_v2 *popup_surface =
		wlr_input_popup_surface_v2_try_from_wlr_surface(surface);
	if (popup_surface == NULL) {
		return;
	}

	popup_surface_destroy(popup_surface);
}

static const struct wyo_surface_role input_popup_surface_v2_role = {
	.name = "zwp_input_popup_surface_v2",
	.commit = popup_surface_surface_role_commit,
	.destroy = popup_surface_surface_role_destroy,
};

static const struct zwp_input_popup_surface_v2_interface input_popup_impl;

static struct wlr_input_popup_surface_v2 *popup_surface_from_resource(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &zwp_input_popup_surface_v2_interface,
		&input_popup_impl));
	return wl_resource_get_user_data(resource);
}

struct wlr_input_popup_surface_v2 *wlr_input_popup_surface_v2_try_from_wlr_surface(
		struct wyo_surface *surface) {
	if (surface->role != &input_popup_surface_v2_role || surface->role_resource == NULL) {
		return NULL;
	}
	return popup_surface_from_resource(surface->role_resource);
}

static void popup_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zwp_input_popup_surface_v2_interface input_popup_impl = {
	.destroy = popup_destroy,
};

static void im_get_input_popup_surface(struct wl_client *client,
		struct wl_resource *resource, uint32_t id,
		struct wl_resource *surface_resource) {
	struct wyo_input_method_v2 *input_method =
		input_method_from_resource(resource);
	if (!input_method) {
		return;
	}

	struct wlr_input_popup_surface_v2 *popup_surface = calloc(1, sizeof(*popup_surface));
	if (!popup_surface) {
		wl_client_post_no_memory(client);
		return;
	}

	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);
	if (!wyo_surface_set_role(surface, &input_popup_surface_v2_role,
			resource, ZWP_INPUT_METHOD_V2_ERROR_ROLE)) {
		free(popup_surface);
		return;
	}

	struct wl_resource *popup_resource = wl_resource_create(
		client, &zwp_input_popup_surface_v2_interface,
		wl_resource_get_version(resource), id);
	if (!popup_resource) {
		free(popup_surface);
		wl_client_post_no_memory(client);
		return;
	}

	wl_resource_set_implementation(popup_resource, &input_popup_impl,
		popup_surface, NULL);

	wyo_surface_set_role_object(surface, popup_resource);

	popup_surface->resource = popup_resource;
	popup_surface->input_method = input_method;
	popup_surface->surface = surface;

	wl_signal_init(&popup_surface->events.destroy);

	popup_surface_update_mapped(popup_surface);

	wl_list_insert(&input_method->popup_surfaces, &popup_surface->link);
	wl_signal_emit_mutable(&input_method->events.new_popup_surface, popup_surface);
}

void wyo_input_method_keyboard_grab_v2_destroy(
		struct wyo_input_method_keyboard_grab_v2 *keyboard_grab) {
	if (!keyboard_grab) {
		return;
	}
	wl_signal_emit_mutable(&keyboard_grab->events.destroy, NULL);
	assert(wl_list_empty(&keyboard_grab->events.destroy.listener_list));

	keyboard_grab->input_method->keyboard_grab = NULL;
	if (keyboard_grab->keyboard) {
		wl_list_remove(&keyboard_grab->keyboard_keymap.link);
		wl_list_remove(&keyboard_grab->keyboard_repeat_info.link);
		wl_list_remove(&keyboard_grab->keyboard_destroy.link);
	}
	wl_resource_set_user_data(keyboard_grab->resource, NULL);
	free(keyboard_grab);
}

static void keyboard_grab_resource_destroy(struct wl_resource *resource) {
	struct wyo_input_method_keyboard_grab_v2 *keyboard_grab =
		keyboard_grab_from_resource(resource);
	wyo_input_method_keyboard_grab_v2_destroy(keyboard_grab);
}

static void keyboard_grab_release(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zwp_input_method_keyboard_grab_v2_interface keyboard_grab_impl = {
	.release = keyboard_grab_release,
};

void wyo_input_method_keyboard_grab_v2_send_key(
		struct wyo_input_method_keyboard_grab_v2 *keyboard_grab,
		uint32_t time, uint32_t key, uint32_t state) {
	zwp_input_method_keyboard_grab_v2_send_key(
		keyboard_grab->resource,
		wyo_seat_client_next_serial(keyboard_grab->input_method->seat_client),
		time, key, state);
}

void wyo_input_method_keyboard_grab_v2_send_modifiers(
		struct wyo_input_method_keyboard_grab_v2 *keyboard_grab,
		struct wlr_keyboard_modifiers *modifiers) {
	zwp_input_method_keyboard_grab_v2_send_modifiers(
		keyboard_grab->resource,
		wyo_seat_client_next_serial(keyboard_grab->input_method->seat_client),
		modifiers->depressed, modifiers->latched,
		modifiers->locked, modifiers->group);
}

static void keyboard_grab_send_keymap(
		struct wyo_input_method_keyboard_grab_v2 *keyboard_grab,
		struct wlr_keyboard *keyboard) {
	enum wl_keyboard_keymap_format format;
	int fd, devnull = -1;
	if (keyboard->keymap != NULL) {
		format = WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1;
		fd = keyboard->keymap_fd;
	} else {
		format = WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP;
		devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
		if (devnull < 0) {
			fprintf(stderr, "Failed to open /dev/null");
			return;
		}
		fd = devnull;
	}

	zwp_input_method_keyboard_grab_v2_send_keymap(keyboard_grab->resource,
		format, fd, keyboard->keymap_size);

	if (devnull >= 0) {
		close(devnull);
	}
}

static void keyboard_grab_send_repeat_info(
		struct wyo_input_method_keyboard_grab_v2 *keyboard_grab,
		struct wlr_keyboard *keyboard) {
	zwp_input_method_keyboard_grab_v2_send_repeat_info(
		keyboard_grab->resource, keyboard->repeat_info.rate,
		keyboard->repeat_info.delay);
}

static void im_handle_keyboard_keymap(struct wl_listener *listener, void *data) {
	struct wyo_input_method_keyboard_grab_v2 *keyboard_grab =
		wl_container_of(listener, keyboard_grab, keyboard_keymap);
	keyboard_grab_send_keymap(keyboard_grab, data);
}

static void im_handle_keyboard_repeat_info(struct wl_listener *listener,
		void *data) {
	struct wyo_input_method_keyboard_grab_v2 *keyboard_grab =
		wl_container_of(listener, keyboard_grab, keyboard_repeat_info);
	keyboard_grab_send_repeat_info(keyboard_grab, data);
}

static void ihk_destroy_s11(struct wl_listener *listener,
		void *data) {
	struct wyo_input_method_keyboard_grab_v2 *keyboard_grab =
		wl_container_of(listener, keyboard_grab, keyboard_destroy);
	wyo_input_method_keyboard_grab_v2_set_keyboard(keyboard_grab, NULL);
}

void wyo_input_method_keyboard_grab_v2_set_keyboard(
		struct wyo_input_method_keyboard_grab_v2 *keyboard_grab,
		struct wlr_keyboard *keyboard) {
	if (keyboard == keyboard_grab->keyboard) {
		return;
	}

	if (keyboard_grab->keyboard) {
		wl_list_remove(&keyboard_grab->keyboard_keymap.link);
		wl_list_remove(&keyboard_grab->keyboard_repeat_info.link);
		wl_list_remove(&keyboard_grab->keyboard_destroy.link);
	}

	if (keyboard) {
		if (keyboard_grab->keyboard == NULL ||
				!wyo_keyboard_keymaps_match(keyboard_grab->keyboard->keymap,
				keyboard->keymap)) {
			// Only send keymap if it changed, otherwise if the input-method
			// client sent back the same keymap with virtual-keyboard, it would
			// result in an infinite loop of keymap updates.
			keyboard_grab_send_keymap(keyboard_grab, keyboard);
		}
		keyboard_grab_send_repeat_info(keyboard_grab, keyboard);
		keyboard_grab->keyboard_keymap.notify = im_handle_keyboard_keymap;
		wl_signal_add(&keyboard->events.keymap,
			&keyboard_grab->keyboard_keymap);
		keyboard_grab->keyboard_repeat_info.notify =
			im_handle_keyboard_repeat_info;
		wl_signal_add(&keyboard->events.repeat_info,
			&keyboard_grab->keyboard_repeat_info);
		keyboard_grab->keyboard_destroy.notify =
			ihk_destroy_s11;
		wl_signal_add(&keyboard->base.events.destroy,
			&keyboard_grab->keyboard_destroy);

		wyo_input_method_keyboard_grab_v2_send_modifiers(keyboard_grab,
			&keyboard->modifiers);
	}

	keyboard_grab->keyboard = keyboard;
};

static void im_grab_keyboard(struct wl_client *client,
		struct wl_resource *resource, uint32_t keyboard) {
	struct wyo_input_method_v2 *input_method =
		input_method_from_resource(resource);
	if (!input_method) {
		return;
	}
	if (input_method->keyboard_grab) {
		// Already grabbed
		return;
	}
	struct wyo_input_method_keyboard_grab_v2 *keyboard_grab = calloc(1, sizeof(*keyboard_grab));
	if (!keyboard_grab) {
		wl_client_post_no_memory(client);
		return;
	}
	struct wl_resource *keyboard_grab_resource = wl_resource_create(
		client, &zwp_input_method_keyboard_grab_v2_interface,
		wl_resource_get_version(resource), keyboard);
	if (keyboard_grab_resource == NULL) {
		free(keyboard_grab);
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(keyboard_grab_resource,
		&keyboard_grab_impl, keyboard_grab,
		keyboard_grab_resource_destroy);
	keyboard_grab->resource = keyboard_grab_resource;
	keyboard_grab->input_method = input_method;
	input_method->keyboard_grab = keyboard_grab;

	wl_signal_init(&keyboard_grab->events.destroy);

	wl_signal_emit_mutable(&input_method->events.grab_keyboard, keyboard_grab);
}

static const struct zwp_input_method_v2_interface input_method_impl = {
	.destroy = im_destroy,
	.commit = im_commit,
	.commit_string = im_commit_string,
	.set_preedit_string = im_set_preedit_string,
	.delete_surrounding_text = im_delete_surrounding_text,
	.get_input_popup_surface = im_get_input_popup_surface,
	.grab_keyboard = im_grab_keyboard,
};

void wyo_input_method_v2_send_activate(
		struct wyo_input_method_v2 *input_method) {
	zwp_input_method_v2_send_activate(input_method->resource);
	input_method->active = true;
}

void wyo_input_method_v2_send_deactivate(
		struct wyo_input_method_v2 *input_method) {
	zwp_input_method_v2_send_deactivate(input_method->resource);
	input_method->active = false;
}

void wyo_input_method_v2_send_surrounding_text(
		struct wyo_input_method_v2 *input_method, const char *text,
		uint32_t cursor, uint32_t anchor) {
	const char *send_text = text;
	if (!send_text) {
		send_text = "";
	}
	zwp_input_method_v2_send_surrounding_text(input_method->resource, send_text,
		cursor, anchor);
}

void wyo_input_method_v2_send_text_change_cause(
		struct wyo_input_method_v2 *input_method, uint32_t cause) {
	zwp_input_method_v2_send_text_change_cause(input_method->resource, cause);
}

void wyo_input_method_v2_send_content_type(
		struct wyo_input_method_v2 *input_method,
		uint32_t hint, uint32_t purpose) {
	zwp_input_method_v2_send_content_type(input_method->resource, hint,
		purpose);
}

void wyo_input_method_v2_send_done(struct wyo_input_method_v2 *input_method) {
	zwp_input_method_v2_send_done(input_method->resource);
	input_method->client_active = input_method->active;
	input_method->current_serial++;
	struct wlr_input_popup_surface_v2 *popup_surface;
	wl_list_for_each(popup_surface, &input_method->popup_surfaces, link) {
		popup_surface_update_mapped(popup_surface);
	}
}

void wyo_input_method_v2_send_unavailable(
		struct wyo_input_method_v2 *input_method) {
	zwp_input_method_v2_send_unavailable(input_method->resource);
	struct wl_resource *resource = input_method->resource;
	input_method_destroy(input_method);
	wl_resource_set_user_data(resource, NULL);
}

static const struct zwp_input_method_manager_v2_interface
	input_method_manager_impl;

static struct wyo_input_method_manager_v2 *input_method_manager_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource,
		&zwp_input_method_manager_v2_interface, &input_method_manager_impl));
	return wl_resource_get_user_data(resource);
}

static void input_method_handle_seat_client_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_input_method_v2 *input_method = wl_container_of(listener,
		input_method, seat_client_destroy);
	wyo_input_method_v2_send_unavailable(input_method);
}

static void manager_get_input_method(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *seat,
		uint32_t input_method_id) {
	struct wyo_input_method_manager_v2 *im_manager =
		input_method_manager_from_resource(resource);
	struct wyo_seat_client *seat_client = wyo_seat_client_from_resource(seat);

	int version = wl_resource_get_version(resource);
	struct wl_resource *im_resource = wl_resource_create(client,
		&zwp_input_method_v2_interface, version, input_method_id);
	if (im_resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(im_resource, &input_method_impl,
		NULL, input_method_resource_destroy);
	wl_list_init(wl_resource_get_link(im_resource));
	if (seat_client == NULL) {
		return;
	}

	struct wyo_input_method_v2 *input_method = calloc(1, sizeof(*input_method));
	if (!input_method) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_list_init(&input_method->popup_surfaces);

	wl_signal_init(&input_method->events.commit);
	wl_signal_init(&input_method->events.new_popup_surface);
	wl_signal_init(&input_method->events.grab_keyboard);
	wl_signal_init(&input_method->events.destroy);

	input_method->seat_client = seat_client;
	input_method->seat = input_method->seat_client->seat;
	wl_signal_add(&input_method->seat_client->events.destroy,
		&input_method->seat_client_destroy);
	input_method->seat_client_destroy.notify =
		input_method_handle_seat_client_destroy;

	input_method->resource = im_resource;
	wl_resource_set_user_data(im_resource, input_method);
	wl_list_insert(&im_manager->input_methods,
		wl_resource_get_link(input_method->resource));
	wl_signal_emit_mutable(&im_manager->events.new_input_method, input_method);
}

static void manager_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zwp_input_method_manager_v2_interface
		input_method_manager_impl = {
	.get_input_method = manager_get_input_method,
	.destroy = manager_destroy,
};

static void input_method_manager_bind(struct wl_client *wl_client, void *data,
		uint32_t version, uint32_t id) {
	struct wyo_input_method_manager_v2 *im_manager = data;

	struct wl_resource *bound_resource = wl_resource_create(wl_client,
		&zwp_input_method_manager_v2_interface, version, id);
	if (bound_resource == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}
	wl_resource_set_implementation(bound_resource, &input_method_manager_impl,
		im_manager, NULL);
}

static void ihd_destroy_s11(struct wl_listener *listener, void *data) {
	struct wyo_input_method_manager_v2 *manager =
		wl_container_of(listener, manager, display_destroy);
	wl_signal_emit_mutable(&manager->events.destroy, NULL);

	assert(wl_list_empty(&manager->events.new_input_method.listener_list));
	assert(wl_list_empty(&manager->events.destroy.listener_list));

	wl_list_remove(&manager->display_destroy.link);
	wl_global_destroy(manager->global);
	free(manager);
}

struct wyo_input_method_manager_v2 *wyo_input_method_manager_v2_create(
		struct wl_display *display) {
	struct wyo_input_method_manager_v2 *im_manager = calloc(1, sizeof(*im_manager));
	if (!im_manager) {
		return NULL;
	}

	wl_signal_init(&im_manager->events.new_input_method);
	wl_signal_init(&im_manager->events.destroy);

	wl_list_init(&im_manager->input_methods);

	im_manager->global = wl_global_create(display,
		&zwp_input_method_manager_v2_interface, 1, im_manager,
		input_method_manager_bind);
	if (!im_manager->global) {
		free(im_manager);
		return NULL;
	}

	im_manager->display_destroy.notify = ihd_destroy_s11;
	wl_display_add_destroy_listener(display, &im_manager->display_destroy);

	return im_manager;
}

#pragma GCC diagnostic pop

/* Input device types, ported in-tree from wlroots 0.20.2 (MIT). */

/* Small utilities used by the input-device port. */
static int64_t get_current_time_msec(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
ssize_t set_add(uint32_t values[], size_t *len, size_t cap, uint32_t target) {
	for (uint32_t i = 0; i < *len; ++i) {
		if (values[i] == target) {
			return i;
		}
	}
	if (*len == cap) {
		return -1;
	}
	values[*len] = target;
	return (*len)++;
}

ssize_t set_remove(uint32_t values[], size_t *len, size_t cap, uint32_t target) { (void)cap;
	for (uint32_t i = 0; i < *len; ++i) {
		if (values[i] == target) {
			--(*len);
			values[i] = values[*len];
			return i;
		}
	}
	return -1;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

void wyo_input_device_init(struct wlr_input_device *dev,
		enum wlr_input_device_type type, const char *name) {
	*dev = (struct wlr_input_device){
		.type = type,
		.name = name ? strdup(name) : NULL,
	};

	wl_signal_init(&dev->events.destroy);
}

void wyo_input_device_finish(struct wlr_input_device *wlr_device) {
	if (!wlr_device) {
		return;
	}

	wl_signal_emit_mutable(&wlr_device->events.destroy, wlr_device);

	assert(wl_list_empty(&wlr_device->events.destroy.listener_list));

	free(wlr_device->name);
}

struct wlr_keyboard *wyo_keyboard_from_input_device(
		struct wlr_input_device *input_device) {
	assert(input_device->type == WLR_INPUT_DEVICE_KEYBOARD);
	return wl_container_of(input_device, (struct wlr_keyboard *)NULL, base);
}

void keyboard_led_update(struct wlr_keyboard *keyboard) {
	if (keyboard->xkb_state == NULL) {
		return;
	}

	uint32_t leds = 0;
	for (uint32_t i = 0; i < WLR_LED_COUNT; ++i) {
		if (xkb_state_led_index_is_active(keyboard->xkb_state,
				keyboard->led_indexes[i])) {
			leds |= (1 << i);
		}
	}
	wyo_keyboard_led_update(keyboard, leds);
}

/**
 * Update the modifier state of the wlr-keyboard. Returns true if the modifier
 * state changed.
 */
bool keyboard_modifier_update(struct wlr_keyboard *keyboard) {
	if (keyboard->xkb_state == NULL) {
		return false;
	}

	xkb_mod_mask_t depressed = xkb_state_serialize_mods(keyboard->xkb_state,
		XKB_STATE_MODS_DEPRESSED);
	xkb_mod_mask_t latched = xkb_state_serialize_mods(keyboard->xkb_state,
		XKB_STATE_MODS_LATCHED);
	xkb_mod_mask_t locked = xkb_state_serialize_mods(keyboard->xkb_state,
		XKB_STATE_MODS_LOCKED);
	xkb_layout_index_t group = xkb_state_serialize_layout(keyboard->xkb_state,
		XKB_STATE_LAYOUT_EFFECTIVE);
	if (depressed == keyboard->modifiers.depressed &&
			latched == keyboard->modifiers.latched &&
			locked == keyboard->modifiers.locked &&
			group == keyboard->modifiers.group) {
		return false;
	}

	keyboard->modifiers.depressed = depressed;
	keyboard->modifiers.latched = latched;
	keyboard->modifiers.locked = locked;
	keyboard->modifiers.group = group;

	return true;
}

void keyboard_key_update(struct wlr_keyboard *keyboard,
		struct wlr_keyboard_key_event *event) {
	if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
		set_add(keyboard->keycodes, &keyboard->num_keycodes,
			WLR_KEYBOARD_KEYS_CAP, event->keycode);
	}
	if (event->state == WL_KEYBOARD_KEY_STATE_RELEASED) {
		set_remove(keyboard->keycodes, &keyboard->num_keycodes,
			WLR_KEYBOARD_KEYS_CAP, event->keycode);
	}

	assert(keyboard->num_keycodes <= WLR_KEYBOARD_KEYS_CAP);
}

void wyo_keyboard_notify_modifiers(struct wlr_keyboard *keyboard,
		uint32_t mods_depressed, uint32_t mods_latched, uint32_t mods_locked,
		uint32_t group) {
	if (keyboard->xkb_state == NULL) {
		if (keyboard->modifiers.depressed != mods_depressed ||
				keyboard->modifiers.latched != mods_latched ||
				keyboard->modifiers.locked != mods_locked ||
				keyboard->modifiers.group != group) {
			keyboard->modifiers.depressed = mods_depressed;
			keyboard->modifiers.latched = mods_latched;
			keyboard->modifiers.locked = mods_locked;
			keyboard->modifiers.group = group;
			wl_signal_emit_mutable(&keyboard->events.modifiers, keyboard);
		}
		return;
	}
	xkb_state_update_mask(keyboard->xkb_state, mods_depressed, mods_latched,
		mods_locked, 0, 0, group);

	bool updated = keyboard_modifier_update(keyboard);
	if (updated) {
		wl_signal_emit_mutable(&keyboard->events.modifiers, keyboard);
	}

	keyboard_led_update(keyboard);
}

void wyo_keyboard_notify_key(struct wlr_keyboard *keyboard,
		struct wlr_keyboard_key_event *event) {
	keyboard_key_update(keyboard, event);
	wl_signal_emit_mutable(&keyboard->events.key, event);

	if (keyboard->xkb_state == NULL) {
		return;
	}

	if (event->update_state) {
		uint32_t keycode = event->keycode + 8;
		xkb_state_update_key(keyboard->xkb_state, keycode,
			event->state == WL_KEYBOARD_KEY_STATE_PRESSED ? XKB_KEY_DOWN : XKB_KEY_UP);
	}

	bool updated = keyboard_modifier_update(keyboard);
	if (updated) {
		wl_signal_emit_mutable(&keyboard->events.modifiers, keyboard);
	}

	keyboard_led_update(keyboard);
}

void wyo_keyboard_init(struct wlr_keyboard *kb,
		const struct wlr_keyboard_impl *impl, const char *name) {
	*kb = (struct wlr_keyboard){
		.impl = impl,
		.keymap_fd = -1,

		// Sane defaults
		.repeat_info.rate = 25,
		.repeat_info.delay = 600,
	};
	wyo_input_device_init(&kb->base, WLR_INPUT_DEVICE_KEYBOARD, name);

	wl_signal_init(&kb->events.key);
	wl_signal_init(&kb->events.modifiers);
	wl_signal_init(&kb->events.keymap);
	wl_signal_init(&kb->events.repeat_info);
}

static void keyboard_unset_keymap_kbd(struct wlr_keyboard *kb) {
	xkb_keymap_unref(kb->keymap);
	kb->keymap = NULL;
	xkb_state_unref(kb->xkb_state);
	kb->xkb_state = NULL;
	free(kb->keymap_string);
	kb->keymap_string = NULL;
	kb->keymap_size = 0;
	if (kb->keymap_fd >= 0) {
		close(kb->keymap_fd);
	}
	kb->keymap_fd = -1;
}

void wyo_keyboard_finish(struct wlr_keyboard *kb) {
	/* Release pressed keys */
	int64_t time_msec = get_current_time_msec();
	while (kb->num_keycodes > 0) {
		struct wlr_keyboard_key_event event = {
			.time_msec = time_msec,
			.keycode = kb->keycodes[kb->num_keycodes - 1],
			.update_state = false,
			.state = WL_KEYBOARD_KEY_STATE_RELEASED,
		};
		wyo_keyboard_notify_key(kb, &event);  // updates num_keycodes
	}

	wyo_input_device_finish(&kb->base);

	assert(wl_list_empty(&kb->events.key.listener_list));
	assert(wl_list_empty(&kb->events.modifiers.listener_list));
	assert(wl_list_empty(&kb->events.keymap.listener_list));
	assert(wl_list_empty(&kb->events.repeat_info.listener_list));

	keyboard_unset_keymap_kbd(kb);
}

void wyo_keyboard_led_update(struct wlr_keyboard *kb, uint32_t leds) {
	if (kb->leds == leds) {
		return;
	}

	kb->leds = leds;

	if (kb->impl && kb->impl->led_update) {
		kb->impl->led_update(kb, leds);
	}
}

bool wyo_keyboard_set_keymap(struct wlr_keyboard *kb, struct xkb_keymap *keymap) {
	if (keymap == NULL) {
		keyboard_unset_keymap_kbd(kb);
		wl_signal_emit_mutable(&kb->events.keymap, kb);
		return true;
	}

	struct xkb_state *xkb_state = xkb_state_new(keymap);
	if (xkb_state == NULL) {
		fprintf(stderr, "Failed to create XKB state");
		return false;
	}

	char *keymap_str = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
	if (keymap_str == NULL) {
		fprintf(stderr, "Failed to get string version of keymap");
		goto error_xkb_state;
	}
	size_t keymap_size = strlen(keymap_str) + 1;

	int rw_fd = -1, ro_fd = -1;
	if (!allocate_shm_file_pair(keymap_size, &rw_fd, &ro_fd)) {
		fprintf(stderr, "Failed to allocate shm file for keymap");
		goto error_keymap_str;
	}

	void *dst = mmap(NULL, keymap_size, PROT_READ | PROT_WRITE, MAP_SHARED, rw_fd, 0);
	close(rw_fd);
	if (dst == MAP_FAILED) {
		fprintf(stderr, "mmap failed");
		close(ro_fd);
		goto error_keymap_str;
	}

	memcpy(dst, keymap_str, keymap_size);
	munmap(dst, keymap_size);

	keyboard_unset_keymap_kbd(kb);
	kb->keymap = xkb_keymap_ref(keymap);
	kb->xkb_state = xkb_state;
	kb->keymap_string = keymap_str;
	kb->keymap_size = keymap_size;
	kb->keymap_fd = ro_fd;

	const char *led_names[WLR_LED_COUNT] = {
		XKB_LED_NAME_NUM,
		XKB_LED_NAME_CAPS,
		XKB_LED_NAME_SCROLL,
		XKB_LED_NAME_COMPOSE,
		XKB_LED_NAME_KANA,
	};
	for (size_t i = 0; i < WLR_LED_COUNT; ++i) {
		kb->led_indexes[i] = xkb_map_led_get_index(kb->keymap, led_names[i]);
	}

	const char *mod_names[WLR_MODIFIER_COUNT] = {
		XKB_MOD_NAME_SHIFT,
		XKB_MOD_NAME_CAPS,
		XKB_MOD_NAME_CTRL, // "Control"
		XKB_MOD_NAME_ALT, // "Mod1"
		XKB_MOD_NAME_NUM, // "Mod2"
		"Mod3",
		XKB_MOD_NAME_LOGO, // "Mod4"
		"Mod5",
	};
	// TODO: there's also "Ctrl", "Alt"?
	for (size_t i = 0; i < WLR_MODIFIER_COUNT; ++i) {
		kb->mod_indexes[i] = xkb_map_mod_get_index(kb->keymap, mod_names[i]);
	}

	for (size_t i = 0; i < kb->num_keycodes; ++i) {
		xkb_keycode_t keycode = kb->keycodes[i] + 8;
		xkb_state_update_key(kb->xkb_state, keycode, XKB_KEY_DOWN);
	}

	keyboard_modifier_update(kb);

	wl_signal_emit_mutable(&kb->events.keymap, kb);

	return true;

error_keymap_str:
	free(keymap_str);
error_xkb_state:
	xkb_state_unref(xkb_state);
	return false;
}

void wyo_keyboard_set_repeat_info(struct wlr_keyboard *kb, int32_t rate,
		int32_t delay) {
	if (kb->repeat_info.rate == rate && kb->repeat_info.delay == delay) {
		return;
	}
	kb->repeat_info.rate = rate;
	kb->repeat_info.delay = delay;
	wl_signal_emit_mutable(&kb->events.repeat_info, kb);
}

uint32_t wyo_keyboard_get_modifiers(struct wlr_keyboard *kb) {
	xkb_mod_mask_t mask = kb->modifiers.depressed | kb->modifiers.latched;
	uint32_t modifiers = 0;
	for (size_t i = 0; i < WLR_MODIFIER_COUNT; ++i) {
		if (kb->mod_indexes[i] != XKB_MOD_INVALID &&
				(mask & (1 << kb->mod_indexes[i]))) {
			modifiers |= (1 << i);
		}
	}
	return modifiers;
}

bool wyo_keyboard_keymaps_match(struct xkb_keymap *km1,
		struct xkb_keymap *km2) {
	if (!km1 && !km2) {
		return true;
	}
	if (!km1 || !km2) {
		return false;
	}
	char *km1_str = xkb_keymap_get_as_string(km1, XKB_KEYMAP_FORMAT_TEXT_V1);
	char *km2_str = xkb_keymap_get_as_string(km2, XKB_KEYMAP_FORMAT_TEXT_V1);
	bool result = strcmp(km1_str, km2_str) == 0;
	free(km1_str);
	free(km2_str);
	return result;
}

struct wlr_pointer *wyo_pointer_from_input_device(
		struct wlr_input_device *input_device) {
	assert(input_device->type == WLR_INPUT_DEVICE_POINTER);
	return wl_container_of(input_device, (struct wlr_pointer *)NULL, base);
}

void wyo_pointer_init(struct wlr_pointer *pointer,
		const struct wlr_pointer_impl *impl, const char *name) {
	*pointer = (struct wlr_pointer){
		.impl = impl,
	};
	wyo_input_device_init(&pointer->base, WLR_INPUT_DEVICE_POINTER, name);

	wl_signal_init(&pointer->events.motion);
	wl_signal_init(&pointer->events.motion_absolute);
	wl_signal_init(&pointer->events.button);
	wl_signal_init(&pointer->events.axis);
	wl_signal_init(&pointer->events.frame);
	wl_signal_init(&pointer->events.swipe_begin);
	wl_signal_init(&pointer->events.swipe_update);
	wl_signal_init(&pointer->events.swipe_end);
	wl_signal_init(&pointer->events.pinch_begin);
	wl_signal_init(&pointer->events.pinch_update);
	wl_signal_init(&pointer->events.pinch_end);
	wl_signal_init(&pointer->events.hold_begin);
	wl_signal_init(&pointer->events.hold_end);
}

void wyo_pointer_finish(struct wlr_pointer *pointer) {
	int64_t time_msec = get_current_time_msec();
	while (pointer->button_count > 0) {
		struct wlr_pointer_button_event event = {
			.pointer = pointer,
			.time_msec = time_msec,
			.button = pointer->buttons[pointer->button_count - 1],
			.state = WL_POINTER_BUTTON_STATE_RELEASED,
		};
		wyo_pointer_notify_button(pointer, &event);
	}

	wyo_input_device_finish(&pointer->base);

	assert(wl_list_empty(&pointer->events.motion.listener_list));
	assert(wl_list_empty(&pointer->events.motion_absolute.listener_list));
	assert(wl_list_empty(&pointer->events.button.listener_list));
	assert(wl_list_empty(&pointer->events.axis.listener_list));
	assert(wl_list_empty(&pointer->events.frame.listener_list));
	assert(wl_list_empty(&pointer->events.swipe_begin.listener_list));
	assert(wl_list_empty(&pointer->events.swipe_update.listener_list));
	assert(wl_list_empty(&pointer->events.swipe_end.listener_list));
	assert(wl_list_empty(&pointer->events.pinch_begin.listener_list));
	assert(wl_list_empty(&pointer->events.pinch_update.listener_list));
	assert(wl_list_empty(&pointer->events.pinch_end.listener_list));
	assert(wl_list_empty(&pointer->events.hold_begin.listener_list));
	assert(wl_list_empty(&pointer->events.hold_end.listener_list));

	free(pointer->output_name);
}

void wyo_pointer_notify_button(struct wlr_pointer *pointer,
		struct wlr_pointer_button_event *event) {
	if (event->state == WL_POINTER_BUTTON_STATE_PRESSED) {
		set_add(pointer->buttons, &pointer->button_count,
			WLR_POINTER_BUTTONS_CAP, event->button);
	} else {
		set_remove(pointer->buttons, &pointer->button_count,
			WLR_POINTER_BUTTONS_CAP, event->button);
	}

	wl_signal_emit_mutable(&pointer->events.button, event);
}

struct wlr_switch *wyo_switch_from_input_device(
		struct wlr_input_device *input_device) {
	assert(input_device->type == WLR_INPUT_DEVICE_SWITCH);
	return wl_container_of(input_device, (struct wlr_switch *)NULL, base);
}

void wyo_switch_init(struct wlr_switch *switch_device,
		const struct wlr_switch_impl *impl, const char *name) {
	*switch_device = (struct wlr_switch){
		.impl = impl,
	};
	wyo_input_device_init(&switch_device->base, WLR_INPUT_DEVICE_SWITCH, name);

	wl_signal_init(&switch_device->events.toggle);
}

void wyo_switch_finish(struct wlr_switch *switch_device) {
	wyo_input_device_finish(&switch_device->base);

	assert(wl_list_empty(&switch_device->events.toggle.listener_list));
}

struct wlr_touch *wyo_touch_from_input_device(
		struct wlr_input_device *input_device) {
	assert(input_device->type == WLR_INPUT_DEVICE_TOUCH);
	return wl_container_of(input_device, (struct wlr_touch *)NULL, base);
}

void wyo_touch_init(struct wlr_touch *touch,
		const struct wlr_touch_impl *impl, const char *name) {
	*touch = (struct wlr_touch){
		.impl = impl,
	};
	wyo_input_device_init(&touch->base, WLR_INPUT_DEVICE_TOUCH, name);

	wl_signal_init(&touch->events.down);
	wl_signal_init(&touch->events.up);
	wl_signal_init(&touch->events.motion);
	wl_signal_init(&touch->events.cancel);
	wl_signal_init(&touch->events.frame);
}

void wyo_touch_finish(struct wlr_touch *touch) {
	wyo_input_device_finish(&touch->base);

	assert(wl_list_empty(&touch->events.down.listener_list));
	assert(wl_list_empty(&touch->events.up.listener_list));
	assert(wl_list_empty(&touch->events.motion.listener_list));
	assert(wl_list_empty(&touch->events.cancel.listener_list));
	assert(wl_list_empty(&touch->events.frame.listener_list));

	free(touch->output_name);
}

struct wlr_tablet *wyo_tablet_from_input_device(
		struct wlr_input_device *input_device) {
	assert(input_device->type == WLR_INPUT_DEVICE_TABLET);
	return wl_container_of(input_device, (struct wlr_tablet *)NULL, base);
}

void wyo_tablet_init(struct wlr_tablet *tablet,
		const struct wlr_tablet_impl *impl, const char *name) {
	*tablet = (struct wlr_tablet){
		.impl = impl,
	};
	wyo_input_device_init(&tablet->base, WLR_INPUT_DEVICE_TABLET, name);

	wl_signal_init(&tablet->events.axis);
	wl_signal_init(&tablet->events.proximity);
	wl_signal_init(&tablet->events.tip);
	wl_signal_init(&tablet->events.button);

	wl_array_init(&tablet->paths);
}

void wyo_tablet_finish(struct wlr_tablet *tablet) {
	wyo_input_device_finish(&tablet->base);

	assert(wl_list_empty(&tablet->events.axis.listener_list));
	assert(wl_list_empty(&tablet->events.proximity.listener_list));
	assert(wl_list_empty(&tablet->events.tip.listener_list));
	assert(wl_list_empty(&tablet->events.button.listener_list));

	char **path_ptr;
	wl_array_for_each(path_ptr, &tablet->paths) {
		free(*path_ptr);
	}
	wl_array_release(&tablet->paths);
}

struct wlr_tablet_pad *wyo_tablet_pad_from_input_device(
		struct wlr_input_device *input_device) {
	assert(input_device->type == WLR_INPUT_DEVICE_TABLET_PAD);
	return wl_container_of(input_device, (struct wlr_tablet_pad *)NULL, base);
}

void wyo_tablet_pad_init(struct wlr_tablet_pad *pad,
		const struct wlr_tablet_pad_impl *impl, const char *name) {
	*pad = (struct wlr_tablet_pad){
		.impl = impl,
	};
	wyo_input_device_init(&pad->base, WLR_INPUT_DEVICE_TABLET_PAD, name);

	wl_signal_init(&pad->events.button);
	wl_signal_init(&pad->events.ring);
	wl_signal_init(&pad->events.strip);
	wl_signal_init(&pad->events.attach_tablet);

	wl_list_init(&pad->groups);
	wl_array_init(&pad->paths);
}

void wyo_tablet_pad_finish(struct wlr_tablet_pad *pad) {
	wyo_input_device_finish(&pad->base);

	assert(wl_list_empty(&pad->events.button.listener_list));
	assert(wl_list_empty(&pad->events.ring.listener_list));
	assert(wl_list_empty(&pad->events.strip.listener_list));
	assert(wl_list_empty(&pad->events.attach_tablet.listener_list));

	char **path_ptr;
	wl_array_for_each(path_ptr, &pad->paths) {
		free(*path_ptr);
	}
	wl_array_release(&pad->paths);

	/* TODO: wyo_tablet_pad should own its wyo_tablet_pad_group */
	if (!wl_list_empty(&pad->groups)) {
		fprintf(stderr, "wyo_tablet_pad groups is not empty");
	}
}

#pragma GCC diagnostic pop

/* Tablet v2 (zwp_tablet_manager_v2), ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

struct wlr_tablet_seat_v2 {
	struct wl_list link;
	struct wyo_seat *wlr_seat;
	struct wlr_tablet_manager_v2 *manager;

	struct wl_list tablets;
	struct wl_list tools;
	struct wl_list pads;

	struct wl_list clients;

	struct wl_listener seat_destroy;
};

struct wlr_tablet_seat_client_v2 {
	struct wl_list seat_link;
	struct wl_list client_link;
	struct wl_client *wl_client;
	struct wl_resource *resource;

	struct wlr_tablet_manager_client_v2 *client;
	struct wyo_seat_client *seat_client;

	struct wl_listener seat_client_destroy;

	struct wl_list tools;
	struct wl_list tablets;
	struct wl_list pads;
};

struct wlr_tablet_client_v2 {
	struct wl_list seat_link;
	struct wl_list tablet_link;
	struct wl_client *client;
	struct wl_resource *resource;
};

struct wlr_tablet_pad_client_v2 {
	struct wl_list seat_link;
	struct wl_list pad_link;
	struct wl_client *client;
	struct wl_resource *resource;
	struct wlr_tablet_v2_tablet_pad *pad;
	struct wlr_tablet_seat_client_v2 *seat;

	size_t button_count;

	size_t group_count;
	struct wl_resource **groups;

	size_t ring_count;
	struct wl_resource **rings;

	size_t strip_count;
	struct wl_resource **strips;
};

struct wlr_tablet_tool_client_v2 {
	struct wl_list seat_link;
	struct wl_list tool_link;
	struct wl_client *client;
	struct wl_resource *resource;
	struct wlr_tablet_v2_tablet_tool *tool;
	struct wlr_tablet_seat_client_v2 *seat;

	struct wl_event_source *frame_source;
};

struct wlr_tablet_seat_v2 *tab_get_or_create_tablet_seat(
	struct wlr_tablet_manager_v2 *manager, struct wyo_seat *wlr_seat);
void tab_add_tablet_client(struct wlr_tablet_seat_client_v2 *seat, struct wlr_tablet_v2_tablet *tablet);
void tab_add_tablet_pad_client(struct wlr_tablet_seat_client_v2 *seat, struct wlr_tablet_v2_tablet_pad *pad);
void tab_add_tablet_tool_client(struct wlr_tablet_seat_client_v2 *seat, struct wlr_tablet_v2_tablet_tool *tool);
void tab_destroy_tablet_v2(struct wl_resource *resource);
void tab_destroy_tablet_pad_v2(struct wl_resource *resource);
void tab_destroy_tablet_tool_v2(struct wl_resource *resource);
struct wlr_tablet_seat_client_v2 *tablet_seat_tab_client_from_resource(struct wl_resource *resource);
void tablet_seat_tab_client_v2_destroy(struct wl_resource *resource);
struct wlr_tablet_client_v2 *tablet_client_tab_from_resource(struct wl_resource *resource);
struct wlr_tablet_pad_client_v2 *tablet_pad_tab_client_from_resource(struct wl_resource *resource);
struct wlr_tablet_tool_client_v2 *tablet_tool_tab_client_from_resource(struct wl_resource *resource);
void wyo_send_tablet_v2_tablet_tool_proximity_in(struct wlr_tablet_v2_tablet_tool *tool, struct wlr_tablet_v2_tablet *tablet, struct wyo_surface *surface);
void wyo_send_tablet_v2_tablet_tool_proximity_out(struct wlr_tablet_v2_tablet_tool *tool);
void wyo_send_tablet_v2_tablet_tool_down(struct wlr_tablet_v2_tablet_tool *tool);
void wyo_send_tablet_v2_tablet_tool_up(struct wlr_tablet_v2_tablet_tool *tool);
void wyo_send_tablet_v2_tablet_tool_motion(struct wlr_tablet_v2_tablet_tool *tool, double x, double y);
void wyo_send_tablet_v2_tablet_tool_pressure(struct wlr_tablet_v2_tablet_tool *tool, double pressure);
void wyo_send_tablet_v2_tablet_tool_distance(struct wlr_tablet_v2_tablet_tool *tool, double distance);
void wyo_send_tablet_v2_tablet_tool_tilt(struct wlr_tablet_v2_tablet_tool *tool, double x, double y);
void wyo_send_tablet_v2_tablet_tool_rotation(struct wlr_tablet_v2_tablet_tool *tool, double degrees);
void wyo_send_tablet_v2_tablet_tool_slider(struct wlr_tablet_v2_tablet_tool *tool, double position);
void wyo_send_tablet_v2_tablet_tool_wheel(struct wlr_tablet_v2_tablet_tool *tool, double degrees, int32_t clicks);
void wyo_send_tablet_v2_tablet_tool_button(struct wlr_tablet_v2_tablet_tool *tool, uint32_t button, enum zwp_tablet_pad_v2_button_state state);
uint32_t wyo_send_tablet_v2_tablet_pad_enter(struct wlr_tablet_v2_tablet_pad *pad, struct wlr_tablet_v2_tablet *tablet, struct wyo_surface *surface);
void wyo_send_tablet_v2_tablet_pad_button(struct wlr_tablet_v2_tablet_pad *pad, size_t button, uint32_t time, enum zwp_tablet_pad_v2_button_state state);
void wyo_send_tablet_v2_tablet_pad_strip(struct wlr_tablet_v2_tablet_pad *pad, uint32_t strip, double position, bool finger, uint32_t time);
void wyo_send_tablet_v2_tablet_pad_ring(struct wlr_tablet_v2_tablet_pad *pad, uint32_t ring, double position, bool finger, uint32_t time);
uint32_t wyo_send_tablet_v2_tablet_pad_leave(struct wlr_tablet_v2_tablet_pad *pad, struct wyo_surface *surface);
uint32_t wyo_send_tablet_v2_tablet_pad_mode(struct wlr_tablet_v2_tablet_pad *pad, size_t group, uint32_t mode, uint32_t time);
void wyo_tablet_tool_v2_start_grab(struct wlr_tablet_v2_tablet_tool *tool, struct wlr_tablet_tool_v2_grab *grab);
void wyo_tablet_tool_v2_end_grab(struct wlr_tablet_v2_tablet_tool *tool);
bool wyo_tablet_tool_v2_has_implicit_grab(struct wlr_tablet_v2_tablet_tool *tool);
void wyo_tablet_tool_v2_start_implicit_grab(struct wlr_tablet_v2_tablet_tool *tool);
void wyo_tablet_v2_start_grab(struct wlr_tablet_v2_tablet_pad *pad, struct wlr_tablet_pad_v2_grab *grab);
void wyo_tablet_v2_end_grab(struct wlr_tablet_v2_tablet_pad *pad);

#define TABLET_MANAGER_VERSION 1


struct wlr_tablet_manager_client_v2 {
	struct wl_list link;
	struct wl_client *client;
	struct wl_resource *resource;
	struct wlr_tablet_manager_v2 *manager;

	struct wl_list tablet_seats; // wlr_tablet_seat_client_v2.link
};

static void tablet_seat_tab_destroy(struct wlr_tablet_seat_v2 *seat) {
	struct wlr_tablet_seat_client_v2 *client, *client_tmp;
	wl_list_for_each_safe(client, client_tmp, &seat->clients, seat_link) {
		tablet_seat_tab_client_v2_destroy(client->resource);
	}

	wl_list_remove(&seat->link);
	wl_list_remove(&seat->seat_destroy.link);
	free(seat);
}

static void tab_handle_wlr_seat_destroy(struct wl_listener *listener, void *data) {
	struct wlr_tablet_seat_v2 *seat =
		wl_container_of(listener, seat, seat_destroy);
	tablet_seat_tab_destroy(seat);
}

static struct wlr_tablet_seat_v2 *tab_create_tablet_seat(
		struct wlr_tablet_manager_v2 *manager,
		struct wyo_seat *wlr_seat) {
	struct wlr_tablet_seat_v2 *tablet_seat = calloc(1, sizeof(*tablet_seat));
	if (!tablet_seat) {
		return NULL;
	}

	tablet_seat->manager = manager;
	tablet_seat->wlr_seat = wlr_seat;

	wl_list_init(&tablet_seat->clients);

	wl_list_init(&tablet_seat->tablets);
	wl_list_init(&tablet_seat->tools);
	wl_list_init(&tablet_seat->pads);

	tablet_seat->seat_destroy.notify = tab_handle_wlr_seat_destroy;
	wl_signal_add(&wlr_seat->events.destroy, &tablet_seat->seat_destroy);

	wl_list_insert(&manager->seats, &tablet_seat->link);
	return tablet_seat;
}

struct wlr_tablet_seat_v2 *tab_get_or_create_tablet_seat(
		struct wlr_tablet_manager_v2 *manager,
		struct wyo_seat *wlr_seat) {
	struct wlr_tablet_seat_v2 *pos;
	wl_list_for_each(pos, &manager->seats, link) {
		if (pos->wlr_seat == wlr_seat) {
			return pos;
		}
	}

	return tab_create_tablet_seat(manager, wlr_seat);
}

static void tablet_seat_tab_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zwp_tablet_seat_v2_interface tab_seat_impl = {
	.destroy = tablet_seat_tab_handle_destroy,
};

struct wlr_tablet_seat_client_v2 *tablet_seat_tab_client_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &zwp_tablet_seat_v2_interface,
		&tab_seat_impl));
	return wl_resource_get_user_data(resource);
}

void tablet_seat_tab_client_v2_destroy(struct wl_resource *resource) {
	struct wlr_tablet_seat_client_v2 *seat = tablet_seat_tab_client_from_resource(resource);
	if (!seat) {
		return;
	}

	struct wlr_tablet_client_v2 *tablet;
	struct wlr_tablet_client_v2 *tmp_tablet;
	wl_list_for_each_safe(tablet, tmp_tablet, &seat->tablets, seat_link) {
		tab_destroy_tablet_v2(tablet->resource);
	}

	struct wlr_tablet_pad_client_v2 *pad;
	struct wlr_tablet_pad_client_v2 *tmp_pad;
	wl_list_for_each_safe(pad, tmp_pad, &seat->pads, seat_link) {
		tab_destroy_tablet_pad_v2(pad->resource);
	}

	struct wlr_tablet_tool_client_v2 *tool;
	struct wlr_tablet_tool_client_v2 *tmp_tool;
	wl_list_for_each_safe(tool, tmp_tool, &seat->tools, seat_link) {
		tab_destroy_tablet_tool_v2(tool->resource);
	}

	wl_list_remove(&seat->seat_link);
	wl_list_remove(&seat->client_link);
	wl_list_remove(&seat->seat_client_destroy.link);

	free(seat);
	wl_resource_set_user_data(resource, NULL);
}

static void tab_handle_seat_client_destroy(struct wl_listener *listener, void *data) {
	struct wlr_tablet_seat_client_v2 *seat =
		wl_container_of(listener, seat, seat_client_destroy);
	tablet_seat_tab_client_v2_destroy(seat->resource);
}

static void tablet_manager_tab_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static struct wlr_tablet_manager_client_v2 *tablet_manager_tab_client_from_resource(
	struct wl_resource *resource);

static void tab_get_tablet_seat(struct wl_client *wl_client, struct wl_resource *resource,
		uint32_t id, struct wl_resource *seat_resource) {
	struct wlr_tablet_manager_client_v2 *manager =
		tablet_manager_tab_client_from_resource(resource);
	if (!manager) {
		/* Inert manager, just set up the resource for later
		 * destruction, without allocations or advertising things
		 */
		wl_resource_set_implementation(seat_resource, &tab_seat_impl, NULL,
			tablet_seat_tab_client_v2_destroy);
		return;
	}
	struct wl_resource *tablet_seat_tab_resource = wl_resource_create(wl_client,
		&zwp_tablet_seat_v2_interface, TABLET_MANAGER_VERSION, id);
	if (tablet_seat_tab_resource == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}
	wl_resource_set_implementation(tablet_seat_tab_resource, &tab_seat_impl, NULL,
		tablet_seat_tab_client_v2_destroy);

	struct wyo_seat_client *seat = wyo_seat_client_from_resource(seat_resource);
	if (seat == NULL) {
		return;
	}
	struct wlr_tablet_seat_v2 *tablet_seat =
		tab_get_or_create_tablet_seat(manager->manager, seat->seat);

	if (!tablet_seat) { // This can only happen when we ran out of memory
		wl_client_post_no_memory(wl_client);
		return;
	}

	struct wlr_tablet_seat_client_v2 *seat_client = calloc(1, sizeof(*seat_client));
	if (seat_client == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}

	seat_client->resource = tablet_seat_tab_resource;
	seat_client->seat_client = seat;
	seat_client->client = manager;
	seat_client->wl_client = wl_client;
	wl_list_init(&seat_client->tools);
	wl_list_init(&seat_client->tablets);
	wl_list_init(&seat_client->pads);
	wl_resource_set_user_data(tablet_seat_tab_resource, seat_client);

	seat_client->seat_client_destroy.notify = tab_handle_seat_client_destroy;
	wl_signal_add(&seat->events.destroy, &seat_client->seat_client_destroy);

	wl_list_insert(&manager->tablet_seats, &seat_client->client_link);
	wl_list_insert(&tablet_seat->clients, &seat_client->seat_link);

	// We need to emit the devices already on the seat
	struct wlr_tablet_v2_tablet *tablet_pos;
	wl_list_for_each(tablet_pos, &tablet_seat->tablets, link) {
		tab_add_tablet_client(seat_client, tablet_pos);
	}

	struct wlr_tablet_v2_tablet_pad *pad_pos;
	wl_list_for_each(pad_pos, &tablet_seat->pads, link) {
		tab_add_tablet_pad_client(seat_client, pad_pos);
	}

	struct wlr_tablet_v2_tablet_tool *tool_pos;
	wl_list_for_each(tool_pos, &tablet_seat->tools, link) {
		tab_add_tablet_tool_client(seat_client, tool_pos);
	}
}

static const struct zwp_tablet_manager_v2_interface tab_manager_impl = {
	.get_tablet_seat = tab_get_tablet_seat,
	.destroy = tablet_manager_tab_destroy,
};

static struct wlr_tablet_manager_client_v2 *tablet_manager_tab_client_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &zwp_tablet_manager_v2_interface,
		&tab_manager_impl));
	return wl_resource_get_user_data(resource);
}

static void wlr_tablet_manager_v2_destroy(struct wl_resource *resource) {
	struct wlr_tablet_manager_client_v2 *client =
		tablet_manager_tab_client_from_resource(resource);
	if (!client) {
		return;
	}

	struct wlr_tablet_seat_client_v2 *pos;
	struct wlr_tablet_seat_client_v2 *tmp;
	wl_list_for_each_safe(pos, tmp, &client->tablet_seats, client_link) {
		tablet_seat_tab_client_v2_destroy(pos->resource);
	}

	wl_list_remove(&client->link);

	free(client);
	wl_resource_set_user_data(resource, NULL);
}

static void tablet_v2_bind(struct wl_client *wl_client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_tablet_manager_v2 *manager = data;

	struct wlr_tablet_manager_client_v2 *client = calloc(1, sizeof(*client));
	if (client == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}

	wl_list_init(&client->tablet_seats);

	client->resource =
		wl_resource_create(wl_client, &zwp_tablet_manager_v2_interface, version, id);
	if (client->resource == NULL) {
		free(client);
		wl_client_post_no_memory(wl_client);
		return;
	}
	client->client = wl_client;
	client->manager = manager;

	wl_resource_set_implementation(client->resource, &tab_manager_impl, client,
		wlr_tablet_manager_v2_destroy);
	wl_list_insert(&manager->clients, &client->link);
}

static void tab_handle_display_destroy(struct wl_listener *listener, void *data) {
	struct wlr_tablet_manager_v2 *manager =
		wl_container_of(listener, manager, display_destroy);
	wl_signal_emit_mutable(&manager->events.destroy, manager);

	assert(wl_list_empty(&manager->events.destroy.listener_list));

	wl_list_remove(&manager->display_destroy.link);

	struct wlr_tablet_seat_v2 *seat, *tmp;
	wl_list_for_each_safe(seat, tmp, &manager->seats, link) {
		tablet_seat_tab_destroy(seat);
	}

	wl_global_destroy(manager->wl_global);
	free(manager);
}

struct wlr_tablet_manager_v2 *wyo_tablet_v2_create(struct wl_display *display) {
	struct wlr_tablet_manager_v2 *tablet = calloc(1, sizeof(*tablet));
	if (!tablet) {
		return NULL;
	}

	tablet->wl_global = wl_global_create(display,
		&zwp_tablet_manager_v2_interface, TABLET_MANAGER_VERSION,
		tablet, tablet_v2_bind);
	if (tablet->wl_global == NULL) {
		free(tablet);
		return NULL;
	}

	wl_signal_init(&tablet->events.destroy);

	wl_list_init(&tablet->clients);
	wl_list_init(&tablet->seats);

	tablet->display_destroy.notify = tab_handle_display_destroy;
	wl_display_add_destroy_listener(display, &tablet->display_destroy);

	return tablet;
}
void tab_destroy_tablet_v2(struct wl_resource *resource) {
	struct wlr_tablet_client_v2 *tablet = tablet_client_tab_from_resource(resource);

	if (!tablet) {
		return;
	}

	wl_list_remove(&tablet->seat_link);
	wl_list_remove(&tablet->tablet_link);
	free(tablet);
	wl_resource_set_user_data(resource, NULL);
}

static void tab_handle_tablet_v2_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zwp_tablet_v2_interface tab_tablet_impl = {
	.destroy = tab_handle_tablet_v2_destroy,
};

static void tab_handle_wlr_tablet_destroy(struct wl_listener *listener, void *data) {
	struct wlr_tablet_v2_tablet *tablet =
		wl_container_of(listener, tablet, tablet_destroy);

	struct wlr_tablet_client_v2 *pos;
	struct wlr_tablet_client_v2 *tmp;
	wl_list_for_each_safe(pos, tmp, &tablet->clients, tablet_link) {
		zwp_tablet_v2_send_removed(pos->resource);
	}

	wl_list_remove(&tablet->clients);
	wl_list_remove(&tablet->link);
	wl_list_remove(&tablet->tablet_destroy.link);
	free(tablet);
}

struct wlr_tablet_v2_tablet *wyo_tablet_create(
		struct wlr_tablet_manager_v2 *manager,
		struct wyo_seat *wlr_seat,
		struct wlr_input_device *wlr_device) {
	assert(wlr_device->type == WLR_INPUT_DEVICE_TABLET);
	struct wlr_tablet_seat_v2 *seat = tab_get_or_create_tablet_seat(manager, wlr_seat);
	if (!seat) {
		return NULL;
	}
	struct wlr_tablet *wlr_tablet = wyo_tablet_from_input_device(wlr_device);
	struct wlr_tablet_v2_tablet *tablet = calloc(1, sizeof(*tablet));
	if (!tablet) {
		return NULL;
	}

	tablet->wlr_tablet = wlr_tablet;
	tablet->wlr_device = wlr_device;
	wl_list_init(&tablet->clients);


	tablet->tablet_destroy.notify = tab_handle_wlr_tablet_destroy;
	wl_signal_add(&wlr_device->events.destroy, &tablet->tablet_destroy);
	wl_list_insert(&seat->tablets, &tablet->link);

	// We need to create a tablet client for all clients on the seat
	struct wlr_tablet_seat_client_v2 *pos;
	wl_list_for_each(pos, &seat->clients, seat_link) {
		// Tell the clients about the new tool
		tab_add_tablet_client(pos, tablet);
	}

	return tablet;
}


void tab_add_tablet_client(struct wlr_tablet_seat_client_v2 *seat,
		struct wlr_tablet_v2_tablet *tablet) {
	struct wlr_tablet_client_v2 *client = calloc(1, sizeof(*client));
	if (!client) {
		return;
	}

	uint32_t version = wl_resource_get_version(seat->resource);
	client->resource =
		wl_resource_create(seat->wl_client, &zwp_tablet_v2_interface,
			version, 0);
	if (!client->resource) {
		wl_resource_post_no_memory(seat->resource);
		free(client);
		return;
	}
	wl_resource_set_implementation(client->resource, &tab_tablet_impl,
		client, tab_destroy_tablet_v2);
	zwp_tablet_seat_v2_send_tablet_added(seat->resource, client->resource);

	if (tablet->wlr_tablet->base.name) {
		zwp_tablet_v2_send_name(client->resource,
			tablet->wlr_tablet->base.name);
	}
	if (tablet->wlr_tablet->usb_vendor_id != 0) {
		zwp_tablet_v2_send_id(client->resource,
			tablet->wlr_tablet->usb_vendor_id, tablet->wlr_tablet->usb_product_id);
	}

	const char **path_ptr;
	wl_array_for_each(path_ptr, &tablet->wlr_tablet->paths) {
		zwp_tablet_v2_send_path(client->resource, *path_ptr);
	}

	zwp_tablet_v2_send_done(client->resource);

	client->client = seat->wl_client;
	wl_list_insert(&seat->tablets, &client->seat_link);
	wl_list_insert(&tablet->clients, &client->tablet_link);
}


struct wlr_tablet_client_v2 *tablet_client_tab_from_resource(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &zwp_tablet_v2_interface,
		&tab_tablet_impl));
	return wl_resource_get_user_data(resource);
}
static const struct wlr_tablet_tool_v2_grab_interface tab_default_tool_grab_interface;

static void tablet_tool_tab_cursor_surface_handle_commit(struct wyo_surface *surface) {
	pixman_region32_clear(&surface->input_region);
	if (wyo_surface_has_buffer(surface)) {
		wyo_surface_map(surface);
	}
}

static const struct wyo_surface_role tablet_tool_tab_cursor_surface_role = {
	.name = "wp_tablet_tool-cursor",
	.no_object = true,
	.commit = tablet_tool_tab_cursor_surface_handle_commit,
};

static void tab_handle_tablet_tool_v2_set_cursor(struct wl_client *client,
		struct wl_resource *resource, uint32_t serial,
		struct wl_resource *surface_resource,
		int32_t hotspot_x, int32_t hotspot_y) {
	struct wlr_tablet_tool_client_v2 *tool = tablet_tool_tab_client_from_resource(resource);
	if (!tool || !tool->tool) {
		return;
	}

	struct wyo_surface *surface = NULL;
	if (surface_resource != NULL) {
		surface = wyo_surface_from_resource(surface_resource);
		if (!wyo_surface_set_role(surface, &tablet_tool_tab_cursor_surface_role,
				surface_resource, ZWP_TABLET_TOOL_V2_ERROR_ROLE)) {
			return;
		}

		tablet_tool_tab_cursor_surface_handle_commit(surface);
	}

	struct wlr_tablet_v2_event_cursor evt = {
		.surface = (struct wlr_surface *)surface,
		.serial = serial,
		.hotspot_x = hotspot_x,
		.hotspot_y = hotspot_y,
		.seat_client = (struct wlr_seat_client *)tool->seat->seat_client,
	};

	wl_signal_emit_mutable(&tool->tool->events.set_cursor, &evt);
}

static void tab_handle_tablet_tool_v2_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}
static const struct zwp_tablet_tool_v2_interface tablet_tool_tab_impl = {
	.set_cursor = tab_handle_tablet_tool_v2_set_cursor,
	.destroy = tab_handle_tablet_tool_v2_destroy,
};

static enum zwp_tablet_tool_v2_type tab_tablet_type_from_wlr_type(
		enum wlr_tablet_tool_type wlr_type) {
	switch(wlr_type) {
	case WLR_TABLET_TOOL_TYPE_ERASER:
		return ZWP_TABLET_TOOL_V2_TYPE_ERASER;
	case WLR_TABLET_TOOL_TYPE_BRUSH:
		return ZWP_TABLET_TOOL_V2_TYPE_BRUSH;
	case WLR_TABLET_TOOL_TYPE_PENCIL:
		return ZWP_TABLET_TOOL_V2_TYPE_PENCIL;
	case WLR_TABLET_TOOL_TYPE_AIRBRUSH:
		return ZWP_TABLET_TOOL_V2_TYPE_AIRBRUSH;
	case WLR_TABLET_TOOL_TYPE_MOUSE:
		return ZWP_TABLET_TOOL_V2_TYPE_MOUSE;
	case WLR_TABLET_TOOL_TYPE_LENS:
		return ZWP_TABLET_TOOL_V2_TYPE_LENS;
	case WLR_TABLET_TOOL_TYPE_TOTEM:
		// missing in the protocol, see:
		// https://gitlab.freedesktop.org/wayland/wayland-protocols/-/issues/19
		// Fall through to PEN instead of aborting the compositor.
	case WLR_TABLET_TOOL_TYPE_PEN:
		return ZWP_TABLET_TOOL_V2_TYPE_PEN;
	default:
		return ZWP_TABLET_TOOL_V2_TYPE_PEN;
	}
}

void tab_destroy_tablet_tool_v2(struct wl_resource *resource) {
	struct wlr_tablet_tool_client_v2 *client =
		tablet_tool_tab_client_from_resource(resource);

	if (!client) {
		return;
	}

	if (client->frame_source) {
		wl_event_source_remove(client->frame_source);
	}

	if (client->tool && client->tool->current_client == (struct wlr_tablet_tool_client_v2 *)client) {
		wl_list_remove(&client->tool->surface_destroy.link);
		wl_list_init(&client->tool->surface_destroy.link);
		client->tool->current_client = NULL;
		client->tool->focused_surface = NULL;
	}

	wl_list_remove(&client->seat_link);
	wl_list_remove(&client->tool_link);
	free(client);

	wl_resource_set_user_data(resource, NULL);
}

void tab_add_tablet_tool_client(struct wlr_tablet_seat_client_v2 *seat,
		struct wlr_tablet_v2_tablet_tool *tool) {
	struct wlr_tablet_tool_client_v2 *client = calloc(1, sizeof(*client));
	if (!client) {
		return;
	}
	client->tool = tool;
	client->seat = seat;

	uint32_t version = wl_resource_get_version(seat->resource);
	client->resource = wl_resource_create(seat->wl_client,
		&zwp_tablet_tool_v2_interface, version, 0);
	if (!client->resource) {
		free(client);
		return;
	}
	wl_resource_set_implementation(client->resource, &tablet_tool_tab_impl,
		client, tab_destroy_tablet_tool_v2);
	zwp_tablet_seat_v2_send_tool_added(seat->resource, client->resource);

	// Send the expected events
	if (tool->wlr_tool->hardware_serial) {
			zwp_tablet_tool_v2_send_hardware_serial(
			client->resource,
			tool->wlr_tool->hardware_serial >> 32,
			tool->wlr_tool->hardware_serial & 0xFFFFFFFF);
	}
	if (tool->wlr_tool->hardware_wacom) {
			zwp_tablet_tool_v2_send_hardware_id_wacom(
			client->resource,
			tool->wlr_tool->hardware_wacom >> 32,
			tool->wlr_tool->hardware_wacom & 0xFFFFFFFF);
	}
	zwp_tablet_tool_v2_send_type(client->resource,
		tab_tablet_type_from_wlr_type(tool->wlr_tool->type));

	if (tool->wlr_tool->tilt) {
		zwp_tablet_tool_v2_send_capability(client->resource,
			ZWP_TABLET_TOOL_V2_CAPABILITY_TILT);
	}

	if (tool->wlr_tool->pressure) {
		zwp_tablet_tool_v2_send_capability(client->resource,
			ZWP_TABLET_TOOL_V2_CAPABILITY_PRESSURE);
	}

	if (tool->wlr_tool->distance) {
		zwp_tablet_tool_v2_send_capability(client->resource,
			ZWP_TABLET_TOOL_V2_CAPABILITY_DISTANCE);
	}

	if (tool->wlr_tool->rotation) {
		zwp_tablet_tool_v2_send_capability(client->resource,
			ZWP_TABLET_TOOL_V2_CAPABILITY_ROTATION);
	}

	if (tool->wlr_tool->slider) {
		zwp_tablet_tool_v2_send_capability(client->resource,
			ZWP_TABLET_TOOL_V2_CAPABILITY_SLIDER);
	}

	if (tool->wlr_tool->wheel) {
		zwp_tablet_tool_v2_send_capability(client->resource,
			ZWP_TABLET_TOOL_V2_CAPABILITY_WHEEL);
	}

	zwp_tablet_tool_v2_send_done(client->resource);

	client->client = seat->wl_client;
	wl_list_insert(&seat->tools, &client->seat_link);
	wl_list_insert(&tool->clients, &client->tool_link);
}

static void tab_handle_wlr_tablet_tool_destroy(struct wl_listener *listener, void *data) {
	struct wlr_tablet_v2_tablet_tool *tool =
		wl_container_of(listener, tool, tool_destroy);

	struct wlr_tablet_tool_client_v2 *pos;
	struct wlr_tablet_tool_client_v2 *tmp;
	wl_list_for_each_safe(pos, tmp, &tool->clients, tool_link) {
		zwp_tablet_tool_v2_send_removed(pos->resource);
		pos->tool = NULL;
	}

	wl_list_remove(&tool->clients);
	wl_list_remove(&tool->link);
	wl_list_remove(&tool->tool_destroy.link);
	wl_list_remove(&tool->events.set_cursor.listener_list);
	wl_list_remove(&tool->surface_destroy.link);
	free(tool);
}

struct wlr_tablet_v2_tablet_tool *wyo_tablet_tool_create(
		struct wlr_tablet_manager_v2 *manager,
		struct wyo_seat *wlr_seat,
		struct wlr_tablet_tool *wlr_tool) {
	switch (wlr_tool->type) {
	case WLR_TABLET_TOOL_TYPE_PEN:
	case WLR_TABLET_TOOL_TYPE_ERASER:
	case WLR_TABLET_TOOL_TYPE_BRUSH:
	case WLR_TABLET_TOOL_TYPE_PENCIL:
	case WLR_TABLET_TOOL_TYPE_AIRBRUSH:
	case WLR_TABLET_TOOL_TYPE_MOUSE:
	case WLR_TABLET_TOOL_TYPE_LENS:
		/* supported */
		break;
	default:
		/* Unsupported */
		return NULL;
	}

	struct wlr_tablet_seat_v2 *seat = tab_get_or_create_tablet_seat(manager, wlr_seat);
	if (!seat) {
		return NULL;
	}
	struct wlr_tablet_v2_tablet_tool *tool = calloc(1, sizeof(*tool));
	if (!tool) {
		return NULL;
	}

	tool->wlr_tool = wlr_tool;
	wl_list_init(&tool->clients);
	wl_list_init(&tool->surface_destroy.link);
	tool->default_grab.tool = tool;
	tool->default_grab.interface = &tab_default_tool_grab_interface;
	tool->grab = &tool->default_grab;

	tool->tool_destroy.notify = tab_handle_wlr_tablet_tool_destroy;
	wl_signal_add(&wlr_tool->events.destroy, &tool->tool_destroy);
	wl_list_insert(&seat->tools, &tool->link);

	// We need to create a tablet client for all clients on the seat
	struct wlr_tablet_seat_client_v2 *pos;
	wl_list_for_each(pos, &seat->clients, seat_link) {
		// Tell the clients about the new tool
		tab_add_tablet_tool_client(pos, tool);
	}

	wl_signal_init(&tool->events.set_cursor);

	return tool;
}

struct wlr_tablet_tool_client_v2 *tablet_tool_tab_client_from_resource(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &zwp_tablet_tool_v2_interface,
		&tablet_tool_tab_impl));
	return wl_resource_get_user_data(resource);
}

static ssize_t tablet_tool_tab_button_update(struct wlr_tablet_v2_tablet_tool *tool,
		uint32_t button, enum zwp_tablet_pad_v2_button_state state) {
	ssize_t i;
	if (state == ZWP_TABLET_PAD_V2_BUTTON_STATE_PRESSED) {
		i = set_add(tool->pressed_buttons, &tool->num_buttons,
			WLR_TABLET_V2_TOOL_BUTTONS_CAP, button);
		if (i != -1) {
			tool->pressed_serials[i] = -1;
		} else {
			wlr_log(WLR_ERROR, "Failed to add tablet tool button %x", button);
		}
	} else {
		i = set_remove(tool->pressed_buttons, &tool->num_buttons,
			WLR_TABLET_V2_TOOL_BUTTONS_CAP, button);
		if (i != -1) {
			tool->pressed_serials[i] = tool->pressed_serials[tool->num_buttons];
		} else {
			wlr_log(WLR_ERROR, "Failed to remove tablet tool button %x", button);
		}
	}
	return i;
}

static void tab_send_tool_frame(void *data) {
	struct wlr_tablet_tool_client_v2 *tool = data;

	zwp_tablet_tool_v2_send_frame(tool->resource, (uint32_t)animation_now_ms());
	tool->frame_source = NULL;
}

static void tab_queue_tool_frame(struct wlr_tablet_tool_client_v2 *tool) {
	struct wl_display *display = wl_client_get_display(tool->client);
	struct wl_event_loop *loop = wl_display_get_event_loop(display);
	if (!tool->frame_source) {
		tool->frame_source =
			wl_event_loop_add_idle(loop, tab_send_tool_frame, tool);
	}
}

static void tab_handle_tablet_tool_surface_destroy(struct wl_listener *listener,
		void *data) {
	struct wlr_tablet_v2_tablet_tool *tool =
		wl_container_of(listener, tool, surface_destroy);
	wyo_send_tablet_v2_tablet_tool_proximity_out(tool);
}

void wyo_send_tablet_v2_tablet_tool_proximity_in(
		struct wlr_tablet_v2_tablet_tool *tool,
		struct wlr_tablet_v2_tablet *tablet,
		struct wyo_surface *surface) {
	struct wl_client *client = wl_resource_get_client(surface->resource);

	if (tool->focused_surface == (struct wlr_surface *)surface) {
		return;
	}

	wyo_send_tablet_v2_tablet_tool_proximity_out(tool);

	struct wlr_tablet_client_v2 *tablet_tmp;
	struct wlr_tablet_client_v2 *tablet_client = NULL;
	wl_list_for_each(tablet_tmp, &tablet->clients, tablet_link) {
		if (tablet_tmp->client == client) {
			tablet_client = tablet_tmp;
			break;
		}
	}

	// Couldn't find the client binding for the surface's client. Either
	// the client didn't bind tablet_v2 at all, or not for the relevant
	// seat
	if (!tablet_client) {
		return;
	}

	struct wlr_tablet_tool_client_v2 *tool_tmp = NULL;
	struct wlr_tablet_tool_client_v2 *tool_client = NULL;
	wl_list_for_each(tool_tmp, &tool->clients, tool_link) {
		if (tool_tmp->client == client) {
			tool_client = tool_tmp;
			break;
		}
	}

	// Couldn't find the client binding for the surface's client. Either
	// the client didn't bind tablet_v2 at all, or not for the relevant
	// seat
	if (!tool_client) {
		return;
	}

	// Reinitialize the focus destroy events
	wl_list_remove(&tool->surface_destroy.link);
	wl_signal_add(&surface->events.destroy, &tool->surface_destroy);
	tool->surface_destroy.notify = tab_handle_tablet_tool_surface_destroy;

	tool->current_client = (struct wlr_tablet_tool_client_v2 *)tool_client;

	uint32_t serial = wyo_seat_client_next_serial(tool_client->seat->seat_client);
	tool->focused_surface = (struct wlr_surface *)surface;
	tool->proximity_serial = serial;

	zwp_tablet_tool_v2_send_proximity_in(tool_client->resource, serial,
		tablet_client->resource, surface->resource);
	/* Send all the pressed buttons */
	for (size_t i = 0; i < tool->num_buttons; ++i) {
		wyo_send_tablet_v2_tablet_tool_button(tool,
			tool->pressed_buttons[i],
			ZWP_TABLET_PAD_V2_BUTTON_STATE_PRESSED);
	}
	if (tool->is_down) {
		wyo_send_tablet_v2_tablet_tool_down(tool);
	}

	tab_queue_tool_frame(tool_client);
}

void wyo_send_tablet_v2_tablet_tool_motion(
		struct wlr_tablet_v2_tablet_tool *tool, double x, double y) {
	if (!tool->current_client) {
		return;
	}

	zwp_tablet_tool_v2_send_motion(tool->current_client->resource,
		wl_fixed_from_double(x), wl_fixed_from_double(y));

	tab_queue_tool_frame(tool->current_client);
}

void wyo_send_tablet_v2_tablet_tool_proximity_out(
		struct wlr_tablet_v2_tablet_tool *tool) {
	if (tool->current_client) {
		for (size_t i = 0; i < tool->num_buttons; ++i) {
			zwp_tablet_tool_v2_send_button(tool->current_client->resource,
				tool->pressed_serials[i],
				tool->pressed_buttons[i],
				ZWP_TABLET_PAD_V2_BUTTON_STATE_RELEASED);
		}
		if (tool->is_down) {
			zwp_tablet_tool_v2_send_up(tool->current_client->resource);
		}
		if (tool->current_client->frame_source) {
			wl_event_source_remove(tool->current_client->frame_source);
			tab_send_tool_frame(tool->current_client);
		}
		zwp_tablet_tool_v2_send_proximity_out(tool->current_client->resource);
		tab_send_tool_frame(tool->current_client);

		wl_list_remove(&tool->surface_destroy.link);
		wl_list_init(&tool->surface_destroy.link);
		tool->current_client = NULL;
		tool->focused_surface = NULL;
	}
}

void wyo_send_tablet_v2_tablet_tool_pressure(
		struct wlr_tablet_v2_tablet_tool *tool, double pressure) {
	if (tool->current_client) {
		zwp_tablet_tool_v2_send_pressure(tool->current_client->resource,
			pressure * 65535);

		tab_queue_tool_frame(tool->current_client);
	}
}

void wyo_send_tablet_v2_tablet_tool_distance(
		struct wlr_tablet_v2_tablet_tool *tool, double distance) {
	if (tool->current_client) {
		zwp_tablet_tool_v2_send_distance(tool->current_client->resource,
			distance * 65535);

		tab_queue_tool_frame(tool->current_client);
	}
}

void wyo_send_tablet_v2_tablet_tool_tilt(
		struct wlr_tablet_v2_tablet_tool *tool, double x, double y) {
	if (!tool->current_client) {
		return;
	}

	zwp_tablet_tool_v2_send_tilt(tool->current_client->resource,
		wl_fixed_from_double(x), wl_fixed_from_double(y));

	tab_queue_tool_frame(tool->current_client);
}

void wyo_send_tablet_v2_tablet_tool_rotation(
		struct wlr_tablet_v2_tablet_tool *tool, double degrees) {
	if (!tool->current_client) {
		return;
	}

	zwp_tablet_tool_v2_send_rotation(tool->current_client->resource,
		wl_fixed_from_double(degrees));

	tab_queue_tool_frame(tool->current_client);
}

void wyo_send_tablet_v2_tablet_tool_slider(
		struct wlr_tablet_v2_tablet_tool *tool, double position) {
	if (!tool->current_client) {
		return;
	}

	zwp_tablet_tool_v2_send_slider(tool->current_client->resource,
		position * 65535);

	tab_queue_tool_frame(tool->current_client);
}

void wyo_send_tablet_v2_tablet_tool_button(
		struct wlr_tablet_v2_tablet_tool *tool, uint32_t button,
		enum zwp_tablet_pad_v2_button_state state) {
	ssize_t index = tablet_tool_tab_button_update(tool, button, state);

	if (tool->current_client) {
		uint32_t serial = wyo_seat_client_next_serial(
			tool->current_client->seat->seat_client);
		if (index >= 0) {
			tool->pressed_serials[index] = serial;
		}

		zwp_tablet_tool_v2_send_button(tool->current_client->resource,
			serial, button, state);
		tab_queue_tool_frame(tool->current_client);
	}
}

void wyo_send_tablet_v2_tablet_tool_wheel(
	struct wlr_tablet_v2_tablet_tool *tool, double degrees, int32_t clicks) {
	if (tool->current_client) {
		zwp_tablet_tool_v2_send_wheel(tool->current_client->resource,
			wl_fixed_from_double(degrees), clicks);

		tab_queue_tool_frame(tool->current_client);
	}
}

void wyo_send_tablet_v2_tablet_tool_down(struct wlr_tablet_v2_tablet_tool *tool) {
	if (tool->is_down) {
		return;
	}

	tool->is_down = true;
	if (tool->current_client) {
		uint32_t serial = wyo_seat_client_next_serial(
			tool->current_client->seat->seat_client);

		zwp_tablet_tool_v2_send_down(tool->current_client->resource,
			serial);
		tab_queue_tool_frame(tool->current_client);

		tool->down_serial = serial;
	}
}

void wyo_send_tablet_v2_tablet_tool_up(struct wlr_tablet_v2_tablet_tool *tool) {
	if (!tool->is_down) {
		return;
	}
	tool->is_down = false;
	tool->down_serial = 0;

	if (tool->current_client) {
		zwp_tablet_tool_v2_send_up(tool->current_client->resource);
		tab_queue_tool_frame(tool->current_client);
	}
}


void wyo_tablet_v2_tablet_tool_notify_proximity_in(
	struct wlr_tablet_v2_tablet_tool *tool,
	struct wlr_tablet_v2_tablet *tablet,
	struct wyo_surface *surface) {
	if (tool->grab->interface->proximity_in) {
		tool->grab->interface->proximity_in(tool->grab, tablet, (struct wlr_surface *)surface);
	}
}

void wyo_tablet_v2_tablet_tool_notify_down(struct wlr_tablet_v2_tablet_tool *tool) {
	if (tool->grab->interface->down) {
		tool->grab->interface->down(tool->grab);
	}
}
void wyo_tablet_v2_tablet_tool_notify_up(struct wlr_tablet_v2_tablet_tool *tool) {
	if (tool->grab->interface->up) {
		tool->grab->interface->up(tool->grab);
	}
}

void wyo_tablet_v2_tablet_tool_notify_motion(
	struct wlr_tablet_v2_tablet_tool *tool, double x, double y) {
	if (tool->grab->interface->motion) {
		tool->grab->interface->motion(tool->grab, x, y);
	}
}

void wyo_tablet_v2_tablet_tool_notify_pressure(
	struct wlr_tablet_v2_tablet_tool *tool, double pressure) {
	if (tool->grab->interface->pressure) {
		tool->grab->interface->pressure(tool->grab, pressure);
	}
}

void wyo_tablet_v2_tablet_tool_notify_distance(
	struct wlr_tablet_v2_tablet_tool *tool, double distance) {
	if (tool->grab->interface->distance) {
		tool->grab->interface->distance(tool->grab, distance);
	}
}

void wyo_tablet_v2_tablet_tool_notify_tilt(
	struct wlr_tablet_v2_tablet_tool *tool, double x, double y) {
	if (tool->grab->interface->tilt) {
		tool->grab->interface->tilt(tool->grab, x, y);
	}
}

void wyo_tablet_v2_tablet_tool_notify_rotation(
	struct wlr_tablet_v2_tablet_tool *tool, double degrees) {
	if (tool->grab->interface->rotation) {
		tool->grab->interface->rotation(tool->grab, degrees);
	}
}

void wyo_tablet_v2_tablet_tool_notify_slider(
	struct wlr_tablet_v2_tablet_tool *tool, double position) {
	if (tool->grab->interface->slider) {
		tool->grab->interface->slider(tool->grab, position);
	}
}

void wyo_tablet_v2_tablet_tool_notify_wheel(
	struct wlr_tablet_v2_tablet_tool *tool, double degrees, int32_t clicks) {
	if (tool->grab->interface->wheel) {
		tool->grab->interface->wheel(tool->grab, degrees, clicks);
	}
}

void wyo_tablet_v2_tablet_tool_notify_proximity_out(
	struct wlr_tablet_v2_tablet_tool *tool) {
	if (tool->grab->interface->proximity_out) {
		tool->grab->interface->proximity_out(tool->grab);
	}
}

void wyo_tablet_v2_tablet_tool_notify_button(
	struct wlr_tablet_v2_tablet_tool *tool, uint32_t button,
	enum zwp_tablet_pad_v2_button_state state) {
	if (tool->grab->interface->button) {
		tool->grab->interface->button(tool->grab, button, state);
	}
}

void wyo_tablet_tool_v2_start_grab(struct wlr_tablet_v2_tablet_tool *tool,
		struct wlr_tablet_tool_v2_grab *grab) {
	wyo_tablet_tool_v2_end_grab(tool);
	tool->grab = grab;
}

void wyo_tablet_tool_v2_end_grab(struct wlr_tablet_v2_tablet_tool *tool) {
	if (tool->grab->interface->cancel) {
		tool->grab->interface->cancel(tool->grab);
	}
	tool->grab = &tool->default_grab;
}


static void tab_default_tool_proximity_in(
	struct wlr_tablet_tool_v2_grab *grab,
	struct wlr_tablet_v2_tablet *tablet,
	struct wlr_surface *surface) {
	wyo_send_tablet_v2_tablet_tool_proximity_in(grab->tool, tablet, (struct wyo_surface *)surface);
}

static void tab_default_tool_down(struct wlr_tablet_tool_v2_grab *grab) {
	wyo_send_tablet_v2_tablet_tool_down(grab->tool);
}
static void tab_default_tool_up(struct wlr_tablet_tool_v2_grab *grab) {
	wyo_send_tablet_v2_tablet_tool_up(grab->tool);
}

static void tab_default_tool_motion(
		struct wlr_tablet_tool_v2_grab *grab, double x, double y) {
	wyo_send_tablet_v2_tablet_tool_motion(grab->tool, x, y);
}

static void tab_default_tool_pressure(
	struct wlr_tablet_tool_v2_grab *grab, double pressure) {
	wyo_send_tablet_v2_tablet_tool_pressure(grab->tool, pressure);
}

static void tab_default_tool_distance(
	struct wlr_tablet_tool_v2_grab *grab, double distance) {
	wyo_send_tablet_v2_tablet_tool_distance(grab->tool, distance);
}

static void tab_default_tool_tilt(
	struct wlr_tablet_tool_v2_grab *grab, double x, double y) {
	wyo_send_tablet_v2_tablet_tool_tilt(grab->tool, x, y);
}

static void tab_default_tool_rotation(
	struct wlr_tablet_tool_v2_grab *grab, double degrees) {
	wyo_send_tablet_v2_tablet_tool_rotation(grab->tool, degrees);
}

static void tab_default_tool_slider(
	struct wlr_tablet_tool_v2_grab *grab, double position) {
	wyo_send_tablet_v2_tablet_tool_slider(grab->tool, position);
}

static void tab_default_tool_wheel(
	struct wlr_tablet_tool_v2_grab *grab, double degrees, int32_t clicks) {
	wyo_send_tablet_v2_tablet_tool_wheel(grab->tool, degrees, clicks);
}

static void tab_default_tool_proximity_out(struct wlr_tablet_tool_v2_grab *grab) {
	wyo_send_tablet_v2_tablet_tool_proximity_out(grab->tool);
}

static void tab_default_tool_button(
	struct wlr_tablet_tool_v2_grab *grab, uint32_t button,
	enum zwp_tablet_pad_v2_button_state state) {
	wyo_send_tablet_v2_tablet_tool_button(grab->tool, button, state);
}

static void tab_default_tool_cancel(struct wlr_tablet_tool_v2_grab *grab) {
	/* Do nothing. Default grab can't be canceled */
}

static const struct wlr_tablet_tool_v2_grab_interface
		tab_default_tool_grab_interface = {
	.proximity_in = tab_default_tool_proximity_in,
	.down = tab_default_tool_down,
	.up = tab_default_tool_up,
	.motion = tab_default_tool_motion,
	.pressure = tab_default_tool_pressure,
	.distance = tab_default_tool_distance,
	.tilt = tab_default_tool_tilt,
	.rotation = tab_default_tool_rotation,
	.slider = tab_default_tool_slider,
	.wheel = tab_default_tool_wheel,
	.proximity_out = tab_default_tool_proximity_out,
	.button = tab_default_tool_button,
	.cancel = tab_default_tool_cancel,
};

struct implicit_grab_state {
	struct wyo_surface *original;
	bool released;

	struct wyo_surface *focused;
	struct wlr_tablet_v2_tablet *tablet;
};

static void tab_check_and_release_implicit_grab(struct wlr_tablet_tool_v2_grab *grab) {
	struct implicit_grab_state *state = grab->data;
	/* Still button or tip pressed. We should hold the grab */
	if (grab->tool->is_down || grab->tool->num_buttons > 0 || state->released) {
		return;
	}

	state->released = true;

	/* We should still focus the same surface. Do nothing */
	if (state->original == state->focused) {
		wyo_tablet_tool_v2_end_grab(grab->tool);
		return;
	}

	wyo_send_tablet_v2_tablet_tool_proximity_out(grab->tool);
	if (state->focused) {
		wyo_send_tablet_v2_tablet_tool_proximity_in(grab->tool,
			state->tablet, state->focused);
	}

	wyo_tablet_tool_v2_end_grab(grab->tool);
}

static void tab_implicit_tool_proximity_in(
	struct wlr_tablet_tool_v2_grab *grab,
	struct wlr_tablet_v2_tablet *tablet,
	struct wlr_surface *surface) {

	/* As long as we got an implicit grab, proximity won't change
	 * But should track the currently focused surface to change to it when
	 * the grab is released.
	 */
	struct implicit_grab_state *state = grab->data;
	state->focused = (struct wyo_surface *)surface;
	state->tablet = tablet;
}

static void tab_implicit_tool_proximity_out(struct wlr_tablet_tool_v2_grab *grab) {
	struct implicit_grab_state *state = grab->data;
	state->focused = NULL;
}

static void tab_implicit_tool_down(struct wlr_tablet_tool_v2_grab *grab) {
	wyo_send_tablet_v2_tablet_tool_down(grab->tool);
}

static void tab_implicit_tool_up(struct wlr_tablet_tool_v2_grab *grab) {
	wyo_send_tablet_v2_tablet_tool_up(grab->tool);
	tab_check_and_release_implicit_grab(grab);
}

static void tab_implicit_tool_button(
	struct wlr_tablet_tool_v2_grab *grab, uint32_t button,
	enum zwp_tablet_pad_v2_button_state state) {
	wyo_send_tablet_v2_tablet_tool_button(grab->tool, button, state);
	tab_check_and_release_implicit_grab(grab);
}

static void tab_implicit_tool_cancel(struct wlr_tablet_tool_v2_grab *grab) {
	tab_check_and_release_implicit_grab(grab);
	free(grab->data);
	free(grab);
}

static const struct wlr_tablet_tool_v2_grab_interface
		tab_implicit_tool_grab_interface = {
	.proximity_in = tab_implicit_tool_proximity_in,
	.down = tab_implicit_tool_down,
	.up = tab_implicit_tool_up,
	.motion = tab_default_tool_motion,
	.pressure = tab_default_tool_pressure,
	.distance = tab_default_tool_distance,
	.tilt = tab_default_tool_tilt,
	.rotation = tab_default_tool_rotation,
	.slider = tab_default_tool_slider,
	.wheel = tab_default_tool_wheel,
	.proximity_out = tab_implicit_tool_proximity_out,
	.button = tab_implicit_tool_button,
	.cancel = tab_implicit_tool_cancel,
};

bool wyo_tablet_tool_v2_has_implicit_grab(
		struct wlr_tablet_v2_tablet_tool *tool) {
	return tool->grab->interface == &tab_implicit_tool_grab_interface;
}

void wyo_tablet_tool_v2_start_implicit_grab(
		struct wlr_tablet_v2_tablet_tool *tool) {
	if (wyo_tablet_tool_v2_has_implicit_grab(tool) || !tool->focused_surface) {
		return;
	}

	/* No current implicit grab */
	if (!(tool->is_down || tool->num_buttons > 0)) {
		return;
	}

	struct wlr_tablet_tool_v2_grab *grab = calloc(1, sizeof(*grab));
	if (!grab) {
		return;
	}

	grab->interface = &tab_implicit_tool_grab_interface;
	grab->tool = tool;
	struct implicit_grab_state *state = calloc(1, sizeof(*state));
	if (!state) {
		free(grab);
		return;
	}

	state->original = (struct wyo_surface *)tool->focused_surface;
	state->focused = (struct wyo_surface *)tool->focused_surface;
	grab->data = state;

	wyo_tablet_tool_v2_start_grab(tool, grab);
}
static const struct wlr_tablet_pad_v2_grab_interface tab_default_pad_grab_interface;

struct tablet_pad_tab_auxiliary_user_data {
	struct wlr_tablet_pad_client_v2 *pad;
	size_t index;
};

static void tab_handle_tablet_pad_v2_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void tab_destroy_tablet_pad_ring_v2(struct wl_resource *resource) {
	struct tablet_pad_tab_auxiliary_user_data *aux = wl_resource_get_user_data(resource);

	if (!aux) {
		return;
	}

	aux->pad->rings[aux->index] = NULL;
	free(aux);
	wl_resource_set_user_data(resource, NULL);
}

static void tab_handle_tablet_pad_ring_v2_set_feedback(struct wl_client *client,
		struct wl_resource *resource, const char *description,
		uint32_t serial) {
	struct tablet_pad_tab_auxiliary_user_data *aux = wl_resource_get_user_data(resource);
	if (!aux) {
		return;
	}

	struct wlr_tablet_v2_event_feedback evt = {
		.serial = serial,
		.description = description,
		.index = aux->index
	};

	wl_signal_emit_mutable(&aux->pad->pad->events.ring_feedback, &evt);
}

static void tab_handle_tablet_pad_ring_v2_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zwp_tablet_pad_ring_v2_interface tablet_pad_tab_ring_impl = {
	.set_feedback = tab_handle_tablet_pad_ring_v2_set_feedback,
	.destroy = tab_handle_tablet_pad_ring_v2_destroy,
};

static void tab_destroy_tablet_pad_strip_v2(struct wl_resource *resource) {
	struct tablet_pad_tab_auxiliary_user_data *aux = wl_resource_get_user_data(resource);
	if (!aux) {
		return;
	}

	aux->pad->strips[aux->index] = NULL;
	free(aux);
	wl_resource_set_user_data(resource, NULL);
}

static void tab_handle_tablet_pad_strip_v2_set_feedback(struct wl_client *client,
		struct wl_resource *resource, const char *description,
		uint32_t serial) {
	struct tablet_pad_tab_auxiliary_user_data *aux = wl_resource_get_user_data(resource);
	if (!aux) {
		return;
	}

	struct wlr_tablet_v2_event_feedback evt = {
		.serial = serial,
		.description = description,
		.index = aux->index
	};

	wl_signal_emit_mutable(&aux->pad->pad->events.strip_feedback, &evt);
}

static void tab_handle_tablet_pad_strip_v2_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zwp_tablet_pad_strip_v2_interface tablet_pad_tab_strip_impl = {
	.set_feedback = tab_handle_tablet_pad_strip_v2_set_feedback,
	.destroy = tab_handle_tablet_pad_strip_v2_destroy,
};

static void tab_handle_tablet_pad_v2_set_feedback( struct wl_client *client,
		struct wl_resource *resource, uint32_t button,
		const char *description, uint32_t serial) {
	struct wlr_tablet_pad_client_v2 *pad = tablet_pad_tab_client_from_resource(resource);
	if (!pad) {
		return;
	}

	struct wlr_tablet_v2_event_feedback evt = {
		.serial = serial,
		.index = button,
		.description = description,
	};

	wl_signal_emit_mutable(&pad->pad->events.button_feedback, &evt);
}

static const struct zwp_tablet_pad_v2_interface tablet_pad_tab_impl = {
	.set_feedback = tab_handle_tablet_pad_v2_set_feedback,
	.destroy = tab_handle_tablet_pad_v2_destroy,
};

static void tab_destroy_tablet_pad_group_v2(struct wl_resource *resource) {
	struct tablet_pad_tab_auxiliary_user_data *aux = wl_resource_get_user_data(resource);

	if (!aux) {
		return;
	}

	aux->pad->groups[aux->index] = NULL;
	free(aux);
	wl_resource_set_user_data(resource, NULL);
}

void tab_destroy_tablet_pad_v2(struct wl_resource *resource) {
	struct wlr_tablet_pad_client_v2 *pad =
		tablet_pad_tab_client_from_resource(resource);

	if (!pad) {
		return;
	}

	wl_list_remove(&pad->seat_link);
	wl_list_remove(&pad->pad_link);

	/* This isn't optimal, if the client destroys the resources in another
	 * order, it will be disconnected.
	 * But this makes things *way* easier for us, and (untested) I doubt
	 * clients will destroy it in another order.
	 */
	for (size_t i = 0; i < pad->group_count; ++i) {
		if (pad->groups[i]) {
			tab_destroy_tablet_pad_group_v2(pad->groups[i]);
		}
	}
	free(pad->groups);

	for (size_t i = 0; i < pad->ring_count; ++i) {
		if (pad->rings[i]) {
			tab_destroy_tablet_pad_ring_v2(pad->rings[i]);
		}
	}
	free(pad->rings);

	for (size_t i = 0; i < pad->strip_count; ++i) {
		if (pad->strips[i]) {
			tab_destroy_tablet_pad_strip_v2(pad->strips[i]);
		}
	}
	free(pad->strips);

	if (pad->pad->current_client == pad) {
		pad->pad->current_client = NULL;
	}
	free(pad);
	wl_resource_set_user_data(resource, NULL);
}

static void tab_handle_tablet_pad_group_v2_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct zwp_tablet_pad_group_v2_interface tablet_pad_tab_group_impl = {
	.destroy = tab_handle_tablet_pad_group_v2_destroy,
};

static void tab_add_tablet_pad_group(struct wlr_tablet_v2_tablet_pad *pad,
		struct wlr_tablet_pad_client_v2 *client,
		struct wlr_tablet_pad_group *group, size_t index) {

	uint32_t version = wl_resource_get_version(client->resource);
	client->groups[index] = wl_resource_create(client->client,
		&zwp_tablet_pad_group_v2_interface, version, 0);
	if (!client->groups[index]) {
		wl_client_post_no_memory(client->client);
		return;
	}
	struct tablet_pad_tab_auxiliary_user_data *user_data = calloc(1, sizeof(*user_data));
	if (!user_data) {
		wl_client_post_no_memory(client->client);
		return;
	}
	user_data->pad = client;
	user_data->index = index;
	wl_resource_set_implementation(client->groups[index], &tablet_pad_tab_group_impl,
		user_data, tab_destroy_tablet_pad_group_v2);

	zwp_tablet_pad_v2_send_group(client->resource, client->groups[index]);
	zwp_tablet_pad_group_v2_send_modes(client->groups[index], group->mode_count);

	struct wl_array button_array;
	wl_array_init(&button_array);
	wl_array_add(&button_array, group->button_count * sizeof(int));
	memcpy(button_array.data, group->buttons, group->button_count * sizeof(int));
	zwp_tablet_pad_group_v2_send_buttons(client->groups[index], &button_array);
	wl_array_release(&button_array);

	client->strip_count = group->strip_count;
	for (size_t i = 0; i < group->strip_count; ++i) {
		size_t strip = group->strips[i];
		struct tablet_pad_tab_auxiliary_user_data *user_data = calloc(1, sizeof(*user_data));
		if (!user_data) {
			wl_client_post_no_memory(client->client);
			return;
		}
		user_data->pad = client;
		user_data->index = strip;
		client->strips[strip] = wl_resource_create(client->client,
			&zwp_tablet_pad_strip_v2_interface, version, 0);
		if (!client->strips[strip]) {
			free(user_data);
			wl_client_post_no_memory(client->client);
			return;
		}
		wl_resource_set_implementation(client->strips[strip],
			&tablet_pad_tab_strip_impl, user_data, tab_destroy_tablet_pad_strip_v2);
		zwp_tablet_pad_group_v2_send_strip(client->groups[index],
			client->strips[strip]);
	}

	client->ring_count = group->ring_count;
	for (size_t i = 0; i < group->ring_count; ++i) {
		size_t ring = group->rings[i];
		struct tablet_pad_tab_auxiliary_user_data *user_data = calloc(1, sizeof(*user_data));
		if (!user_data) {
			wl_client_post_no_memory(client->client);
			return;
		}
		user_data->pad = client;
		user_data->index = ring;
		client->rings[ring] = wl_resource_create(client->client,
			&zwp_tablet_pad_ring_v2_interface, version, 0);
		if (!client->rings[ring]) {
			free(user_data);
			wl_client_post_no_memory(client->client);
			return;
		}
		wl_resource_set_implementation(client->rings[ring],
			&tablet_pad_tab_ring_impl, user_data, tab_destroy_tablet_pad_ring_v2);
		zwp_tablet_pad_group_v2_send_ring(client->groups[index],
			client->rings[ring]);
	}

	zwp_tablet_pad_group_v2_send_done(client->groups[index]);
}

void tab_add_tablet_pad_client(struct wlr_tablet_seat_client_v2 *seat,
		struct wlr_tablet_v2_tablet_pad *pad) {
	struct wlr_tablet_pad_client_v2 *client = calloc(1, sizeof(*client));
	if (!client) {
		wl_client_post_no_memory(seat->wl_client);
		return;
	}
	client->pad = pad;
	client->seat = seat;

	client->groups = calloc(wl_list_length(&pad->wlr_pad->groups), sizeof(*client->groups));
	if (!client->groups) {
		wl_client_post_no_memory(seat->wl_client);
		free(client);
		return;
	}

	client->rings = calloc(pad->wlr_pad->ring_count, sizeof(*client->rings));
	if (!client->rings) {
		wl_client_post_no_memory(seat->wl_client);
		free(client->groups);
		free(client);
		return;
	}

	client->strips = calloc(pad->wlr_pad->strip_count, sizeof(*client->strips));
	if (!client->strips) {
		wl_client_post_no_memory(seat->wl_client);
		free(client->groups);
		free(client->rings);
		free(client);
		return;
	}

	uint32_t version = wl_resource_get_version(seat->resource);
	client->resource = wl_resource_create(seat->wl_client,
		&zwp_tablet_pad_v2_interface, version, 0);
	if (!client->resource) {
		wl_client_post_no_memory(seat->wl_client);
		free(client->groups);
		free(client->rings);
		free(client->strips);
		free(client);
		return;
	}
	wl_resource_set_implementation(client->resource, &tablet_pad_tab_impl,
		client, tab_destroy_tablet_pad_v2);
	zwp_tablet_seat_v2_send_pad_added(seat->resource, client->resource);
	client->client = seat->wl_client;

	// Send the expected events
	if (pad->wlr_pad->button_count) {
		zwp_tablet_pad_v2_send_buttons(client->resource, pad->wlr_pad->button_count);
	}

	const char **path_ptr;
	wl_array_for_each(path_ptr, &pad->wlr_pad->paths) {
		zwp_tablet_pad_v2_send_path(client->resource, *path_ptr);
	}

	size_t i = 0;
	struct wlr_tablet_pad_group *group;
	client->group_count = pad->group_count;
	wl_list_for_each(group, &pad->wlr_pad->groups, link) {
		tab_add_tablet_pad_group(pad, client, group, i++);
	}

	zwp_tablet_pad_v2_send_done(client->resource);

	wl_list_insert(&seat->pads, &client->seat_link);
	wl_list_insert(&pad->clients, &client->pad_link);
}

static void tab_handle_wlr_tablet_pad_destroy(struct wl_listener *listener, void *data) {
	struct wlr_tablet_v2_tablet_pad *pad =
		wl_container_of(listener, pad, pad_destroy);

	struct wlr_tablet_pad_client_v2 *client;
	struct wlr_tablet_pad_client_v2 *tmp_client;
	wl_list_for_each_safe(client, tmp_client, &pad->clients, pad_link) {
		zwp_tablet_pad_v2_send_removed(client->resource);
		tab_destroy_tablet_pad_v2(client->resource);
	}

	wl_list_remove(&pad->clients);
	wl_list_remove(&pad->link);
	wl_list_remove(&pad->pad_destroy.link);
	wl_list_remove(&pad->events.button_feedback.listener_list);
	wl_list_remove(&pad->events.strip_feedback.listener_list);
	wl_list_remove(&pad->events.ring_feedback.listener_list);
	free(pad);
}

struct wlr_tablet_v2_tablet_pad *wyo_tablet_pad_create(
		struct wlr_tablet_manager_v2 *manager,
		struct wyo_seat *wlr_seat,
		struct wlr_input_device *wlr_device) {
	assert(wlr_device->type == WLR_INPUT_DEVICE_TABLET_PAD);
	struct wlr_tablet_seat_v2 *seat = tab_get_or_create_tablet_seat(manager, wlr_seat);
	if (!seat) {
		return NULL;
	}
	struct wlr_tablet_pad *wlr_pad = wyo_tablet_pad_from_input_device(wlr_device);
	struct wlr_tablet_v2_tablet_pad *pad = calloc(1, sizeof(*pad));
	if (!pad) {
		return NULL;
	}
	pad->default_grab.interface = &tab_default_pad_grab_interface;
	pad->default_grab.pad = pad;
	pad->grab = &pad->default_grab;

	pad->group_count = wl_list_length(&wlr_pad->groups);
	pad->groups = calloc(pad->group_count, sizeof(uint32_t));
	if (!pad->groups) {
		free(pad);
		return NULL;
	}

	pad->wlr_pad = wlr_pad;
	wl_list_init(&pad->clients);

	pad->pad_destroy.notify = tab_handle_wlr_tablet_pad_destroy;
	wl_signal_add(&wlr_device->events.destroy, &pad->pad_destroy);
	wl_list_insert(&seat->pads, &pad->link);

	// We need to create a tablet client for all clients on the seat
	struct wlr_tablet_seat_client_v2 *pos;
	wl_list_for_each(pos, &seat->clients, seat_link) {
		// Tell the clients about the new tool
		tab_add_tablet_pad_client(pos, pad);
	}

	wl_signal_init(&pad->events.button_feedback);
	wl_signal_init(&pad->events.strip_feedback);
	wl_signal_init(&pad->events.ring_feedback);

	return pad;
}

struct wlr_tablet_pad_client_v2 *tablet_pad_tab_client_from_resource(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &zwp_tablet_pad_v2_interface,
		&tablet_pad_tab_impl));
	return wl_resource_get_user_data(resource);
}

/* Actual protocol foo */
uint32_t wyo_send_tablet_v2_tablet_pad_enter(
		struct wlr_tablet_v2_tablet_pad *pad,
		struct wlr_tablet_v2_tablet *tablet,
		struct wyo_surface *surface) {
	struct wl_client *client = wl_resource_get_client(surface->resource);

	struct wlr_tablet_client_v2 *tablet_tmp;
	struct wlr_tablet_client_v2 *tablet_client = NULL;
	wl_list_for_each(tablet_tmp, &tablet->clients, tablet_link) {
		if (tablet_tmp->client == client) {
			tablet_client = tablet_tmp;
			break;
		}
	}

	// Couldn't find the client binding for the surface's client. Either
	// the client didn't bind tablet_v2 at all, or not for the relevant
	// seat
	if (!tablet_client) {
		return 0;
	}

	struct wlr_tablet_pad_client_v2 *pad_tmp = NULL;
	struct wlr_tablet_pad_client_v2 *pad_client = NULL;
	wl_list_for_each(pad_tmp, &pad->clients, pad_link) {
		if (pad_tmp->client == client) {
			pad_client = pad_tmp;
			break;
		}
	}

	// Couldn't find the client binding for the surface's client. Either
	// the client didn't bind tablet_v2 at all, or not for the relevant
	// seat
	if (!pad_client) {
		return 0;
	}

	pad->current_client = (struct wlr_tablet_pad_client_v2 *)pad_client;

	uint32_t serial = wyo_seat_client_next_serial(
		pad_client->seat->seat_client);

	zwp_tablet_pad_v2_send_enter(pad_client->resource, serial,
		tablet_client->resource, surface->resource);

	uint32_t time = (uint32_t)animation_now_ms();
	for (size_t i = 0; i < pad->group_count; ++i) {
		if (pad_client->groups[i]) {
			zwp_tablet_pad_group_v2_send_mode_switch(
				pad_client->groups[i], time, serial, pad->groups[i]);
		}
	}

	return serial;
}

void wyo_send_tablet_v2_tablet_pad_button(
		struct wlr_tablet_v2_tablet_pad *pad, size_t button,
		uint32_t time, enum zwp_tablet_pad_v2_button_state state) {

	if (pad->current_client) {
		zwp_tablet_pad_v2_send_button(pad->current_client->resource,
				time, button, state);
	}
}

void wyo_send_tablet_v2_tablet_pad_strip(struct wlr_tablet_v2_tablet_pad *pad,
		uint32_t strip, double position, bool finger, uint32_t time) {
	if (!pad->current_client ||
			!pad->current_client->strips ||
			!pad->current_client->strips[strip]) {
		return;
	}
	struct wl_resource *resource = pad->current_client->strips[strip];

	if (finger) {
		zwp_tablet_pad_strip_v2_send_source(resource, ZWP_TABLET_PAD_STRIP_V2_SOURCE_FINGER);
	}

	if (position < 0) {
		zwp_tablet_pad_strip_v2_send_stop(resource);
	} else {
		zwp_tablet_pad_strip_v2_send_position(resource, position * 65535);
	}
	zwp_tablet_pad_strip_v2_send_frame(resource, time);
}

void wyo_send_tablet_v2_tablet_pad_ring(struct wlr_tablet_v2_tablet_pad *pad,
		uint32_t ring, double position, bool finger, uint32_t time) {
	if (!pad->current_client ||
			!pad->current_client->rings ||
			!pad->current_client->rings[ring]) {
		return;
	}
	struct wl_resource *resource = pad->current_client->rings[ring];

	if (finger) {
		zwp_tablet_pad_ring_v2_send_source(resource, ZWP_TABLET_PAD_RING_V2_SOURCE_FINGER);
	}

	if (position < 0) {
		zwp_tablet_pad_ring_v2_send_stop(resource);
	} else {
		zwp_tablet_pad_ring_v2_send_angle(resource, wl_fixed_from_double(position));
	}
	zwp_tablet_pad_ring_v2_send_frame(resource, time);
}

uint32_t wyo_send_tablet_v2_tablet_pad_leave(struct wlr_tablet_v2_tablet_pad *pad,
		struct wyo_surface *surface) {
	struct wl_client *client = wl_resource_get_client(surface->resource);
	if (!pad->current_client || client != pad->current_client->client) {
		return 0;
	}


	uint32_t serial = wyo_seat_client_next_serial(
		pad->current_client->seat->seat_client);

	zwp_tablet_pad_v2_send_leave(pad->current_client->resource, serial, surface->resource);
	return serial;
}

uint32_t wyo_send_tablet_v2_tablet_pad_mode(struct wlr_tablet_v2_tablet_pad *pad,
		size_t group, uint32_t mode, uint32_t time) {
	if (!pad->current_client ||
			!pad->current_client->groups ||
			!pad->current_client->groups[group] ) {
		return 0;
	}

	if (pad->groups[group] == mode) {
		return 0;
	}

	pad->groups[group] = mode;

	uint32_t serial = wyo_seat_client_next_serial(
		pad->current_client->seat->seat_client);

	zwp_tablet_pad_group_v2_send_mode_switch(
		pad->current_client->groups[group], time, serial, mode);
	return serial;
}

bool wyo_surface_accepts_tablet_v2(struct wyo_surface *surface,
		struct wlr_tablet_v2_tablet *tablet) {
	struct wl_client *client = wl_resource_get_client(surface->resource);

	if (tablet->current_client &&
			tablet->current_client->client == client) {
		return true;
	}

	struct wlr_tablet_client_v2 *tablet_tmp;
	wl_list_for_each(tablet_tmp, &tablet->clients, tablet_link) {
		if (tablet_tmp->client == client) {
			return true;
		}
	}

	return false;
}


uint32_t wyo_tablet_v2_tablet_pad_notify_enter(
	struct wlr_tablet_v2_tablet_pad *pad,
	struct wlr_tablet_v2_tablet *tablet,
	struct wyo_surface *surface) {
	if (pad->grab && pad->grab->interface->enter) {
		return pad->grab->interface->enter(pad->grab, tablet, (struct wlr_surface *)surface);
	}

	return 0;
}

void wyo_tablet_v2_tablet_pad_notify_button(
	struct wlr_tablet_v2_tablet_pad *pad, size_t button,
	uint32_t time, enum zwp_tablet_pad_v2_button_state state) {
	if (pad->grab && pad->grab->interface->button) {
		pad->grab->interface->button(pad->grab, button, time, state);
	}
}

void wyo_tablet_v2_tablet_pad_notify_strip(
	struct wlr_tablet_v2_tablet_pad *pad,
	uint32_t strip, double position, bool finger, uint32_t time) {
	if (pad->grab && pad->grab->interface->strip) {
		pad->grab->interface->strip(pad->grab, strip, position, finger, time);
	}
}

void wyo_tablet_v2_tablet_pad_notify_ring(
	struct wlr_tablet_v2_tablet_pad *pad,
	uint32_t ring, double position, bool finger, uint32_t time) {
	if (pad->grab && pad->grab->interface->ring) {
		pad->grab->interface->ring(pad->grab, ring, position, finger, time);
	}
}

uint32_t wyo_tablet_v2_tablet_pad_notify_leave(
	struct wlr_tablet_v2_tablet_pad *pad, struct wyo_surface *surface) {
	if (pad->grab && pad->grab->interface->leave) {
		return pad->grab->interface->leave(pad->grab, (struct wlr_surface *)surface);
	}

	return 0;
}

uint32_t wyo_tablet_v2_tablet_pad_notify_mode(
	struct wlr_tablet_v2_tablet_pad *pad,
	size_t group, uint32_t mode, uint32_t time) {
	if (pad->grab && pad->grab->interface->mode) {
		return pad->grab->interface->mode(pad->grab, group, mode, time);
	}

	return 0;
}

void wyo_tablet_v2_start_grab(struct wlr_tablet_v2_tablet_pad *pad,
		struct wlr_tablet_pad_v2_grab *grab) {
	if (grab != &pad->default_grab) {
		struct wlr_tablet_pad_v2_grab *prev = pad->grab;
		grab->pad = pad;
		pad->grab = grab;
		if (prev && prev->interface->cancel) {
			prev->interface->cancel(prev);
		}
	}
}

void wyo_tablet_v2_end_grab(struct wlr_tablet_v2_tablet_pad *pad) {
	struct wlr_tablet_pad_v2_grab *grab = pad->grab;
	if (grab && grab != &pad->default_grab) {
		pad->grab = &pad->default_grab;
		if (grab->interface->cancel) {
			grab->interface->cancel(grab);
		}
	}
}

static uint32_t tab_default_pad_enter(
		struct wlr_tablet_pad_v2_grab *grab,
		struct wlr_tablet_v2_tablet *tablet,
		struct wlr_surface *surface) {
	return wyo_send_tablet_v2_tablet_pad_enter(grab->pad, tablet, (struct wyo_surface *)surface);
}

static void tab_default_pad_button(struct wlr_tablet_pad_v2_grab *grab,size_t button,
		uint32_t time, enum zwp_tablet_pad_v2_button_state state) {
	wyo_send_tablet_v2_tablet_pad_button(grab->pad, button, time, state);
}

static void tab_default_pad_strip(struct wlr_tablet_pad_v2_grab *grab,
		uint32_t strip, double position, bool finger, uint32_t time) {
	wyo_send_tablet_v2_tablet_pad_strip(grab->pad, strip, position, finger, time);
}

static void tab_default_pad_ring(struct wlr_tablet_pad_v2_grab *grab,
		uint32_t ring, double position, bool finger, uint32_t time) {
	wyo_send_tablet_v2_tablet_pad_ring(grab->pad, ring, position, finger, time);
}

static uint32_t tab_default_pad_leave(struct wlr_tablet_pad_v2_grab *grab,
		struct wlr_surface *surface) {
	return wyo_send_tablet_v2_tablet_pad_leave(grab->pad, (struct wyo_surface *)surface);
}

static uint32_t tab_default_pad_mode(struct wlr_tablet_pad_v2_grab *grab,
		size_t group, uint32_t mode, uint32_t time) {
	return wyo_send_tablet_v2_tablet_pad_mode(grab->pad, group, mode, time);
}

static void tab_default_pad_cancel(struct wlr_tablet_pad_v2_grab *grab) {
	// Do nothing, the default cancel can be ignored.
}

static const struct wlr_tablet_pad_v2_grab_interface tab_default_pad_grab_interface  = {
	.enter = tab_default_pad_enter,
	.button = tab_default_pad_button,
	.strip = tab_default_pad_strip,
	.ring = tab_default_pad_ring,
	.leave = tab_default_pad_leave,
	.mode = tab_default_pad_mode,
	.cancel = tab_default_pad_cancel,
};
#pragma GCC diagnostic pop

/* cursor-shape-v1, ported in-tree from wlroots 0.20.2 (MIT). */

/* Tablet client types come from the tablet v2 section above. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define CURSOR_SHAPE_MANAGER_V1_VERSION 2

struct wlr_cursor_shape_device_v1 {
	struct wl_resource *resource;
	struct wlr_cursor_shape_manager_v1 *manager;
	enum wlr_cursor_shape_manager_v1_device_type type;
	struct wlr_seat_client *seat_client;
	// NULL if device_type is not TABLET_TOOL
	struct wlr_tablet_v2_tablet_tool *tablet_tool;

	struct wl_listener seat_client_destroy;
	struct wl_listener tablet_tool_destroy;
};

static const struct wp_cursor_shape_device_v1_interface device_impl_cshape;
static const struct wp_cursor_shape_manager_v1_interface manager_impl_cshape;

// Returns NULL if the resource is inert
static struct wlr_cursor_shape_device_v1 *device_from_resource_cshape(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wp_cursor_shape_device_v1_interface, &device_impl_cshape));
	return wl_resource_get_user_data(resource);
}

static struct wlr_cursor_shape_manager_v1 *manager_from_resource_cshape(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wp_cursor_shape_manager_v1_interface, &manager_impl_cshape));
	return wl_resource_get_user_data(resource);
}

static void resource_handle_destroy_cshape(struct wl_client *client, struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static void device_handle_set_shape_cshape(struct wl_client *client, struct wl_resource *device_resource,
		uint32_t serial, uint32_t shape) {
	struct wlr_cursor_shape_device_v1 *device = device_from_resource_cshape(device_resource);
	if (device == NULL) {
		return;
	}

	uint32_t version = wl_resource_get_version(device_resource);
	if (!wp_cursor_shape_device_v1_shape_is_valid(shape, version)) {
		wl_resource_post_error(device_resource, WP_CURSOR_SHAPE_DEVICE_V1_ERROR_INVALID_SHAPE,
			"Invalid shape %"PRIu32, shape);
		return;
	}

	struct wlr_cursor_shape_manager_v1_request_set_shape_event event = {
		.seat_client = device->seat_client,
		.device_type = device->type,
		.tablet_tool = device->tablet_tool,
		.serial = serial,
		.shape = shape,
	};
	wl_signal_emit_mutable(&device->manager->events.request_set_shape, &event);
}

static const struct wp_cursor_shape_device_v1_interface device_impl_cshape = {
	.destroy = resource_handle_destroy_cshape,
	.set_shape = device_handle_set_shape_cshape,
};

static void device_destroy_cshape(struct wlr_cursor_shape_device_v1 *device) {
	if (device == NULL) {
		return;
	}
	wl_list_remove(&device->seat_client_destroy.link);
	wl_list_remove(&device->tablet_tool_destroy.link);
	wl_resource_set_user_data(device->resource, NULL); // make inert
	free(device);
}

static void device_handle_resource_destroy_cshape(struct wl_resource *resource) {
	struct wlr_cursor_shape_device_v1 *device = device_from_resource_cshape(resource);
	device_destroy_cshape(device);
}

static void device_handle_seat_client_destroy_cshape(struct wl_listener *listener, void *data) {
	struct wlr_cursor_shape_device_v1 *device = wl_container_of(listener, device, seat_client_destroy);
	device_destroy_cshape(device);
}

static void device_handle_tablet_tool_destroy_cshape(struct wl_listener *listener, void *data) {
	struct wlr_cursor_shape_device_v1 *device = wl_container_of(listener, device, tablet_tool_destroy);
	device_destroy_cshape(device);
}

static void create_device_cshape(struct wl_resource *manager_resource, uint32_t id,
		struct wlr_seat_client *seat_client,
		enum wlr_cursor_shape_manager_v1_device_type type,
		struct wlr_tablet_v2_tablet_tool *tablet_tool) {
	struct wlr_cursor_shape_manager_v1 *manager = manager_from_resource_cshape(manager_resource);

	struct wl_client *client = wl_resource_get_client(manager_resource);
	uint32_t version = wl_resource_get_version(manager_resource);
	struct wl_resource *device_resource = wl_resource_create(client,
		&wp_cursor_shape_device_v1_interface, version, id);
	if (device_resource == NULL) {
		wl_resource_post_no_memory(manager_resource);
		return;
	}
	wl_resource_set_implementation(device_resource,
		&device_impl_cshape, NULL, device_handle_resource_destroy_cshape);

	if (seat_client == NULL) {
		return; // leave the resource inert
	}

	struct wlr_cursor_shape_device_v1 *device = calloc(1, sizeof(*device));
	if (device == NULL) {
		wl_resource_post_no_memory(manager_resource);
		return;
	}

	assert((type == WLR_CURSOR_SHAPE_MANAGER_V1_DEVICE_TYPE_TABLET_TOOL) ==
		(tablet_tool != NULL));

	device->resource = device_resource;
	device->manager = manager;
	device->type = type;
	device->tablet_tool = tablet_tool;
	device->seat_client = seat_client;

	device->seat_client_destroy.notify = device_handle_seat_client_destroy_cshape;
	wl_signal_add(&seat_client->events.destroy, &device->seat_client_destroy);

	if (tablet_tool != NULL) {
	    device->tablet_tool_destroy.notify = device_handle_tablet_tool_destroy_cshape;
	    wl_signal_add(&tablet_tool->wlr_tool->events.destroy, &device->tablet_tool_destroy);
	} else {
	    wl_list_init(&device->tablet_tool_destroy.link);
	}

	wl_resource_set_user_data(device_resource, device);
}

static void manager_handle_get_pointer_cshape(struct wl_client *client, struct wl_resource *manager_resource,
		uint32_t id, struct wl_resource *pointer_resource) {
	struct wlr_seat_client *seat_client = (struct wlr_seat_client *)wyo_seat_client_from_pointer_resource(pointer_resource);
	create_device_cshape(manager_resource, id, seat_client,
		WLR_CURSOR_SHAPE_MANAGER_V1_DEVICE_TYPE_POINTER, NULL);
}

static void manager_handle_get_tablet_tool_v2_cshape(struct wl_client *client, struct wl_resource *manager_resource,
		uint32_t id, struct wl_resource *tablet_tool_resource) {
	struct wlr_tablet_tool_client_v2 *tablet_tool_client = tablet_tool_tab_client_from_resource(tablet_tool_resource);

	struct wlr_seat_client *seat_client = NULL;
	struct wlr_tablet_v2_tablet_tool *tablet_tool = NULL;
	if (tablet_tool_client != NULL && tablet_tool_client->tool != NULL) {
		seat_client = (struct wlr_seat_client *)tablet_tool_client->seat->seat_client;
		tablet_tool = tablet_tool_client->tool;
	}

	create_device_cshape(manager_resource, id, seat_client,
		WLR_CURSOR_SHAPE_MANAGER_V1_DEVICE_TYPE_TABLET_TOOL, tablet_tool);
}

static const struct wp_cursor_shape_manager_v1_interface manager_impl_cshape = {
	.destroy = resource_handle_destroy_cshape,
	.get_pointer = manager_handle_get_pointer_cshape,
	.get_tablet_tool_v2 = manager_handle_get_tablet_tool_v2_cshape,
};

static void manager_bind_cshape(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_cursor_shape_manager_v1 *manager = data;

	struct wl_resource *resource = wl_resource_create(client,
		&wp_cursor_shape_manager_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &manager_impl_cshape, manager, NULL);
}

static void handle_display_destroy_cshape(struct wl_listener *listener, void *data) {
	struct wlr_cursor_shape_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);

	wl_signal_emit_mutable(&manager->events.destroy, NULL);

	assert(wl_list_empty(&manager->events.request_set_shape.listener_list));
	assert(wl_list_empty(&manager->events.destroy.listener_list));

	wl_global_destroy(manager->global);
	wl_list_remove(&manager->display_destroy.link);
	free(manager);
}

struct wlr_cursor_shape_manager_v1 *wyo_cursor_shape_manager_v1_create(
		struct wl_display *display, uint32_t version) {
	assert(version <= CURSOR_SHAPE_MANAGER_V1_VERSION);

	struct wlr_cursor_shape_manager_v1 *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		return NULL;
	}

	manager->global = wl_global_create(display,
		&wp_cursor_shape_manager_v1_interface, version, manager, manager_bind_cshape);
	if (manager->global == NULL) {
		free(manager);
		return NULL;
	}

	wl_signal_init(&manager->events.request_set_shape);
	wl_signal_init(&manager->events.destroy);

	manager->display_destroy.notify = handle_display_destroy_cshape;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

static const char *const shape_names[] = {
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT] = "default",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CONTEXT_MENU] = "context-menu",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_HELP] = "help",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER] = "pointer",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_PROGRESS] = "progress",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT] = "wait",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CELL] = "cell",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR] = "crosshair",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT] = "text",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_VERTICAL_TEXT] = "vertical-text",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALIAS] = "alias",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COPY] = "copy",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE] = "move",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NO_DROP] = "no-drop",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NOT_ALLOWED] = "not-allowed",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB] = "grab",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING] = "grabbing",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE] = "e-resize",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE] = "n-resize",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE] = "ne-resize",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE] = "nw-resize",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE] = "s-resize",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE] = "se-resize",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE] = "sw-resize",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE] = "w-resize",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE] = "ew-resize",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE] = "ns-resize",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE] = "nesw-resize",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE] = "nwse-resize",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COL_RESIZE] = "col-resize",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ROW_RESIZE] = "row-resize",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_SCROLL] = "all-scroll",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_IN] = "zoom-in",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ZOOM_OUT] = "zoom-out",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DND_ASK] = "dnd-ask",
	[WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_RESIZE] = "all-resize",
};

const char *wyo_cursor_shape_v1_name(enum wp_cursor_shape_device_v1_shape shape) {
	assert(shape < sizeof(shape_names) / sizeof(shape_names[0]));
	return shape_names[shape];
}

#pragma GCC diagnostic pop

/* Xcursor theme loader, removed as dead code: the wlroots-derived
 * loader (formerly here, ~17 KB) was only reachable via
 * wyo_cursor_set_xcursor(), which has no callers in wyoWM; cursor
 * images come from wyoWM's own WyoXCursor stack instead. These
 * stubs keep the cursor.c xcursor branch linking and NULL-safe
 * (it falls back to no cursor image). */
bool wyo_wlr_xcursor_manager_load(struct wlr_xcursor_manager *manager, float scale) {
	(void)manager; (void)scale;
	return false;
}
struct wlr_xcursor *wyo_wlr_xcursor_manager_get_xcursor(struct wlr_xcursor_manager *manager, const char *name, float scale) {
	(void)manager; (void)name; (void)scale;
	return NULL;
}
struct wlr_buffer *wyo_wlr_xcursor_image_get_buffer(struct wlr_xcursor_image *image) {
	(void)image;
	return NULL;
}

/* ------------------------------------------------------------------ */
/* Virtual keyboard protocol (zwp_virtual_keyboard_v1), ported     */
/* in-tree from wlroots types/virtual-keyboard-v1 (MIT licensed).  */
/* ------------------------------------------------------------------ */

struct wlr_virtual_keyboard_v1 *wlr_virtual_keyboard_v1_from_resource(
		struct wl_resource *resource);

static void virtual_keyboard_led_update(struct wlr_keyboard *keyboard, uint32_t leds) {
	(void)keyboard; (void)leds;
}

static const struct wlr_keyboard_impl virtual_keyboard_kbd_impl = {
	.name = "Virtual Keyboard",
	.led_update = virtual_keyboard_led_update,
};

static void virtual_keyboard_keymap(struct wl_client *client, struct wl_resource *resource,
		int32_t fd, uint32_t format, int32_t size) {
	(void)client;
	struct wlr_virtual_keyboard_v1 *keyboard =
		wlr_virtual_keyboard_v1_from_resource(resource);
	if (!keyboard) {
		close(fd);
		return;
	}
	(void)format;

	void *data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (data == MAP_FAILED) {
		close(fd);
		return;
	}

	struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
	struct xkb_keymap *keymap = NULL;
	if (context) {
		keymap = xkb_keymap_new_from_string(context, data,
			XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
		xkb_context_unref(context);
	}
	munmap(data, size);
	close(fd);

	if (!keymap) {
		return;
	}

	wyo_keyboard_set_keymap(&keyboard->keyboard, keymap);
	xkb_keymap_unref(keymap);
	keyboard->has_keymap = true;
}

static void virtual_keyboard_key(struct wl_client *client, struct wl_resource *resource,
		uint32_t time, uint32_t key, uint32_t state) {
	(void)client;
	struct wlr_virtual_keyboard_v1 *keyboard =
		wlr_virtual_keyboard_v1_from_resource(resource);
	if (!keyboard) {
		return;
	}

	struct wlr_keyboard_key_event event = {
		.time_msec = time,
		.keycode = key,
		.update_state = false,
		.state = state,
	};
	wyo_keyboard_notify_key(&keyboard->keyboard, &event);
}

static void virtual_keyboard_modifiers(struct wl_client *client, struct wl_resource *resource,
		uint32_t mods_depressed, uint32_t mods_latched, uint32_t mods_locked,
		uint32_t group) {
	(void)client;
	struct wlr_virtual_keyboard_v1 *keyboard =
		wlr_virtual_keyboard_v1_from_resource(resource);
	if (!keyboard) {
		return;
	}

	wyo_keyboard_notify_modifiers(&keyboard->keyboard, mods_depressed,
		mods_latched, mods_locked, group);
}

static void virtual_keyboard_request_destroy(struct wl_client *client, struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct zwp_virtual_keyboard_v1_interface virtual_keyboard_impl = {
	.keymap = virtual_keyboard_keymap,
	.key = virtual_keyboard_key,
	.modifiers = virtual_keyboard_modifiers,
	.destroy = virtual_keyboard_request_destroy,
};

struct wlr_virtual_keyboard_v1 *wlr_virtual_keyboard_v1_from_resource(
		struct wl_resource *resource) {
	if (!wl_resource_instance_of(resource,
			&zwp_virtual_keyboard_v1_interface, &virtual_keyboard_impl)) {
		return NULL;
	}
	return wl_resource_get_user_data(resource);
}

struct wlr_virtual_keyboard_v1 *wlr_input_device_get_virtual_keyboard(
		struct wlr_input_device *wlr_dev) {
	if (wlr_dev->type != WLR_INPUT_DEVICE_KEYBOARD) {
		return NULL;
	}
	struct wlr_keyboard *kb = wyo_keyboard_from_input_device(wlr_dev);
	if (!kb) {
		return NULL;
	}
	return wl_container_of(kb, ((struct wlr_virtual_keyboard_v1 *)0), keyboard);
}

static void virtual_keyboard_resource_destroy(struct wl_resource *resource) {
	struct wlr_virtual_keyboard_v1 *keyboard =
		wlr_virtual_keyboard_v1_from_resource(resource);
	if (!keyboard) {
		return;
	}

	wl_list_remove(&keyboard->link);
	wl_list_remove(&keyboard->seat_destroy.link);
	wyo_keyboard_finish(&keyboard->keyboard);
	free(keyboard);
}

static void virtual_keyboard_seat_destroy(struct wl_listener *listener, void *data) {
	struct wlr_virtual_keyboard_v1 *keyboard =
		wl_container_of(listener, keyboard, seat_destroy);
	(void)data;
	wl_resource_set_user_data(keyboard->resource, NULL);
}

static void virtual_keyboard_manager_create_virtual_keyboard(
		struct wl_client *client, struct wl_resource *manager_resource,
		uint32_t id, struct wl_resource *seat_resource) {
	struct wlr_virtual_keyboard_manager_v1 *manager =
		wl_resource_get_user_data(manager_resource);
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_resource(seat_resource);
	struct wlr_virtual_keyboard_v1 *keyboard = NULL;
	struct wl_resource *resource = wl_resource_create(client,
		&zwp_virtual_keyboard_v1_interface,
		wl_resource_get_version(manager_resource), id);
	if (!resource) {
		return;
	}

	if (!seat_client || !seat_client->seat) {
		wl_resource_set_implementation(resource, &virtual_keyboard_impl, NULL,
			virtual_keyboard_resource_destroy);
		return;
	}

	keyboard = calloc(1, sizeof(struct wlr_virtual_keyboard_v1));
	if (!keyboard) {
		wl_resource_destroy(resource);
		return;
	}
	keyboard->seat = (struct wlr_seat *)seat_client->seat;
	keyboard->resource = resource;

	wl_resource_set_implementation(resource, &virtual_keyboard_impl,
		keyboard, virtual_keyboard_resource_destroy);

	wyo_keyboard_init(&keyboard->keyboard, &virtual_keyboard_kbd_impl,
		"Virtual Keyboard");

	keyboard->seat_destroy.notify = virtual_keyboard_seat_destroy;
	wl_signal_add(&seat_client->seat->events.destroy, &keyboard->seat_destroy);

	wl_list_insert(&manager->virtual_keyboards, &keyboard->link);

	wl_signal_emit_mutable(&manager->events.new_virtual_keyboard, keyboard);
}

static void virtual_keyboard_manager_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct zwp_virtual_keyboard_manager_v1_interface
		virtual_keyboard_manager_impl = {
	.create_virtual_keyboard = virtual_keyboard_manager_create_virtual_keyboard,
	.destroy = virtual_keyboard_manager_destroy,
};

static void virtual_keyboard_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_virtual_keyboard_manager_v1 *manager = data;
	struct wl_resource *resource = wl_resource_create(client,
		&zwp_virtual_keyboard_manager_v1_interface, version, id);
	if (!resource) {
		return;
	}
	wl_resource_set_implementation(resource, &virtual_keyboard_manager_impl,
		manager, NULL);
}

static void virtual_keyboard_manager_display_destroy(
		struct wl_listener *listener, void *data) {
	struct wlr_virtual_keyboard_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	(void)data;
	wl_global_destroy(manager->global);
	free(manager);
}

struct wlr_virtual_keyboard_manager_v1 *wlr_virtual_keyboard_manager_v1_create(
		struct wl_display *display) {
	struct wlr_virtual_keyboard_manager_v1 *manager =
		calloc(1, sizeof(struct wlr_virtual_keyboard_manager_v1));
	if (!manager) {
		return NULL;
	}
	manager->global = wl_global_create(display,
		&zwp_virtual_keyboard_manager_v1_interface, 1, manager,
		virtual_keyboard_manager_bind);
	if (!manager->global) {
		free(manager);
		return NULL;
	}
	wl_list_init(&manager->virtual_keyboards);
	wl_signal_init(&manager->events.new_virtual_keyboard);
	wl_signal_init(&manager->events.destroy);

	manager->display_destroy.notify = virtual_keyboard_manager_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

void input_handle_virtual_keyboard(Server *server, struct wlr_input_device *device) {
	keyboard_create(server, device);
}

/* ------------------------------------------------------------------ */
/* Virtual pointer protocol (zwlr_virtual_pointer_v1), ported      */
/* in-tree from wlroots types/virtual-pointer-v1 (MIT licensed).   */
/* ------------------------------------------------------------------ */

static const struct wlr_pointer_impl virtual_pointer_impl = {
	.name = "Virtual Pointer",
};

static const struct zwlr_virtual_pointer_v1_interface virtual_pointer_impl_vptr;
static Server *virtual_pointer_server;

static struct wlr_virtual_pointer_v1 *virtual_pointer_from_resource(
		struct wl_resource *resource) {
	if (!wl_resource_instance_of(resource,
			&zwlr_virtual_pointer_v1_interface, &virtual_pointer_impl_vptr)) {
		return NULL;
	}
	return wl_resource_get_user_data(resource);
}

static void virtual_pointer_motion(struct wl_client *client,
		struct wl_resource *resource, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
	struct wlr_virtual_pointer_v1 *pointer =
		virtual_pointer_from_resource(resource);
	(void)client;
	if (!pointer) {
		return;
	}
	struct wlr_virtual_pointer_manager_v1 *manager =
		wl_resource_get_user_data(pointer->resource);
	(void)manager;
	Server *server = virtual_pointer_server;
	if (!server || !server->cursor) {
		return;
	}
	wyo_cursor_warp(server->cursor, NULL,
		wl_fixed_to_double(x), wl_fixed_to_double(y));
	process_cursor(server, time);
}

static void virtual_pointer_motion_absolute(struct wl_client *client,
		struct wl_resource *resource, uint32_t time, uint32_t x, uint32_t y,
		uint32_t x_extent, uint32_t y_extent) {
	struct wlr_virtual_pointer_v1 *pointer =
		virtual_pointer_from_resource(resource);
	(void)client;
	if (!pointer) {
		return;
	}
	Server *server = virtual_pointer_server;
	if (!server || !server->cursor || !server->output_layout) {
		return;
	}
	struct wlr_box extents;
	wyo_output_layout_get_box(server->output_layout, NULL, &extents);
	double lx = extents.x, ly = extents.y;
	if (x_extent > 0) {
		lx += (double)x / (double)x_extent * (double)extents.width;
	}
	if (y_extent > 0) {
		ly += (double)y / (double)y_extent * (double)extents.height;
	}
	wyo_cursor_warp(server->cursor, NULL, lx, ly);
	process_cursor(server, time);
}

static void virtual_pointer_button(struct wl_client *client,
		struct wl_resource *resource, uint32_t time, uint32_t button,
		uint32_t state) {
	struct wlr_virtual_pointer_v1 *pointer =
		virtual_pointer_from_resource(resource);
	(void)client;
	if (!pointer) {
		return;
	}
	Server *server = virtual_pointer_server;
	if (!server) {
		return;
	}
	struct wlr_pointer_button_event event = {
		.pointer = &pointer->pointer,
		.time_msec = time,
		.button = button,
		.state = state,
	};
	handle_cursor_button(&server->cursor_button, &event);
}

static void virtual_pointer_axis(struct wl_client *client,
		struct wl_resource *resource, uint32_t time, uint32_t axis,
		wl_fixed_t value) {
	struct wlr_virtual_pointer_v1 *pointer =
		virtual_pointer_from_resource(resource);
	(void)client;
	if (!pointer || axis > 1) {
		return;
	}
	pointer->axis_event[axis].pointer = &pointer->pointer;
	pointer->axis_event[axis].time_msec = time;
	pointer->axis_event[axis].orientation = axis;
	pointer->axis_event[axis].relative_direction =
		WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL;
	pointer->axis_event[axis].delta = wl_fixed_to_double(value);
	pointer->axis_event[axis].delta_discrete = 0;
	pointer->axis_valid[axis] = true;
}

static void virtual_pointer_axis_source(struct wl_client *client,
		struct wl_resource *resource, uint32_t axis_source) {
	struct wlr_virtual_pointer_v1 *pointer =
		virtual_pointer_from_resource(resource);
	(void)client;
	if (!pointer) {
		return;
	}
	pointer->axis_event[0].source = axis_source;
	pointer->axis_event[1].source = axis_source;
}

static void virtual_pointer_frame(struct wl_client *client,
		struct wl_resource *resource) {
	struct wlr_virtual_pointer_v1 *pointer =
		virtual_pointer_from_resource(resource);
	(void)client;
	if (!pointer) {
		return;
	}
	Server *server = virtual_pointer_server;
	if (!server) {
		return;
	}
	for (int i = 0; i < 2; i++) {
		if (pointer->axis_valid[i]) {
			handle_cursor_axis(&server->cursor_axis,
				&pointer->axis_event[i]);
			pointer->axis_valid[i] = false;
		}
	}
}

static void virtual_pointer_request_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct zwlr_virtual_pointer_v1_interface virtual_pointer_impl_vptr = {
	.motion = virtual_pointer_motion,
	.motion_absolute = virtual_pointer_motion_absolute,
	.button = virtual_pointer_button,
	.axis = virtual_pointer_axis,
	.axis_source = virtual_pointer_axis_source,
	.frame = virtual_pointer_frame,
	.destroy = virtual_pointer_request_destroy,
};

static void virtual_pointer_resource_destroy(struct wl_resource *resource) {
	struct wlr_virtual_pointer_v1 *pointer =
		virtual_pointer_from_resource(resource);
	if (!pointer) {
		return;
	}
	wl_list_remove(&pointer->link);
	wyo_pointer_finish(&pointer->pointer);
	free(pointer);
}

static void virtual_pointer_manager_create_virtual_pointer(
		struct wl_client *client, struct wl_resource *manager_resource,
		uint32_t id, struct wl_resource *seat_resource) {
	struct wlr_virtual_pointer_manager_v1 *manager =
		wl_resource_get_user_data(manager_resource);
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_resource(seat_resource);
	struct wl_resource *resource = wl_resource_create(client,
		&zwlr_virtual_pointer_v1_interface,
		wl_resource_get_version(manager_resource), id);
	if (!resource) {
		return;
	}

	if (!seat_client || !seat_client->seat) {
		wl_resource_set_implementation(resource, &virtual_pointer_impl_vptr,
			NULL, virtual_pointer_resource_destroy);
		return;
	}

	struct wlr_virtual_pointer_v1 *pointer =
		calloc(1, sizeof(struct wlr_virtual_pointer_v1));
	if (!pointer) {
		wl_resource_destroy(resource);
		return;
	}
	pointer->resource = resource;
	pointer->axis_event[0].source = WL_POINTER_AXIS_SOURCE_WHEEL;
	pointer->axis_event[1].source = WL_POINTER_AXIS_SOURCE_WHEEL;

	wl_resource_set_implementation(resource, &virtual_pointer_impl_vptr,
		pointer, virtual_pointer_resource_destroy);

	wyo_pointer_init(&pointer->pointer, &virtual_pointer_impl,
		"Virtual Pointer");

	wl_list_insert(&manager->virtual_pointers, &pointer->link);

	struct wlr_virtual_pointer_v1_new_pointer_event event = {
		.new_pointer = pointer,
		.suggested_seat = (struct wlr_seat *)seat_client->seat,
		.suggested_output = NULL,
	};
	wl_signal_emit_mutable(&manager->events.new_virtual_pointer, &event);

	Server *server = virtual_pointer_server;
	if (server && server->backend) {
		wl_signal_emit_mutable(&server->backend->events.new_input,
			&pointer->pointer.base);
	}
}

static void virtual_pointer_manager_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct zwlr_virtual_pointer_manager_v1_interface
		virtual_pointer_manager_impl = {
	.create_virtual_pointer = virtual_pointer_manager_create_virtual_pointer,
	.destroy = virtual_pointer_manager_destroy,
};

static void virtual_pointer_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_virtual_pointer_manager_v1 *manager = data;
	struct wl_resource *resource = wl_resource_create(client,
		&zwlr_virtual_pointer_manager_v1_interface, version, id);
	if (!resource) {
		return;
	}
	wl_resource_set_implementation(resource, &virtual_pointer_manager_impl,
		manager, NULL);
}

static void virtual_pointer_manager_display_destroy(
		struct wl_listener *listener, void *data) {
	struct wlr_virtual_pointer_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	(void)data;
	wl_global_destroy(manager->global);
	free(manager);
}

struct wlr_virtual_pointer_manager_v1 *wlr_virtual_pointer_manager_v1_create(
		struct wl_display *display) {
	struct wlr_virtual_pointer_manager_v1 *manager =
		calloc(1, sizeof(struct wlr_virtual_pointer_manager_v1));
	if (!manager) {
		return NULL;
	}
	manager->global = wl_global_create(display,
		&zwlr_virtual_pointer_manager_v1_interface, 1, manager,
		virtual_pointer_manager_bind);
	if (!manager->global) {
		free(manager);
		return NULL;
	}
	wl_list_init(&manager->virtual_pointers);
	wl_signal_init(&manager->events.new_virtual_pointer);
	wl_signal_init(&manager->events.destroy);

	manager->display_destroy.notify = virtual_pointer_manager_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

void input_set_virtual_pointer_server(Server *server) {
	virtual_pointer_server = server;
}

/* ------------------------------------------------------------------ */
/* wp_pointer_warp_v1, ported in-tree from wlroots                    */
/* types/pointer_warp_v1 (MIT licensed).                              */
/* ------------------------------------------------------------------ */

static Server *pointer_warp_server;

struct pointer_warp_find {
	struct wyo_surface *surface;
	bool found;
	int lx, ly;
	int dst_w, dst_h;
	int buf_w, buf_h;
	int src_x, src_y;
};

static void pointer_warp_find_buffer(struct wyo_scene_buffer *buffer,
		int sx, int sy, void *data) {
	struct pointer_warp_find *find = data;
	if (find->found) {
		return;
	}
	struct wyo_scene_surface *ss = wyo_scene_surface_try_from_buffer(buffer);
	if (!ss || ss->surface != find->surface) {
		return;
	}
	find->found = true;
	find->lx = sx;
	find->ly = sy;
	find->dst_w = buffer->dst_width > 0 ? buffer->dst_width : buffer->buffer_width;
	find->dst_h = buffer->dst_height > 0 ? buffer->dst_height : buffer->buffer_height;
	find->buf_w = buffer->buffer_width;
	find->buf_h = buffer->buffer_height;
	find->src_x = (int)buffer->src_box.x;
	find->src_y = (int)buffer->src_box.y;
}

static void pointer_warp_handle_warp(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *surface_resource,
		struct wl_resource *pointer_resource, wl_fixed_t x, wl_fixed_t y,
		uint32_t serial) {
	(void)client; (void)resource;
	Server *server = pointer_warp_server;
	if (!server || !server->cursor || !server->seat || !server->scene_tree) {
		return;
	}
	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_pointer_resource(pointer_resource);
	if (!seat_client || seat_client->seat != server->seat) {
		return;
	}
	if (!wyo_seat_client_validate_event_serial(seat_client, serial)) {
		return;
	}
	/* Honor only when the surface has pointer focus (an implicit
	 * grab keeps pointer focus on the origin surface in wyoWM). */
	if (server->seat->pointer_state.focused_surface != surface) {
		return;
	}
	double px = wl_fixed_to_double(x), py = wl_fixed_to_double(y);
	struct pointer_warp_find find = { .surface = surface };
	wyo_scene_node_for_each_buffer(&server->scene_tree->node,
		pointer_warp_find_buffer, &find);
	if (!find.found || find.buf_w <= 0 || find.buf_h <= 0) {
		return;
	}
	if (px < 0 || py < 0 || px >= find.dst_w || py >= find.dst_h) {
		return;
	}
	double gx = find.lx + find.src_x + px * find.dst_w / find.buf_w;
	double gy = find.ly + find.src_y + py * find.dst_h / find.buf_h;
	if (wyo_cursor_warp(server->cursor, NULL, gx, gy)) {
		process_cursor(server, wl_display_next_serial(server->display));
	}
}

static void pointer_warp_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct wp_pointer_warp_v1_interface pointer_warp_impl = {
	.destroy = pointer_warp_handle_destroy,
	.warp_pointer = pointer_warp_handle_warp,
};

static void pointer_warp_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	(void)data;
	struct wl_resource *resource = wl_resource_create(client,
			&wp_pointer_warp_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &pointer_warp_impl, NULL, NULL);
}

void wyo_pointer_warp_v1_create(struct wl_display *display) {
	struct wl_global *global = wl_global_create(display,
			&wp_pointer_warp_v1_interface, 1, NULL, pointer_warp_bind);
	if (!global) {
		return;
	}
}

void input_set_pointer_warp_server(Server *server) {
	pointer_warp_server = server;
}

/* ------------------------------------------------------------------ */
/* ext-data-control protocol, ported in-tree from wlroots           */
/* types/ext_data_control_v1 (MIT licensed).                        */
/* ------------------------------------------------------------------ */

struct ext_primary_wrapper {
	struct wyo_primary_selection_source base;
	struct ext_data_control_source *ext;
};

struct ext_data_control_source {
	struct wyo_data_source base;
	struct wl_resource *resource;
	struct ext_primary_wrapper *primary_wrapper;
};

static void ext_primary_wrapper_send(struct wyo_primary_selection_source *source,
		const char *mime_type, int32_t fd) {
	struct ext_primary_wrapper *wrapper =
		wl_container_of(source, wrapper, base);
	ext_data_control_source_v1_send_send(wrapper->ext->resource, mime_type, fd);
	close(fd);
}

static void ext_primary_wrapper_destroy_impl(struct wyo_primary_selection_source *source) {
	struct ext_primary_wrapper *wrapper =
		wl_container_of(source, wrapper, base);
	if (wrapper->ext) {
		wrapper->ext->primary_wrapper = NULL;
	}
	free(wrapper);
}

static const struct wyo_primary_selection_source_impl ext_primary_wrapper_impl = {
	.send = ext_primary_wrapper_send,
	.destroy = ext_primary_wrapper_destroy_impl,
};

static void ext_ctrl_source_send(struct wyo_data_source *source,
		const char *mime_type, int32_t fd) {
	struct ext_data_control_source *ext_source =
		wl_container_of(source, ext_source, base);
	ext_data_control_source_v1_send_send(ext_source->resource, mime_type, fd);
	close(fd);
}

static void ext_ctrl_source_destroy_impl(struct wyo_data_source *source) {
	struct ext_data_control_source *ext_source =
		wl_container_of(source, ext_source, base);
	ext_data_control_source_v1_send_cancelled(ext_source->resource);
	wl_resource_set_user_data(ext_source->resource, NULL);
	free(ext_source);
}

static const struct wyo_data_source_impl ext_ctrl_source_impl = {
	.send = ext_ctrl_source_send,
	.destroy = ext_ctrl_source_destroy_impl,
};

static void ext_ctrl_source_offer(struct wl_client *client,
		struct wl_resource *resource, const char *mime_type) {
	struct ext_data_control_source *source = wl_resource_get_user_data(resource);
	(void)client;
	if (!source) {
		return;
	}
	char **mime_type_ptr = wl_array_add(&source->base.mime_types, sizeof(*mime_type_ptr));
	if (mime_type_ptr) {
		*mime_type_ptr = strdup(mime_type);
	}
}

static void ext_ctrl_source_request_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_data_control_source_v1_interface ext_ctrl_source_interface = {
	.offer = ext_ctrl_source_offer,
	.destroy = ext_ctrl_source_request_destroy,
};

static void ext_ctrl_source_resource_destroy(struct wl_resource *resource) {
	struct ext_data_control_source *source = wl_resource_get_user_data(resource);
	if (source) {
		if (source->primary_wrapper) {
			wyo_primary_selection_source_destroy(&source->primary_wrapper->base);
		}
		wyo_data_source_destroy(&source->base);
	}
}

static void ext_offer_request_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_data_control_offer_v1_interface ext_data_control_offer_impl = {
	.receive = data_offer_handle_receive,
	.destroy = ext_offer_request_destroy,
};

static void ext_primary_offer_receive(struct wl_client *client,
		struct wl_resource *resource, const char *mime_type, int32_t fd) {
	struct wlr_ext_data_control_device_v1 *device =
		wl_resource_get_user_data(resource);
	(void)client;
	if (!device || !device->seat) {
		close(fd);
		return;
	}
	struct wyo_seat *seat = (struct wyo_seat *)device->seat;
	if (seat->primary_selection_source == NULL) {
		close(fd);
		return;
	}
	wyo_primary_selection_source_send(
		(struct wyo_primary_selection_source *)seat->primary_selection_source,
		mime_type, fd);
}

static void ext_primary_offer_resource_destroy(struct wl_resource *resource) {
	struct wlr_ext_data_control_device_v1 *device =
		wl_resource_get_user_data(resource);
	if (device && device->primary_selection_offer_resource == resource) {
		device->primary_selection_offer_resource = NULL;
	}
}

static const struct ext_data_control_offer_v1_interface ext_primary_offer_impl = {
	.receive = ext_primary_offer_receive,
	.destroy = ext_offer_request_destroy,
};

static void ext_device_send_selection(
		struct wlr_ext_data_control_device_v1 *device,
		struct wyo_data_source *source, bool primary);

/* Make a replaced ext offer inert; never wl_resource_destroy() it.
 * Destroying the resource frees its object ID server-side while
 * the client proxy still exists, so libwayland reuses that ID for
 * the next offer and the client dies with "not a valid new object
 * id (4278190080), message data_offer(n)". Inert (same pattern as
 * wl_data_device offers): detach the offer, keep the resource
 * alive until the client destroys its proxy. */
static void ext_selection_offer_inert(
		struct wlr_ext_data_control_device_v1 *device,
		struct wl_resource *resource) {
	if (!resource || !device || !device->seat) {
		return;
	}
	/* Never dereference the stored resource: the client may have
	 * destroyed its offer proxy already (freeing the resource)
	 * without clearing device->selection_offer_resource. Scan the
	 * seat's live offers by pointer equality instead; a live offer
	 * for this resource gets inerted, anything else is already
	 * inert or gone. */
	struct wyo_seat *seat = (struct wyo_seat *)device->seat;
	struct wyo_data_offer *offer;
	wl_list_for_each(offer, &seat->selection_offers, link) {
		if (offer->resource == resource) {
			data_offer_destroy(offer);
			return;
		}
	}
}

static void ext_primary_offer_inert(
		struct wlr_ext_data_control_device_v1 *device,
		struct wl_resource *resource) {
	if (!resource) {
		return;
	}
	wl_resource_set_user_data(resource, NULL);
	if (device && device->primary_selection_offer_resource == resource) {
		device->primary_selection_offer_resource = NULL;
	}
}

static void ext_device_send_primary_selection(
		struct wlr_ext_data_control_device_v1 *device,
		struct wyo_primary_selection_source *source) {
	ext_primary_offer_inert(device, device->primary_selection_offer_resource);
	if (!source) {
		ext_data_control_device_v1_send_primary_selection(device->resource, NULL);
		return;
	}
	struct wl_client *client = wl_resource_get_client(device->resource);
	struct wl_resource *offer = wl_resource_create(client,
		&ext_data_control_offer_v1_interface,
		wl_resource_get_version(device->resource), 0);
	if (!offer) {
		ext_data_control_device_v1_send_primary_selection(device->resource, NULL);
		return;
	}
	wl_resource_set_implementation(offer, &ext_primary_offer_impl, device,
		ext_primary_offer_resource_destroy);
	device->primary_selection_offer_resource = offer;

	ext_data_control_device_v1_send_data_offer(device->resource, offer);
	char **p;
	wl_array_for_each(p, &source->mime_types) {
		ext_data_control_offer_v1_send_offer(offer, *p);
	}
	ext_data_control_device_v1_send_primary_selection(device->resource, offer);
}

static void ext_device_send_selection(
		struct wlr_ext_data_control_device_v1 *device,
		struct wyo_data_source *source, bool primary) {
	if (primary) {
		ext_device_send_primary_selection(device,
			(struct wyo_primary_selection_source *)source);
		return;
	}
	ext_selection_offer_inert(device, device->selection_offer_resource);
	device->selection_offer_resource = NULL;
	if (!source) {
		ext_data_control_device_v1_send_selection(device->resource, NULL);
		return;
	}
	struct wyo_seat *seat = (struct wyo_seat *)device->seat;
	struct wyo_seat_client *seat_client =
		wyo_seat_client_for_wl_client(seat,
			wl_resource_get_client(device->resource));
	if (!seat_client) {
		ext_data_control_device_v1_send_selection(device->resource, NULL);
		return;
	}
	struct wyo_data_offer *offer = data_offer_create_inner(seat_client,
		device->resource, source, WLR_DATA_OFFER_SELECTION,
		&ext_data_control_offer_v1_interface, &ext_data_control_offer_impl,
		data_offer_handle_resource_destroy,
		ext_data_control_device_v1_send_data_offer,
		ext_data_control_offer_v1_send_offer);
	if (!offer) {
		ext_data_control_device_v1_send_selection(device->resource, NULL);
		return;
	}
	device->selection_offer_resource = offer->resource;
	ext_data_control_device_v1_send_selection(device->resource, offer->resource);
}

static void ext_device_seat_destroy(struct wl_listener *listener, void *data) {
	struct wlr_ext_data_control_device_v1 *device =
		wl_container_of(listener, device, seat_destroy);
	(void)data;
	wl_resource_destroy(device->resource);
}

static void ext_device_seat_set_selection(struct wl_listener *listener, void *data) {
	struct wlr_ext_data_control_device_v1 *device =
		wl_container_of(listener, device, seat_set_selection);
	struct wyo_seat *seat = data;
	ext_device_send_selection(device, seat->selection_source, false);
}

static void ext_device_seat_set_primary_selection(struct wl_listener *listener, void *data) {
	struct wlr_ext_data_control_device_v1 *device =
		wl_container_of(listener, device, seat_set_primary_selection);
	struct wyo_seat *seat = data;
	ext_device_send_selection(device,
		(struct wyo_data_source *)seat->primary_selection_source, true);
}

static void ext_device_resource_destroy(struct wl_resource *resource) {
	struct wlr_ext_data_control_device_v1 *device =
		wl_resource_get_user_data(resource);
	if (!device) {
		return;
	}
	wl_list_remove(&device->link);
	wl_list_remove(&device->seat_destroy.link);
	wl_list_remove(&device->seat_set_selection.link);
	wl_list_remove(&device->seat_set_primary_selection.link);
	ext_selection_offer_inert(device, device->selection_offer_resource);
	device->selection_offer_resource = NULL;
	ext_primary_offer_inert(device, device->primary_selection_offer_resource);
	free(device);
}

static void ext_device_set_selection(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *source_resource) {
	struct wlr_ext_data_control_device_v1 *device =
		wl_resource_get_user_data(resource);
	if (!device) {
		return;
	}
	struct wyo_seat *seat = (struct wyo_seat *)device->seat;
	struct ext_data_control_source *source = source_resource ?
		wl_resource_get_user_data(source_resource) : NULL;
	wyo_seat_set_selection(seat, source ? &source->base : NULL,
		wl_display_next_serial(wl_client_get_display(client)));
}

static void ext_device_set_primary_selection(struct wl_client *client,
		struct wl_resource *resource, struct wl_resource *source_resource) {
	struct wlr_ext_data_control_device_v1 *device =
		wl_resource_get_user_data(resource);
	if (!device) {
		return;
	}
	struct wyo_seat *seat = (struct wyo_seat *)device->seat;
	struct ext_data_control_source *source = source_resource ?
		wl_resource_get_user_data(source_resource) : NULL;
	struct wyo_primary_selection_source *primary = NULL;
	if (source) {
		if (!source->primary_wrapper) {
			struct ext_primary_wrapper *wrapper =
				calloc(1, sizeof(struct ext_primary_wrapper));
			if (!wrapper) {
				return;
			}
			wrapper->ext = source;
			wyo_primary_selection_source_init(&wrapper->base,
				&ext_primary_wrapper_impl);
			char **p;
			wl_array_for_each(p, &source->base.mime_types) {
				char **dst = wl_array_add(&wrapper->base.mime_types, sizeof(*dst));
				if (dst) {
					*dst = strdup(*p);
				}
			}
			source->primary_wrapper = wrapper;
		}
		primary = &source->primary_wrapper->base;
	}
	wyo_seat_set_primary_selection(seat, primary,
		wl_display_next_serial(wl_client_get_display(client)));
}

static void ext_device_request_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_data_control_device_v1_interface ext_device_impl = {
	.set_selection = ext_device_set_selection,
	.destroy = ext_device_request_destroy,
	.set_primary_selection = ext_device_set_primary_selection,
};

static void ext_manager_create_data_source(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id) {
	struct ext_data_control_source *source =
		calloc(1, sizeof(struct ext_data_control_source));
	if (!source) {
		return;
	}
	uint32_t version = wl_resource_get_version(manager_resource);
	source->resource = wl_resource_create(client,
		&ext_data_control_source_v1_interface, version, id);
	if (!source->resource) {
		free(source);
		return;
	}
	wl_resource_set_implementation(source->resource, &ext_ctrl_source_interface,
		source, ext_ctrl_source_resource_destroy);
	wyo_data_source_init(&source->base, &ext_ctrl_source_impl);
}

static void ext_manager_get_data_device(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id,
		struct wl_resource *seat_resource) {
	struct wlr_ext_data_control_manager_v1 *manager =
		wl_resource_get_user_data(manager_resource);
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_resource(seat_resource);
	struct wl_resource *resource = wl_resource_create(client,
		&ext_data_control_device_v1_interface,
		wl_resource_get_version(manager_resource), id);
	if (!resource) {
		return;
	}
	if (!seat_client || !seat_client->seat) {
		wl_resource_set_implementation(resource, &ext_device_impl, NULL,
			NULL);
		return;
	}

	struct wlr_ext_data_control_device_v1 *device = NULL;
	{
		device = calloc(1, sizeof(struct wlr_ext_data_control_device_v1));
		if (!device) {
			wl_resource_destroy(resource);
			return;
		}
		device->manager = manager;
		device->seat = (struct wlr_seat *)seat_client->seat;
		wl_list_insert(&manager->devices, &device->link);

		device->seat_destroy.notify = ext_device_seat_destroy;
		wl_signal_add(&seat_client->seat->events.destroy,
			&device->seat_destroy);
		device->seat_set_selection.notify = ext_device_seat_set_selection;
		wl_signal_add(&seat_client->seat->events.set_selection,
			&device->seat_set_selection);
		device->seat_set_primary_selection.notify =
			ext_device_seat_set_primary_selection;
		wl_signal_add(&seat_client->seat->events.set_primary_selection,
			&device->seat_set_primary_selection);

		wl_signal_emit_mutable(&manager->events.new_device, device);
	}
	device->resource = resource;
	wl_resource_set_implementation(resource, &ext_device_impl, device,
		ext_device_resource_destroy);

	ext_device_send_selection(device, seat_client->seat->selection_source, false);
	ext_device_send_selection(device,
		(struct wyo_data_source *)seat_client->seat->primary_selection_source, true);
}

static void ext_manager_destroy_req(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_data_control_manager_v1_interface ext_manager_impl = {
	.create_data_source = ext_manager_create_data_source,
	.get_data_device = ext_manager_get_data_device,
	.destroy = ext_manager_destroy_req,
};

static void ext_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_ext_data_control_manager_v1 *manager = data;
	struct wl_resource *resource = wl_resource_create(client,
		&ext_data_control_manager_v1_interface, version, id);
	if (!resource) {
		return;
	}
	wl_resource_set_implementation(resource, &ext_manager_impl, manager, NULL);
}

static void ext_manager_display_destroy(struct wl_listener *listener, void *data) {
	struct wlr_ext_data_control_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	(void)data;
	wl_global_destroy(manager->global);
	free(manager);
}

struct wlr_ext_data_control_manager_v1 *wlr_ext_data_control_manager_v1_create(
		struct wl_display *display, uint32_t version) {
	struct wlr_ext_data_control_manager_v1 *manager =
		calloc(1, sizeof(struct wlr_ext_data_control_manager_v1));
	if (!manager) {
		return NULL;
	}
	manager->global = wl_global_create(display,
		&ext_data_control_manager_v1_interface, version, manager,
		ext_manager_bind);
	if (!manager->global) {
		free(manager);
		return NULL;
	}
	wl_list_init(&manager->devices);
	wl_signal_init(&manager->events.destroy);
	wl_signal_init(&manager->events.new_device);

	manager->display_destroy.notify = ext_manager_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	return manager;
}

/* ------------------------------------------------------------------ */
/* ext-idle-notify protocol, ported in-tree from wlroots           */
/* types/idle_notify_v1 (MIT licensed).                             */
/* ------------------------------------------------------------------ */

struct ext_idle_notification {
	struct wl_resource *resource;
	struct wyo_seat *seat;
	uint32_t timeout_ms;
	bool ignore_inhibitors;
	bool idled;
	struct wl_event_source *timer;
	struct wl_listener seat_destroy;
	struct wl_list link; // wlr_idle_notifier_v1.notifications
};

static struct wlr_idle_notifier_v1 *idle_notifier_instance;
static struct wl_event_loop *idle_notifier_loop;
static int64_t idle_last_activity_ms;

static bool idle_inhibitors_active(void) {
	if (!idle_inhibit_manager_instance) {
		return false;
	}
	struct wyo_idle_inhibitor_v1 *inhibitor;
	wl_list_for_each(inhibitor, &idle_inhibit_manager_instance->inhibitors, link) {
		if (inhibitor->surface && inhibitor->surface->mapped) {
			return true;
		}
	}
	return false;
}

static int ext_idle_notification_timer(void *data) {
	struct ext_idle_notification *notification = data;
	struct wlr_idle_notifier_v1 *notifier = idle_notifier_instance;
	if (!notifier || notification->idled) {
		return 0;
	}
	if (!notification->ignore_inhibitors &&
			(notifier->inhibited || idle_inhibitors_active())) {
		return 250; // poll again while inhibited
	}
	int64_t now = get_current_time_msec();
	int64_t elapsed = now - idle_last_activity_ms;
	if (elapsed >= (int64_t)notification->timeout_ms) {
		notification->idled = true;
		ext_idle_notification_v1_send_idled(notification->resource);
		return 0;
	}
	return (int)(notification->timeout_ms - elapsed);
}

void wlr_idle_notifier_v1_notify_activity(struct wlr_idle_notifier_v1 *notifier,
		struct wlr_seat *seat) {
	if (!notifier) {
		return;
	}
	idle_last_activity_ms = get_current_time_msec();
	struct ext_idle_notification *notification;
	wl_list_for_each(notification, &notifier->notifications, link) {
		if (notification->seat != (struct wyo_seat *)seat) {
			continue;
		}
		if (notification->idled) {
			notification->idled = false;
			ext_idle_notification_v1_send_resumed(notification->resource);
			wl_event_source_timer_update(notification->timer,
				notification->timeout_ms);
		}
	}
}

static void ext_idle_activity(struct wyo_seat *seat) {
	if (idle_notifier_instance) {
		wlr_idle_notifier_v1_notify_activity(idle_notifier_instance,
			(struct wlr_seat *)seat);
	}
}

void wlr_idle_notifier_v1_set_inhibited(struct wlr_idle_notifier_v1 *notifier,
		bool inhibited) {
	if (!notifier) {
		return;
	}
	notifier->inhibited = inhibited;
}

static void ext_idle_notification_seat_destroy(struct wl_listener *listener, void *data) {
	struct ext_idle_notification *notification =
		wl_container_of(listener, notification, seat_destroy);
	(void)data;
	wl_resource_set_user_data(notification->resource, NULL);
}

static void ext_idle_notification_destroy(struct wl_resource *resource) {
	struct ext_idle_notification *notification =
		wl_resource_get_user_data(resource);
	if (!notification) {
		return;
	}
	wl_list_remove(&notification->link);
	wl_list_remove(&notification->seat_destroy.link);
	wl_event_source_remove(notification->timer);
	free(notification);
}

static void ext_idle_notification_request_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_idle_notification_v1_interface ext_idle_notification_impl = {
	.destroy = ext_idle_notification_request_destroy,
};

static void ext_idle_create_notification(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id,
		uint32_t timeout, struct wl_resource *seat_resource,
		bool ignore_inhibitors) {
	struct wlr_idle_notifier_v1 *notifier =
		wl_resource_get_user_data(manager_resource);
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_resource(seat_resource);
	struct wl_resource *resource = wl_resource_create(client,
		&ext_idle_notification_v1_interface,
		wl_resource_get_version(manager_resource), id);
	if (!resource) {
		return;
	}
	if (!seat_client || !seat_client->seat) {
		wl_resource_set_implementation(resource,
			&ext_idle_notification_impl, NULL,
			ext_idle_notification_destroy);
		return;
	}

	struct ext_idle_notification *notification =
		calloc(1, sizeof(struct ext_idle_notification));
	if (!notification) {
		wl_resource_destroy(resource);
		return;
	}
	notification->resource = resource;
	notification->seat = seat_client->seat;
	notification->timeout_ms = timeout;
	notification->ignore_inhibitors = ignore_inhibitors;

	wl_resource_set_implementation(resource, &ext_idle_notification_impl,
		notification, ext_idle_notification_destroy);

	notification->timer = wl_event_loop_add_timer(idle_notifier_loop,
		ext_idle_notification_timer, notification);
	if (!notification->timer) {
		wl_resource_destroy(resource);
		return;
	}
	wl_event_source_timer_update(notification->timer, timeout);

	notification->seat_destroy.notify = ext_idle_notification_seat_destroy;
	wl_signal_add(&seat_client->seat->events.destroy,
		&notification->seat_destroy);

	wl_list_insert(&notifier->notifications, &notification->link);
}

static void ext_idle_get_notification(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id,
		uint32_t timeout, struct wl_resource *seat_resource) {
	ext_idle_create_notification(client, manager_resource, id, timeout,
		seat_resource, false);
}

static void ext_idle_get_input_notification(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id,
		uint32_t timeout, struct wl_resource *seat_resource) {
	ext_idle_create_notification(client, manager_resource, id, timeout,
		seat_resource, true);
}

static void ext_idle_notifier_destroy_req(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct ext_idle_notifier_v1_interface ext_idle_notifier_impl = {
	.destroy = ext_idle_notifier_destroy_req,
	.get_idle_notification = ext_idle_get_notification,
	.get_input_idle_notification = ext_idle_get_input_notification,
};

static void ext_idle_notifier_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_idle_notifier_v1 *notifier = data;
	struct wl_resource *resource = wl_resource_create(client,
		&ext_idle_notifier_v1_interface, version, id);
	if (!resource) {
		return;
	}
	wl_resource_set_implementation(resource, &ext_idle_notifier_impl,
		notifier, NULL);
}

static void ext_idle_notifier_display_destroy(struct wl_listener *listener, void *data) {
	struct wlr_idle_notifier_v1 *notifier =
		wl_container_of(listener, notifier, display_destroy);
	(void)data;
	wl_global_destroy(notifier->global);
	free(notifier);
}

struct wlr_idle_notifier_v1 *wlr_idle_notifier_v1_create(
		struct wl_display *display) {
	struct wlr_idle_notifier_v1 *notifier =
		calloc(1, sizeof(struct wlr_idle_notifier_v1));
	if (!notifier) {
		return NULL;
	}
	notifier->global = wl_global_create(display,
		&ext_idle_notifier_v1_interface, 2, notifier,
		ext_idle_notifier_bind);
	if (!notifier->global) {
		free(notifier);
		return NULL;
	}
	wl_list_init(&notifier->notifications);
	idle_notifier_loop = wl_display_get_event_loop(display);
	idle_last_activity_ms = get_current_time_msec();

	notifier->display_destroy.notify = ext_idle_notifier_display_destroy;
	wl_display_add_destroy_listener(display, &notifier->display_destroy);

	idle_notifier_instance = notifier;
	return notifier;
}

/* ------------------------------------------------------------------ */
/* Input-method <-> text-input bridge. The IM and text-input_v3     */
/* protocol implementations above are independent (wlroots leaves   */
/* bridging to the compositor); this wires them together: focus/    */
/* enable state drives IM activate/deactivate, IM commits are       */
/* forwarded to the focused text input, and IM keyboard grabs take  */
/* over the seat keyboard.                                          */
/* ------------------------------------------------------------------ */

static struct wyo_text_input_manager_v3 *im_bridge_ti_manager;
static struct wl_list im_bridges_list;
static bool im_bridges_initialized;

struct im_bridge {
	struct wyo_input_method_v2 *im;
	struct wyo_text_input_v3 *active_ti;
	struct wl_listener im_commit;
	struct wl_listener im_destroy;
	struct wl_listener im_grab_keyboard;
	struct wl_listener im_new_popup;
	struct wl_listener seat_focus_change;
	struct wl_list link;
};

struct im_ti_listener {
	struct wl_listener enable;
	struct wl_listener disable;
	struct wl_listener destroy;
	struct wyo_text_input_v3 *ti;
};

static struct wyo_text_input_v3 *im_bridge_focused_text_input(struct wyo_seat *seat);

static struct im_bridge *im_bridge_for_seat(struct wyo_seat *seat) {
	struct im_bridge *bridge;
	wl_list_for_each(bridge, &im_bridges_list, link) {
		if (bridge->im->seat == seat) {
			return bridge;
		}
	}
	return NULL;
}

static struct wyo_text_input_v3 *im_bridge_focused_text_input(struct wyo_seat *seat) {
	if (!im_bridge_ti_manager || !seat) {
		return NULL;
	}
	struct wyo_surface *focused = seat->keyboard_state.focused_surface;
	if (!focused) {
		return NULL;
	}
	struct wyo_text_input_v3 *ti;
	wl_list_for_each(ti, &im_bridge_ti_manager->text_inputs, link) {
		if (ti->seat == seat && ti->focused_surface == focused) {
			return ti;
		}
	}
	return NULL;
}

static void im_bridge_activate(struct im_bridge *bridge,
		struct wyo_text_input_v3 *ti) {
	struct wyo_input_method_v2 *im = bridge->im;
	if (bridge->active_ti == ti && im->active) {
		return;
	}
	bridge->active_ti = ti;
	wyo_input_method_v2_send_activate(im);
	wyo_input_method_v2_send_surrounding_text(im,
		ti->current.surrounding.text,
		ti->current.surrounding.cursor,
		ti->current.surrounding.anchor);
	wyo_input_method_v2_send_text_change_cause(im, ti->current.text_change_cause);
	wyo_input_method_v2_send_content_type(im,
		ti->current.content_type.hint, ti->current.content_type.purpose);
	wyo_input_method_v2_send_done(im);
}

static void im_bridge_deactivate(struct im_bridge *bridge) {
	if (!bridge->active_ti) {
		return;
	}
	bridge->active_ti = NULL;
	if (bridge->im->active) {
		wyo_input_method_v2_send_deactivate(bridge->im);
	}
}

static Server *im_bridge_server;
void scene_node_get_size(struct wyo_scene_node *node, int *width, int *height);
static struct wl_list im_bridge_popups;

struct im_bridge_popup {
	struct wlr_input_popup_surface_v2 *popup;
	struct wyo_scene_tree *tree;
	struct wl_listener destroy;
	struct im_bridge *bridge;
	struct wl_list link;
};

static View *im_bridge_view_from_surface(struct wyo_surface *surface) {
	if (!im_bridge_server || !surface) {
		return NULL;
	}
	struct wyo_surface *root = wyo_surface_get_root_surface(surface);
	if (!root) {
		root = surface;
	}
	View *view;
	wl_list_for_each(view, &im_bridge_server->views, link) {
		if (view->type == VIEW_TYPE_XDG && view->xdg.xdg_surface &&
				view->xdg.xdg_surface->surface == root) {
			return view;
		}
#if defined(WYO_HAS_XWAYLAND)
		if (view->type == VIEW_TYPE_XWAYLAND && view->xwayland.xsurface &&
				view->xwayland.xsurface->surface == root) {
			return view;
		}
#endif
	}
	return NULL;
}

static void im_bridge_update_popup(struct im_bridge_popup *bp) {
	if (!bp->tree || !im_bridge_server) {
		return;
	}
	struct wyo_text_input_v3 *ti =
		im_bridge_focused_text_input(bp->bridge->im->seat);
	if (!ti || !ti->focused_surface) {
		return;
	}
	View *view = im_bridge_view_from_surface(ti->focused_surface);
	if (!view) {
		return;
	}
	struct wyo_scene_tree *parent = view->scene_tree ? view->scene_tree :
		view->root_tree;
	if (!parent) {
		return;
	}
	if (bp->tree->node.parent != parent) {
		wyo_scene_node_reparent(&bp->tree->node, parent);
	}
	int pw = 0, ph = 0;
	scene_node_get_size(&bp->tree->node, &pw, &ph);
	int x = ti->current.cursor_rectangle.x;
	int y = ti->current.cursor_rectangle.y + ti->current.cursor_rectangle.height;
	if (view->width > 0 && pw > 0) {
		if (x > view->width - pw) x = view->width - pw;
		if (x < 0) x = 0;
	}
	if (view->height > 0 && ph > 0) {
		if (y > view->height - ph) y = view->height - ph;
		if (y < 0) y = 0;
	}
	wyo_scene_node_set_position(&bp->tree->node, x, y);
	wyo_scene_node_raise_to_top(&bp->tree->node);
}

static void im_bridge_update_popups(struct im_bridge *bridge) {
	struct im_bridge_popup *bp;
	wl_list_for_each(bp, &im_bridge_popups, link) {
		if (bp->bridge == bridge) {
			im_bridge_update_popup(bp);
		}
	}
}

static void im_bridge_popup_destroy(struct wl_listener *listener, void *data) {
	struct im_bridge_popup *bp =
		wl_container_of(listener, bp, destroy);
	(void)data;
	wl_list_remove(&bp->link);
	wl_list_remove(&bp->destroy.link);
	if (bp->tree) {
		wyo_scene_node_destroy(&bp->tree->node);
	}
	free(bp);
}

static void im_bridge_handle_new_popup(struct wl_listener *listener, void *data) {
	struct im_bridge *bridge = wl_container_of(listener, bridge, im_new_popup);
	struct wlr_input_popup_surface_v2 *popup = data;
	if (!im_bridge_server || !popup || !popup->surface) {
		return;
	}
	struct wyo_text_input_v3 *ti =
		im_bridge_focused_text_input(bridge->im->seat);
	View *view = ti ? im_bridge_view_from_surface(ti->focused_surface) : NULL;
	struct wyo_scene_tree *parent = view ?
		(view->scene_tree ? view->scene_tree : view->root_tree) :
		im_bridge_server->scene_tree;
	if (!parent) {
		return;
	}
	struct im_bridge_popup *bp = calloc(1, sizeof(struct im_bridge_popup));
	if (!bp) {
		return;
	}
	bp->bridge = bridge;
	bp->popup = popup;
	bp->tree = wyo_scene_subsurface_tree_create(parent, popup->surface);
	if (!bp->tree) {
		free(bp);
		return;
	}
	bp->destroy.notify = im_bridge_popup_destroy;
	wl_signal_add(&popup->events.destroy, &bp->destroy);
	wl_list_insert(&im_bridge_popups, &bp->link);
	im_bridge_update_popup(bp);
}

static void im_bridge_handle_commit(struct wl_listener *listener, void *data) {
	struct im_bridge *bridge = wl_container_of(listener, bridge, im_commit);
	(void)data;
	struct wyo_input_method_v2 *im = bridge->im;
	struct wyo_text_input_v3 *ti = im_bridge_focused_text_input(im->seat);
	if (!ti || !ti->current_enabled) {
		return;
	}
	struct wyo_input_method_v2_state *state = &im->current;
	if (state->delete.before_length > 0 || state->delete.after_length > 0) {
		wyo_text_input_v3_send_delete_surrounding_text(ti,
			state->delete.before_length, state->delete.after_length);
	}
	if (state->commit_text) {
		wyo_text_input_v3_send_commit_string(ti, state->commit_text);
	}
	if (state->preedit.text) {
		wyo_text_input_v3_send_preedit_string(ti, state->preedit.text,
			state->preedit.cursor_begin, state->preedit.cursor_end);
	}
	wyo_text_input_v3_send_done(ti);
	im_bridge_update_popups(bridge);
}

/* --- IM keyboard grab --- */

struct im_grab_bridge {
	struct wyo_seat_keyboard_grab seat_grab;
	struct wyo_input_method_keyboard_grab_v2 *im_grab;
	struct wl_listener grab_destroy;
};

static void im_grab_seat_enter(struct wyo_seat_keyboard_grab *grab,
		struct wyo_surface *surface, const uint32_t keycodes[],
		size_t num_keycodes, const struct wlr_keyboard_modifiers *modifiers) {
	struct im_grab_bridge *bridge = grab->data;
	struct wlr_keyboard *keyboard = bridge->im_grab->keyboard;
	(void)surface; (void)keycodes; (void)num_keycodes;
	if (!keyboard || !keyboard->keymap_string) {
		return;
	}
	FILE *tmp = tmpfile();
	if (!tmp) {
		return;
	}
	int fd = fileno(tmp);
	if (write(fd, keyboard->keymap_string, keyboard->keymap_size) < 0) {
		close(fd);
		return;
	}
	zwp_input_method_keyboard_grab_v2_send_keymap(bridge->im_grab->resource,
		1, fd, keyboard->keymap_size);
	fclose(tmp);
	zwp_input_method_keyboard_grab_v2_send_repeat_info(
		bridge->im_grab->resource,
		keyboard->repeat_info.rate, keyboard->repeat_info.delay);
	struct wyo_seat_client *seat_client = bridge->im_grab->input_method->seat_client;
	zwp_input_method_keyboard_grab_v2_send_modifiers(
		bridge->im_grab->resource,
		seat_client ? wyo_seat_client_next_serial(seat_client) : 0,
		modifiers->depressed, modifiers->latched, modifiers->locked,
		modifiers->group);
}

static void im_grab_seat_key(struct wyo_seat_keyboard_grab *grab,
		uint32_t time_msec, uint32_t key, uint32_t state) {
	struct im_grab_bridge *bridge = grab->data;
	struct wyo_seat_client *seat_client = bridge->im_grab->input_method->seat_client;
	zwp_input_method_keyboard_grab_v2_send_key(bridge->im_grab->resource,
		seat_client ? wyo_seat_client_next_serial(seat_client) : 0,
		time_msec, key, state);
}

static void im_grab_seat_modifiers(struct wyo_seat_keyboard_grab *grab,
		const struct wlr_keyboard_modifiers *modifiers) {
	struct im_grab_bridge *bridge = grab->data;
	struct wyo_seat_client *seat_client = bridge->im_grab->input_method->seat_client;
	zwp_input_method_keyboard_grab_v2_send_modifiers(
		bridge->im_grab->resource,
		seat_client ? wyo_seat_client_next_serial(seat_client) : 0,
		modifiers->depressed, modifiers->latched, modifiers->locked,
		modifiers->group);
}

static void im_grab_seat_end(struct im_grab_bridge *bridge) {
	struct wyo_seat *seat = bridge->im_grab->input_method->seat;
	if (seat && seat->keyboard_state.grab == &bridge->seat_grab) {
		wyo_seat_keyboard_end_grab(seat);
	}
}

static void im_grab_seat_clear_focus(struct wyo_seat_keyboard_grab *grab) {
	im_grab_seat_end(grab->data);
}

static void im_grab_seat_cancel(struct wyo_seat_keyboard_grab *grab) {
	(void)grab;
}

static const struct wyo_keyboard_grab_interface im_grab_interface = {
	.enter = im_grab_seat_enter,
	.clear_focus = im_grab_seat_clear_focus,
	.key = im_grab_seat_key,
	.modifiers = im_grab_seat_modifiers,
	.cancel = im_grab_seat_cancel,
};

static void im_grab_bridge_destroy(struct wl_listener *listener, void *data) {
	struct im_grab_bridge *bridge =
		wl_container_of(listener, bridge, grab_destroy);
	(void)data;
	im_grab_seat_end(bridge);
	free(bridge);
}

static void im_bridge_handle_grab_keyboard(struct wl_listener *listener, void *data) {
	struct im_bridge *bridge = wl_container_of(listener, bridge, im_grab_keyboard);
	struct wyo_input_method_keyboard_grab_v2 *im_grab = data;
	struct wyo_seat *seat = bridge->im->seat;
	if (!im_grab || !seat || seat->keyboard_state.grab != seat->keyboard_state.default_grab) {
		return;
	}
	struct im_grab_bridge *grab_bridge = calloc(1, sizeof(struct im_grab_bridge));
	if (!grab_bridge) {
		return;
	}
	grab_bridge->im_grab = im_grab;
	grab_bridge->seat_grab.interface = &im_grab_interface;
	grab_bridge->seat_grab.data = grab_bridge;
	grab_bridge->grab_destroy.notify = im_grab_bridge_destroy;
	wl_signal_add(&im_grab->events.destroy, &grab_bridge->grab_destroy);
	wyo_seat_keyboard_start_grab(seat, &grab_bridge->seat_grab);
	/* Enter the currently focused surface with the IM grab. */
	if (seat->keyboard_state.focused_surface) {
		struct wlr_keyboard *keyboard = seat->keyboard_state.keyboard;
		static const uint32_t no_keys[] = {0};
		static const struct wlr_keyboard_modifiers no_mods = {0};
		im_grab_interface.enter(&grab_bridge->seat_grab,
			seat->keyboard_state.focused_surface,
			keyboard ? keyboard->keycodes : no_keys,
			keyboard ? keyboard->num_keycodes : 0,
			keyboard ? &keyboard->modifiers : &no_mods);
	}
}

static void im_bridge_handle_destroy(struct wl_listener *listener, void *data) {
	struct im_bridge *bridge = wl_container_of(listener, bridge, im_destroy);
	(void)data;
	wl_list_remove(&bridge->link);
	wl_list_remove(&bridge->im_destroy.link);
	wl_list_remove(&bridge->im_commit.link);
	wl_list_remove(&bridge->im_grab_keyboard.link);
	wl_list_remove(&bridge->im_new_popup.link);
	wl_list_remove(&bridge->seat_focus_change.link);
	free(bridge);
}

static void im_bridge_handle_focus_change(struct wl_listener *listener, void *data) {
	struct im_bridge *bridge = wl_container_of(listener, bridge, seat_focus_change);
	struct wyo_seat_keyboard_focus_change_event *event = data;
	struct wyo_text_input_v3 *ti = im_bridge_focused_text_input(bridge->im->seat);
	if (ti != bridge->active_ti) {
		im_bridge_deactivate(bridge);
	}
	if (ti && ti->current_enabled) {
		im_bridge_activate(bridge, ti);
	}
	im_bridge_update_popups(bridge);
	(void)event;
}

static void im_bridge_handle_new_input_method(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wyo_input_method_v2 *im = data;
	struct im_bridge *bridge = calloc(1, sizeof(struct im_bridge));
	if (!bridge) {
		return;
	}
	bridge->im = im;
	bridge->im_commit.notify = im_bridge_handle_commit;
	wl_signal_add(&im->events.commit, &bridge->im_commit);
	bridge->im_destroy.notify = im_bridge_handle_destroy;
	wl_signal_add(&im->events.destroy, &bridge->im_destroy);
	bridge->im_grab_keyboard.notify = im_bridge_handle_grab_keyboard;
	wl_signal_add(&im->events.grab_keyboard, &bridge->im_grab_keyboard);
	bridge->im_new_popup.notify = im_bridge_handle_new_popup;
	wl_signal_add(&im->events.new_popup_surface, &bridge->im_new_popup);
	bridge->seat_focus_change.notify = im_bridge_handle_focus_change;
	wl_signal_add(&im->seat->keyboard_state.events.focus_change,
		&bridge->seat_focus_change);
	wl_list_insert(&im_bridges_list, &bridge->link);

	struct wyo_text_input_v3 *ti = im_bridge_focused_text_input(im->seat);
	if (ti && ti->current_enabled) {
		im_bridge_activate(bridge, ti);
	}
}

/* per-text-input enable/disable listeners */
static void im_ti_handle_enable(struct wl_listener *listener, void *data) {
	struct im_ti_listener *l = wl_container_of(listener, l, enable);
	struct wyo_text_input_v3 *ti = l->ti;
	(void)data;
	struct im_bridge *bridge = im_bridge_for_seat(ti->seat);
	if (bridge && im_bridge_focused_text_input(ti->seat) == ti) {
		im_bridge_activate(bridge, ti);
	}
}

static void im_ti_handle_disable(struct wl_listener *listener, void *data) {
	struct im_ti_listener *l = wl_container_of(listener, l, disable);
	struct wyo_text_input_v3 *ti = l->ti;
	(void)data;
	struct im_bridge *bridge = im_bridge_for_seat(ti->seat);
	if (bridge && bridge->active_ti == ti) {
		im_bridge_deactivate(bridge);
	}
}

static void im_ti_handle_destroy(struct wl_listener *listener, void *data) {
	struct im_ti_listener *l = wl_container_of(listener, l, destroy);
	(void)data;
	wl_list_remove(&l->enable.link);
	wl_list_remove(&l->disable.link);
	wl_list_remove(&l->destroy.link);
	free(l);
}

static void im_bridge_handle_new_text_input(struct wl_listener *listener, void *data) {
	(void)listener;
	struct wyo_text_input_v3 *ti = data;
	struct im_ti_listener *l = calloc(1, sizeof(struct im_ti_listener));
	if (!l) {
		return;
	}
	l->ti = ti;
	l->enable.notify = im_ti_handle_enable;
	wl_signal_add(&ti->events.enable, &l->enable);
	l->disable.notify = im_ti_handle_disable;
	wl_signal_add(&ti->events.disable, &l->disable);
	l->destroy.notify = im_ti_handle_destroy;
	wl_signal_add(&ti->events.destroy, &l->destroy);
}

static struct wl_listener im_bridge_new_im_listener;
static struct wl_listener im_bridge_new_ti_listener;
static struct wl_listener im_bridge_display_destroy;
static struct wyo_input_method_manager_v2 *im_bridge_im_manager;
static struct wyo_text_input_manager_v3 *im_bridge_ti_manager_saved;

/* Runs before the managers' own display-destroy handlers
 * (added later = emitted earlier via list head insert),
 * detaching bridge listeners so their destroy-time
 * empty-list assertions hold. */
static void im_bridge_handle_display_destroy(struct wl_listener *listener, void *data) {
	(void)listener; (void)data;
	if (im_bridge_im_manager) {
		wl_list_remove(&im_bridge_new_im_listener.link);
		wl_list_init(&im_bridge_new_im_listener.link);
	}
	if (im_bridge_ti_manager_saved) {
		wl_list_remove(&im_bridge_new_ti_listener.link);
		wl_list_init(&im_bridge_new_ti_listener.link);
	}
}

/* Phase 1 (before either manager exists): register the display
 * destroy listener FIRST so it runs before the managers' own
 * destroy handlers (FIFO) and detaches bridge listeners in
 * time for their empty-list assertions. */
void input_method_bridge_init(Server *server) {
	if (!server || im_bridges_initialized) {
		return;
	}
	im_bridges_initialized = true;
	im_bridge_server = server;
	wl_list_init(&im_bridges_list);
	wl_list_init(&im_bridge_popups);
	struct wl_display *display = server->display;
	im_bridge_display_destroy.notify = im_bridge_handle_display_destroy;
	wl_display_add_destroy_listener(display, &im_bridge_display_destroy);
}

/* Phase 2 (after both managers exist): attach to their signals. */
void input_method_bridge_set_managers(
		struct wyo_input_method_manager_v2 *im_manager,
		struct wyo_text_input_manager_v3 *ti_manager) {
	if (!im_manager || !ti_manager) {
		return;
	}
	im_bridge_ti_manager = ti_manager;
	im_bridge_im_manager = im_manager;
	im_bridge_ti_manager_saved = ti_manager;
	im_bridge_new_im_listener.notify = im_bridge_handle_new_input_method;
	wl_signal_add(&im_manager->events.new_input_method,
		&im_bridge_new_im_listener);
	im_bridge_new_ti_listener.notify = im_bridge_handle_new_text_input;
	wl_signal_add(&ti_manager->events.new_text_input,
		&im_bridge_new_ti_listener);
}

/* ------------------------------------------------------------------ */
/* Keyboard shortcuts inhibit, ported in-tree from wlroots           */
/* types/keyboard_shortcuts_inhibit_v1 (MIT licensed).               */
/* wyoWM honors every inhibitor (auto-activate on creation).         */
/* ------------------------------------------------------------------ */

struct wyo_shortcuts_inhibitor {
	struct wlr_keyboard_shortcuts_inhibitor_v1 base;
	bool allowed;
	struct wl_listener seat_focus_change;
};

static struct wlr_keyboard_shortcuts_inhibit_manager_v1 *
	ks_inhibit_manager_instance;

static bool shortcuts_inhibited(struct Server *server) {
	if (!ks_inhibit_manager_instance || !server || !server->seat) {
		return false;
	}
	struct wlr_keyboard_shortcuts_inhibitor_v1 *inhibitor;
	wl_list_for_each(inhibitor,
			&ks_inhibit_manager_instance->inhibitors, link) {
		if (inhibitor->active &&
				inhibitor->seat == (struct wlr_seat *)server->seat) {
					return true;
		}
	}
	return false;
}

static void shortcuts_inhibitor_update(
		struct wyo_shortcuts_inhibitor *inhibitor) {
	struct wlr_keyboard_shortcuts_inhibitor_v1 *base = &inhibitor->base;
	struct wyo_seat *seat = (struct wyo_seat *)base->seat;
	bool want = inhibitor->allowed && base->surface && seat &&
		seat->keyboard_state.focused_surface == (struct wyo_surface *)base->surface;
	if (want == base->active) {
		return;
	}
	base->active = want;
	if (want) {
		zwp_keyboard_shortcuts_inhibitor_v1_send_active(base->resource);
	} else {
		zwp_keyboard_shortcuts_inhibitor_v1_send_inactive(base->resource);
	}
}

void wlr_keyboard_shortcuts_inhibitor_v1_activate(
		struct wlr_keyboard_shortcuts_inhibitor_v1 *base) {
	struct wyo_shortcuts_inhibitor *inhibitor =
		wl_container_of(base, inhibitor, base);
	inhibitor->allowed = true;
	shortcuts_inhibitor_update(inhibitor);
}

void wlr_keyboard_shortcuts_inhibitor_v1_deactivate(
		struct wlr_keyboard_shortcuts_inhibitor_v1 *base) {
	struct wyo_shortcuts_inhibitor *inhibitor =
		wl_container_of(base, inhibitor, base);
	inhibitor->allowed = false;
	shortcuts_inhibitor_update(inhibitor);
}

static void shortcuts_inhibitor_seat_focus_change(
		struct wl_listener *listener, void *data) {
	struct wyo_shortcuts_inhibitor *inhibitor =
		wl_container_of(listener, inhibitor, seat_focus_change);
	(void)data;
	shortcuts_inhibitor_update(inhibitor);
}

static void shortcuts_inhibitor_seat_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_shortcuts_inhibitor *inhibitor =
		wl_container_of(listener, inhibitor, base.seat_destroy);
	(void)data;
	wl_resource_set_user_data(inhibitor->base.resource, NULL);
}

static void shortcuts_inhibitor_surface_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_shortcuts_inhibitor *inhibitor =
		wl_container_of(listener, inhibitor, base.surface_destroy);
	(void)data;
	wl_resource_destroy(inhibitor->base.resource);
}

static void shortcuts_inhibitor_resource_destroy(
		struct wl_resource *resource) {
	struct wlr_keyboard_shortcuts_inhibitor_v1 *base =
		wl_resource_get_user_data(resource);
	if (!base) {
		return;
	}
	struct wyo_shortcuts_inhibitor *inhibitor =
		wl_container_of(base, inhibitor, base);
	wl_signal_emit_mutable(&base->events.destroy, base);
	wl_list_remove(&base->link);
	wl_list_remove(&base->surface_destroy.link);
	wl_list_remove(&base->seat_destroy.link);
	wl_list_remove(&inhibitor->seat_focus_change.link);
	free(inhibitor);
}

static void shortcuts_inhibitor_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct zwp_keyboard_shortcuts_inhibitor_v1_interface
		shortcuts_inhibitor_impl = {
	.destroy = shortcuts_inhibitor_handle_destroy,
};

static void shortcuts_manager_handle_create_inhibitor(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id,
		struct wl_resource *surface_resource,
		struct wl_resource *seat_resource) {
	struct wlr_keyboard_shortcuts_inhibit_manager_v1 *manager =
		wl_resource_get_user_data(manager_resource);
	struct wyo_seat_client *seat_client =
		wyo_seat_client_from_resource(seat_resource);
	struct wyo_surface *surface = surface_resource ?
		wyo_surface_from_resource(surface_resource) : NULL;
	struct wlr_keyboard_shortcuts_inhibitor_v1 *existing;
	wl_list_for_each(existing, &manager->inhibitors, link) {
		if (seat_client && existing->seat == (struct wlr_seat *)seat_client->seat &&
				existing->surface == (struct wlr_surface *)surface) {
			wl_resource_post_error(manager_resource,
				ZWP_KEYBOARD_SHORTCUTS_INHIBIT_MANAGER_V1_ERROR_ALREADY_INHIBITED,
				"shortcuts already inhibited for this surface");
			return;
		}
	}
	struct wl_resource *resource = wl_resource_create(client,
		&zwp_keyboard_shortcuts_inhibitor_v1_interface,
		wl_resource_get_version(manager_resource), id);
	if (!resource) {
		return;
	}
	if (!seat_client || !seat_client->seat) {
		wl_resource_set_implementation(resource, &shortcuts_inhibitor_impl,
			NULL, shortcuts_inhibitor_resource_destroy);
		return;
	}

	struct wyo_shortcuts_inhibitor *inhibitor =
		calloc(1, sizeof(struct wyo_shortcuts_inhibitor));
	if (!inhibitor) {
		wl_resource_destroy(resource);
		return;
	}
	wl_signal_init(&inhibitor->base.events.destroy);
	inhibitor->base.resource = resource;
	inhibitor->base.seat = (struct wlr_seat *)seat_client->seat;
	inhibitor->base.surface =
		surface_resource ? (struct wlr_surface *)wyo_surface_from_resource(surface_resource) : NULL;

	wl_resource_set_implementation(resource, &shortcuts_inhibitor_impl,
		&inhibitor->base, shortcuts_inhibitor_resource_destroy);

	inhibitor->base.surface_destroy.notify =
		shortcuts_inhibitor_surface_destroy;
	if (inhibitor->base.surface) {
		wl_signal_add(&((struct wyo_surface *)inhibitor->base.surface)->events.destroy,
			&inhibitor->base.surface_destroy);
	}
	inhibitor->base.seat_destroy.notify = shortcuts_inhibitor_seat_destroy;
	wl_signal_add(&seat_client->seat->events.destroy,
		&inhibitor->base.seat_destroy);
	inhibitor->seat_focus_change.notify = shortcuts_inhibitor_seat_focus_change;
	wl_signal_add(&seat_client->seat->keyboard_state.events.focus_change,
		&inhibitor->seat_focus_change);

	wl_list_insert(&manager->inhibitors, &inhibitor->base.link);

	wl_signal_emit_mutable(&manager->events.new_inhibitor, &inhibitor->base);
}

static void shortcuts_manager_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct zwp_keyboard_shortcuts_inhibit_manager_v1_interface
		shortcuts_manager_impl = {
	.inhibit_shortcuts =
		shortcuts_manager_handle_create_inhibitor,
	.destroy = shortcuts_manager_handle_destroy,
};

static void shortcuts_manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wlr_keyboard_shortcuts_inhibit_manager_v1 *manager = data;
	struct wl_resource *resource = wl_resource_create(client,
		&zwp_keyboard_shortcuts_inhibit_manager_v1_interface, version, id);
	if (!resource) {
		return;
	}
	wl_resource_set_implementation(resource, &shortcuts_manager_impl,
		manager, NULL);
}

static void shortcuts_manager_display_destroy(
		struct wl_listener *listener, void *data) {
	struct wlr_keyboard_shortcuts_inhibit_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	(void)data;
	wl_global_destroy(manager->global);
	free(manager);
}

static void shortcuts_manager_handle_new_inhibitor(
		struct wl_listener *listener, void *data) {
	struct wlr_keyboard_shortcuts_inhibitor_v1 *inhibitor = data;
	(void)listener;
	/* wyoWM honors every inhibitor request. */
	wlr_keyboard_shortcuts_inhibitor_v1_activate(inhibitor);
}

static struct wl_listener shortcuts_manager_new_inhibitor_listener;

struct wlr_keyboard_shortcuts_inhibit_manager_v1 *
wlr_keyboard_shortcuts_inhibit_v1_create(struct wl_display *display) {
	struct wlr_keyboard_shortcuts_inhibit_manager_v1 *manager =
		calloc(1, sizeof(struct wlr_keyboard_shortcuts_inhibit_manager_v1));
	if (!manager) {
		return NULL;
	}
	manager->global = wl_global_create(display,
		&zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1, manager,
		shortcuts_manager_bind);
	if (!manager->global) {
		free(manager);
		return NULL;
	}
	wl_list_init(&manager->inhibitors);
	wl_signal_init(&manager->events.new_inhibitor);
	wl_signal_init(&manager->events.destroy);

	manager->display_destroy.notify = shortcuts_manager_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	shortcuts_manager_new_inhibitor_listener.notify =
		shortcuts_manager_handle_new_inhibitor;
	wl_signal_add(&manager->events.new_inhibitor,
		&shortcuts_manager_new_inhibitor_listener);

	ks_inhibit_manager_instance = manager;
	return manager;
}
