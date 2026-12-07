#include "workspace.h"
#include "server.h"
#include "output.h"
#include "view.h"
#include "layout.h"
#include "ext_workspace.h"
#include <stdlib.h>
#include "input.h"
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_xcursor_manager.h>

typedef struct WorkspaceView {
    View *view;
    struct wl_list link;
} WorkspaceView;

static void workspace_clear_saved(Workspace *ws) {
    if (!ws) return;

    WorkspaceView *wv;
    WorkspaceView *tmp;

    wl_list_for_each_safe(wv, tmp, &ws->views, link) {
        wl_list_remove(&wv->link);
        free(wv);
    }

    wl_list_init(&ws->views);
}

Workspace *workspace_create(int id) {
	Workspace *ws = calloc(1, sizeof(Workspace));
	if (!ws) return NULL;
	ws->id = id;
	ws->active = false;
	ws->output = NULL;
	ws->handle = NULL;
	dwindle_init(&ws->layout);
	wl_list_init(&ws->views);
	wl_list_init(&ws->link);
	return ws;
}

void workspace_destroy(Workspace *ws) {
	if (!ws) return;
	workspace_clear_saved(ws);
	dwindle_destroy(&ws->layout);
	if (!wl_list_empty(&ws->link)) {
		wl_list_remove(&ws->link);
		wl_list_init(&ws->link);
	}
	free(ws);
}

void workspaces_init(Server *server) {
    if (!server) return;

    wl_list_init(&server->workspaces);

    for (int i = 1; i <= 10; i++) {
        Workspace *ws = workspace_create(i);
        if (ws) {
            wl_list_insert(server->workspaces.prev, &ws->link);
        }
    }
}

void workspaces_destroy(Server *server) {
    if (!server) return;

    Workspace *ws;
    Workspace *tmp;

    wl_list_for_each_safe(ws, tmp, &server->workspaces, link) {
        workspace_destroy(ws);
    }

    wl_list_init(&server->workspaces);
}

void workspace_add_view(Workspace *ws, View *view) {
    if (!ws || !view) return;

    if (view->workspace && view->workspace != ws) {
        fprintf(stderr, "wyowm: view %p (%s) moved from workspace %d to %d\n",
            (void *)view, view_app_id(view), view->workspace->id, ws->id);
    }

    WorkspaceView *existing;
    wl_list_for_each(existing, &ws->views, link) {
        if (existing->view == view) {
            view->workspace = ws;
            view->output = ws->output;
            dwindle_add_view(&ws->layout, view);
            return;
        }
    }

    WorkspaceView *wv = calloc(1, sizeof(WorkspaceView));
    if (!wv) return;

    view->workspace = ws;
    view->output = ws->output;

    wv->view = view;
    wl_list_insert(ws->views.prev, &wv->link);

    dwindle_add_view(&ws->layout, view);

    if (!ws->output && view->root_tree) {
        wlr_scene_node_set_enabled(&view->root_tree->node, false);
    }
}

void workspace_remove_view(Workspace *ws, View *view) {
    if (!ws || !view) return;

    dwindle_remove_view(&ws->layout, view);

    WorkspaceView *wv;
    WorkspaceView *tmp;
    wl_list_for_each_safe(wv, tmp, &ws->views, link) {
        if (wv->view == view) {
            wl_list_remove(&wv->link);
            free(wv);
            break;
        }
    }
}

#ifdef WYO_WS_DEBUG
/*
 * Debug-only invariant check: catches workspace/output bookkeeping getting
 * corrupted (double-active workspaces, views enabled on the wrong workspace,
 * stale membership lists) so a churn test can pinpoint the faulty transition.
 */
void workspace_debug_check(Server *server) {
    if (!server) return;

    Output *a;
    wl_list_for_each(a, &server->outputs, link) {
        Workspace *aws = a->active_workspace;
        if (!aws) {
            fprintf(stderr, "VIOLATION output %s has no active workspace\n", a->wlr_output->name);
            continue;
        }
        if (aws->output != a) {
            fprintf(stderr, "VIOLATION output %s active=%d but ws->output is %s\n",
                a->wlr_output->name, aws->id,
                aws->output && aws->output->wlr_output ? aws->output->wlr_output->name : "none");
        }
        Output *b;
        wl_list_for_each(b, &server->outputs, link) {
            if (a == b) continue;
            if (b->active_workspace == aws) {
                fprintf(stderr, "VIOLATION workspace %d active on %s and %s\n",
                    aws->id, a->wlr_output->name, b->wlr_output->name);
            }
        }
    }

    View *v;
    wl_list_for_each(v, &server->views, link) {
        if (!v->mapped || !v->root_tree) continue;
        Workspace *ws = v->workspace;
        bool active = false;
        Output *o;
        wl_list_for_each(o, &server->outputs, link) {
            if (ws && o->active_workspace == ws) active = true;
        }
        bool enabled = v->root_tree->node.enabled;
        if (active && !enabled && !v->sticky) {
            fprintf(stderr, "VIOLATION view %p (%s) hidden but ws=%d is active\n",
                (void *)v, view_app_id(v), ws ? ws->id : -1);
        }
        if (!active && enabled && !v->sticky) {
            fprintf(stderr, "VIOLATION view %p (%s) visible but ws=%d is not active\n",
                (void *)v, view_app_id(v), ws ? ws->id : -1);
        }
        if (ws) {
            int list_ws = workspace_containing_view(server, v);
            if (list_ws != -1 && list_ws != ws->id) {
                fprintf(stderr, "VIOLATION view %p (%s) ws=%d but listed in %d\n",
                    (void *)v, view_app_id(v), ws->id, list_ws);
            }
            if (v->output && ws->output && v->output != ws->output) {
                fprintf(stderr, "VIOLATION view %p (%s) output %s but ws=%d on %s\n",
                    (void *)v, view_app_id(v), v->output->wlr_output->name, ws->id,
                    ws->output->wlr_output->name);
            }
        }
    }
}
#endif

int workspace_containing_view(Server *server, View *view) {
    if (!server || !view) return -1;
    Workspace *ws;
    wl_list_for_each(ws, &server->workspaces, link) {
        WorkspaceView *wv;
        wl_list_for_each(wv, &ws->views, link) {
            if (wv->view == view) return ws->id;
        }
    }
    return -1;
}

View *workspace_focused_view(Workspace *ws) {
	if (!ws) return NULL;
	return dwindle_focused_view(&ws->layout);
}

View *workspace_first_view(Workspace *ws) {
	if (!ws) return NULL;
	return dwindle_first_view(&ws->layout);
}

View *workspace_get_focused(Workspace *ws) {
    return workspace_focused_view(ws);
}
Workspace *workspace_find(Server *server, int id) {
    if (!server) return NULL;
    Workspace *ws;
    wl_list_for_each(ws, &server->workspaces, link) {
        if (ws->id == id) {
            return ws;
        }
    }
    return NULL;
}
Workspace *workspace_first_free(Server *server) {
    if (!server) return NULL;

    /*
     * Pick the free workspace with the lowest id, rather than the first
     * one in list order, so newly connected outputs are assigned to the
     * first workspaces deterministically (monitor 1 -> workspace 1).
     */
    Workspace *best = NULL;
    Workspace *ws;
    wl_list_for_each(ws, &server->workspaces, link) {
        if (ws->output) {
            continue;
        }
        if (!best || ws->id < best->id) {
            best = ws;
        }
    }
    return best;
}

bool workspace_empty(Server *server, Workspace *ws) {
	if (!ws) return true;
	if (!server) return wl_list_empty(&ws->views);

	View *view;
	wl_list_for_each(view, &server->views, link) {
		/*
		 * Count unmapped views too: a window that is momentarily hidden
		 * (Electron apps unmap/remap, a workspace may be hidden) still
		 * belongs here and must not make the workspace look reusable.
		 */
		if (view->workspace == ws && !view->sticky) {
			return false;
		}
	}

	return true;
}

void workspace_hide(Workspace *ws) {
	if (!ws) return;

	if (!ws->output) {
		if (wl_list_empty(&ws->views)) {
			ws->last_output = NULL;
		}
		return;
	}

	Output *out = ws->output;
	Server *server = out->server;

	View *view;
	wl_list_for_each(view, &server->views, link) {
		if (view->workspace == ws && view->output == out && view->mapped && !view->sticky) {
			if (view->root_tree) {
				wlr_scene_node_set_enabled(&view->root_tree->node, false);
			}
			view->output = NULL;
		}
	}

	if (workspace_empty(server, ws)) {
		ws->last_output = NULL;
	}

	ws->output = NULL;
}

void workspace_show(Workspace *ws, Output *out) {
	if (!ws || !out) return;
	ws->output = out;
	ws->last_output = out;
	Server *server = out->server;
	View *view;
	wl_list_for_each(view, &server->views, link) {
		if (view->workspace == ws && view->mapped && !view->sticky) {
			view->output = out;
			if (view->root_tree) {
				wlr_scene_node_set_enabled(&view->root_tree->node, true);
			}
			if (view->fullscreen) {
				view_set_geometry(view, 0, 0, out->width, out->height);
			} else if (view->floating) {
				int rel_x = view->x - out->x;
				int rel_y = view->y - out->y;
				if (rel_x < 0 || rel_y < 0 || rel_x >= out->width || rel_y >= out->height) {
					int width = view->width > 0 ? view->width : 800;
					int height = view->height > 0 ? view->height : 600;
					int x = (out->width - width) / 2;
					int y = (out->height - height) / 2;
					if (x < 0) x = 0;
					if (y < 0) y = 0;
					view_set_geometry(view, x, y, width, height);
				} else {
					view_set_geometry(view, rel_x, rel_y, view->width, view->height);
				}
			}
		}
	}
}

void server_switch_workspace(Server *server, Output *output, int id) {
	if (!server || server->shutting_down || !output) return;

	Workspace *target = NULL;
	Workspace *current = output->active_workspace;
	Workspace *ws;
	wl_list_for_each(ws, &server->workspaces, link) {
		if (ws->id == id) {
			target = ws;
			break;
		}
	}

	if (!target || target == current) return;

	fprintf(stderr, "wyowm: workspace %d -> %d on %s\n",
		current ? current->id : -1, target->id,
		output->wlr_output && output->wlr_output->name[0] ? output->wlr_output->name : "?");

	View *source_fs = output_fullscreen_view(output);
	if (source_fs && server->active_constraint) {
		wlr_pointer_constraint_v1_send_deactivated(server->active_constraint);
		server->active_constraint = NULL;
		server->cursor_hidden = false;
		server->client_cursor_hidden = false;
		server->client_cursor_hidden_time = 0;
		if (server->xcursor_manager) {
			wlr_cursor_set_xcursor(server->cursor, server->xcursor_manager, "left_ptr");
		}
	}

	if (workspace_empty(server, target) && target->output && target->output != output) {
		Output *old_out = target->output;
		bool was_active = (old_out->active_workspace == target);

		workspace_hide(target);
		target->last_output = NULL;

		if (was_active) {
			Workspace *replacement = NULL;
			Workspace *w;

			wl_list_for_each(w, &server->workspaces, link) {
				if (w != target && !w->output && workspace_empty(server, w)) {
					replacement = w;
					break;
				}
			}

			if (!replacement) {
				/*
				 * Never pull a workspace that still has windows onto
				 * this output as a fallback: that teleports its views
				 * to another monitor. Leave the output empty until the
				 * next explicit switch instead.
				 */
				fprintf(stderr, "wyowm: output %s left without a workspace\n",
					old_out->wlr_output && old_out->wlr_output->name[0] ? old_out->wlr_output->name : "?");
			}

			old_out->active_workspace = replacement;

			if (replacement) {
				workspace_show(replacement, old_out);
			}
		}
	}

	Output *dest = output;

	if (target->output) {
		dest = target->output;
	} else if (target->last_output && !workspace_empty(server, target)) {
		dest = target->last_output;
	}

	if (dest != output) {
		Workspace *current_dest = dest->active_workspace;

		if (current_dest && current_dest != target) {
			workspace_hide(current_dest);
		}

		target->output = dest;
		dest->active_workspace = target;
		workspace_show(target, dest);

		server->active_output = dest;
		server_arrange(server);

		View *next = workspace_focused_view(target);
		if (!next) {
			next = workspace_first_view(target);
		}

		server_focus_view(server, next);

		if (server->cursor) {
			wlr_cursor_warp(
				server->cursor,
				NULL,
				dest->x + dest->width / 2.0,
				dest->y + dest->height / 2.0
			);

			dest->render_pending = true;

			if (dest->wlr_output) {
				wlr_output_schedule_frame(dest->wlr_output);
			}
		}

		input_refocus_pointer(server);
		ext_workspace_sync(server);
		return;
	}

	if (current) {
		workspace_hide(current);
	}

	target->output = output;
	output->active_workspace = target;
	workspace_show(target, output);

	server_arrange(server);

	View *next = workspace_focused_view(target);
	if (!next) {
		next = workspace_first_view(target);
	}

	server_focus_view(server, next);
	input_refocus_pointer(server);
	ext_workspace_sync(server);
}
