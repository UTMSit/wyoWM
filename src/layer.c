#include "layer.h"
#include "wlr-layer-shell-unstable-v1-protocol.h"
#include "server.h"
#include "output.h"
#include "listener.h"
#include <assert.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include "render.h"
#include <wlr/util/box.h>

static void handle_layer_surface_destroy(struct wl_listener *listener, void *data);

static void handle_layer_map(struct wl_listener *listener, void *data) {
	LayerSurface *layer = wl_container_of(listener, layer, map);
	(void)data;
	layer->mapped = true;
	if (layer->scene) {
		wyo_scene_node_set_enabled(&layer->scene->tree->node, true);
	}
	if (layer->server && !layer->server->shutting_down && layer->layer_surface && layer->layer_surface->current.keyboard_interactive) {
		server_focus_surface(layer->server, layer->layer_surface->surface);
	}
	server_arrange(layer->server);
}

static void handle_layer_unmap(struct wl_listener *listener, void *data) {
LayerSurface *layer = wl_container_of(listener, layer, unmap);
(void)data;
layer->mapped = false;
layer->configured_once = false;
if (layer->scene) {
wyo_scene_node_set_enabled(&layer->scene->tree->node, false);
}
if (layer->server && layer->layer_surface &&
    layer->server->focused_surface == layer->layer_surface->surface) {
server_focus_surface(layer->server, NULL);
}
server_arrange(layer->server);
}

static void handle_layer_commit(struct wl_listener *listener, void *data) {
    LayerSurface *layer = wl_container_of(listener, layer, commit);
    (void)data;

    if (!layer->server || layer->server->shutting_down) return;

    /*
     * Only re-arrange when the commit changed something that affects layer
     * layout. Redraws (animations, hover states, popup contents) must not
     * trigger a configure storm: every configure makes the client re-layout
     * its popups, which makes them jump around.
     */
    const uint32_t arrange_mask =
        WYO_LAYER_SURFACE_V1_STATE_DESIRED_SIZE |
        WYO_LAYER_SURFACE_V1_STATE_ANCHOR |
        WYO_LAYER_SURFACE_V1_STATE_EXCLUSIVE_ZONE |
        WYO_LAYER_SURFACE_V1_STATE_MARGIN |
        WYO_LAYER_SURFACE_V1_STATE_LAYER;
    if ((layer->layer_surface->current.committed & arrange_mask) == 0) return;

    if (layer_shell_arrange(layer->server)) {
        server_arrange(layer->server);
    }
}

static void handle_layer_destroy(struct wl_listener *listener, void *data) {
LayerSurface *layer = wl_container_of(listener, layer, destroy);
(void)data;
if (layer->server && layer->layer_surface &&
    layer->server->focused_surface == layer->layer_surface->surface) {
server_focus_surface(layer->server, NULL);
}
listener_remove(&layer->surface_destroy);
listener_remove(&layer->map);
listener_remove(&layer->unmap);
listener_remove(&layer->destroy);
listener_remove(&layer->commit);
listener_remove(&layer->new_popup);
if (layer->layer_surface) {
layer->layer_surface->data = NULL;
layer->layer_surface = NULL;
}
if (!wl_list_empty(&layer->link)) {
    wl_list_remove(&layer->link);
    wl_list_init(&layer->link);
}
free(layer);
}

static void handle_new_popup(struct wl_listener *listener, void *data) {
LayerSurface *layer = wl_container_of(listener, layer, new_popup);
struct wyo_xdg_popup *popup = data;
if (!popup || !popup->base || popup->base->data) return;
struct wyo_scene_tree *parent = layer->scene ? layer->scene->tree : layer->server->scene_tree;
struct wyo_scene_tree *popup_tree = wyo_scene_xdg_surface_create(parent, popup->base);
if (popup_tree) {
popup->base->data = popup_tree;
}
}

static void handle_new_layer_surface(struct wl_listener *listener, void *data) {
    Server *server = wl_container_of(listener, server, new_layer_surface);
    struct WyoLayerSurface *layer_surface = data;

    LayerSurface *layer = calloc(1, sizeof(LayerSurface));
    if (!layer) return;

    layer->server = server;
    layer->layer_surface = layer_surface;
    layer->mapped = false;

    if (!layer_surface->output && server->active_output) {
        layer_surface->output = server->active_output->wyo_output;
    }

    struct wyo_scene_tree *parent = server->layer_tree ? server->layer_tree : server->scene_tree;

    layer->scene = wyo_scene_layer_surface_v1_create(parent, layer_surface);
    if (!layer->scene) {
        free(layer);
        return;
    }

    wyo_scene_node_set_enabled(&layer->scene->tree->node, false);

    layer_surface->data = layer;

    wl_list_init(&layer->link);
    wl_list_init(&layer->map.link);
    wl_list_init(&layer->unmap.link);
    wl_list_init(&layer->destroy.link);
    wl_list_init(&layer->commit.link);
    wl_list_init(&layer->new_popup.link);
    wl_list_init(&layer->surface_destroy.link);
    layer->surface_destroy.notify = handle_layer_surface_destroy;
    wl_signal_add(&layer_surface->surface->events.destroy, &layer->surface_destroy);

    layer->map.notify = handle_layer_map;
    wl_signal_add(&layer_surface->surface->events.map, &layer->map);

    layer->unmap.notify = handle_layer_unmap;
    wl_signal_add(&layer_surface->surface->events.unmap, &layer->unmap);

    layer->destroy.notify = handle_layer_destroy;
    wl_signal_add(&layer_surface->events.destroy, &layer->destroy);

    layer->commit.notify = handle_layer_commit;
    wl_signal_add(&layer_surface->surface->events.commit, &layer->commit);

    layer->new_popup.notify = handle_new_popup;
    wl_signal_add(&layer_surface->events.new_popup, &layer->new_popup);

    wl_list_insert(&server->layer_surfaces, &layer->link);
    server_arrange(server);
}

void layer_shell_init(Server *server) {
    wl_list_init(&server->layer_surfaces);

    server->layer_shell = wyo_layer_shell_create(server->display, 5);
    if (!server->layer_shell) return;

    server->new_layer_surface.notify = handle_new_layer_surface;
    wl_signal_add(&server->layer_shell->events.new_surface, &server->new_layer_surface);
}

void layer_shell_destroy(Server *server) {
    listener_remove(&server->new_layer_surface);

    LayerSurface *layer;
    LayerSurface *tmp;

    wl_list_for_each_safe(layer, tmp, &server->layer_surfaces, link) {
        listener_remove(&layer->surface_destroy);
        listener_remove(&layer->map);
        listener_remove(&layer->unmap);
        listener_remove(&layer->destroy);
        listener_remove(&layer->commit);
        listener_remove(&layer->new_popup);

        if (layer->layer_surface) {
            layer->layer_surface->data = NULL;
            layer->layer_surface = NULL;
        }

        if (!wl_list_empty(&layer->link)) {
            wl_list_remove(&layer->link);
            wl_list_init(&layer->link);
        }
        free(layer);
    }

    wl_list_init(&server->layer_surfaces);
}

bool layer_shell_arrange(Server *server) {
    if (!server) return false;

    bool changed = false;
    Output *output;

    wl_list_for_each(output, &server->outputs, link) {
        int old_usable_x = output->usable_x;
        int old_usable_y = output->usable_y;
        int old_usable_width = output->usable_width;
        int old_usable_height = output->usable_height;

        struct wlr_box full_area = {
            .x = output->x,
            .y = output->y,
            .width = output->width,
            .height = output->height
        };

        struct wlr_box usable_area = full_area;

        for (uint32_t layer = 0; layer <= 3; layer++) {
            LayerSurface *ls;

            /*
             * Iterate in reverse: layer surfaces are stored newest-first, so
             * going backwards raises older surfaces first and the newest one
             * last, leaving it on top (e.g. a bar submenu above the bar).
             */
            wl_list_for_each_reverse(ls, &server->layer_surfaces, link) {
                if (!ls->scene || !ls->layer_surface) continue;
                if (ls->layer_surface->current.layer != layer) continue;

                struct wyo_output *surface_output = ls->layer_surface->output;

                if (!surface_output) {
                    Output *chosen = server->active_output ? server->active_output : output;
                    if (chosen != output) continue;

                    ls->layer_surface->output = chosen->wyo_output;
                    surface_output = chosen->wyo_output;
                }

                if (surface_output != output->wyo_output) continue;
                if (!ls->layer_surface->initialized) continue;

                if (ls->mapped) {
                    struct WyoLayerSurfaceState *state = &ls->layer_surface->current;

                    /*
                     * Non-exclusive surfaces don't shrink usable_area, so an
                     * identical configure is pure churn. Exclusive surfaces
                     * must still run through the helper to keep usable_area
                     * consistent for the surfaces stacked below them.
                     */
                    bool unchanged = state->exclusive_zone <= 0 &&
                        ls->configured_once &&
                        ls->last_full_x == full_area.x &&
                        ls->last_full_y == full_area.y &&
                        ls->last_full_w == full_area.width &&
                        ls->last_full_h == full_area.height &&
                        ls->last_usable_x == usable_area.x &&
                        ls->last_usable_y == usable_area.y &&
                        ls->last_usable_w == usable_area.width &&
                        ls->last_usable_h == usable_area.height &&
                        ls->last_desired_width == state->desired_width &&
                        ls->last_desired_height == state->desired_height &&
                        ls->last_anchor == state->anchor &&
                        ls->last_exclusive_zone == state->exclusive_zone &&
                        ls->last_margin_top == state->margin.top &&
                        ls->last_margin_right == state->margin.right &&
                        ls->last_margin_bottom == state->margin.bottom &&
                        ls->last_margin_left == state->margin.left &&
                        ls->last_layer == state->layer;

                    if (!unchanged) {
                        wyo_scene_layer_surface_v1_configure(ls->scene, &full_area, &usable_area);

                        ls->configured_once = true;
                        ls->last_full_x = full_area.x;
                        ls->last_full_y = full_area.y;
                        ls->last_full_w = full_area.width;
                        ls->last_full_h = full_area.height;
                        ls->last_usable_x = usable_area.x;
                        ls->last_usable_y = usable_area.y;
                        ls->last_usable_w = usable_area.width;
                        ls->last_usable_h = usable_area.height;
                        ls->last_desired_width = state->desired_width;
                        ls->last_desired_height = state->desired_height;
                        ls->last_anchor = state->anchor;
                        ls->last_exclusive_zone = state->exclusive_zone;
                        ls->last_margin_top = state->margin.top;
                        ls->last_margin_right = state->margin.right;
                        ls->last_margin_bottom = state->margin.bottom;
                        ls->last_margin_left = state->margin.left;
                        ls->last_layer = state->layer;
                    }
                    wyo_scene_node_raise_to_top(&ls->scene->tree->node);
                } else {
                    struct wlr_box dummy = usable_area;
                    wyo_scene_layer_surface_v1_configure(ls->scene, &full_area, &dummy);
                }
            }
        }

        if (usable_area.width < 0) usable_area.width = 0;
        if (usable_area.height < 0) usable_area.height = 0;

        output->usable_x = usable_area.x - output->x;
        output->usable_y = usable_area.y - output->y;
        output->usable_width = usable_area.width;
        output->usable_height = usable_area.height;

        if (output->usable_x != old_usable_x ||
            output->usable_y != old_usable_y ||
            output->usable_width != old_usable_width ||
            output->usable_height != old_usable_height) {
            changed = true;
        }
    }

    return changed;
}

static void handle_layer_surface_destroy(struct wl_listener *listener, void *data) {
    LayerSurface *layer = wl_container_of(listener, layer, surface_destroy);
    (void)data;
    listener_remove(&layer->commit);
    listener_remove(&layer->map);
    listener_remove(&layer->unmap);
    listener_remove(&layer->surface_destroy);
}

#define LAYER_SHELL_VERSION 5

static void ls_resource_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	(void)client;
	wl_resource_destroy(resource);
}

static const struct zwlr_layer_shell_v1_interface ls_shell_impl;
static const struct zwlr_layer_surface_v1_interface ls_surface_impl;

/*
 * wlr-layer-shell-unstable-v1 implementation.
 *
 * Ported in-tree from wlroots 0.20.2 (MIT licensed).
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

static void ls_configure_destroy(
		struct WyoLayerSurfaceConfigure *configure) {
	if (configure == NULL) {
		return;
	}
	wl_list_remove(&configure->link);
	free(configure);
}

static void ls_reset(struct WyoLayerSurface *surface) {
	surface->configured = false;
	surface->initialized = false;
	surface->was_mapped = false;

	struct wyo_xdg_popup *popup, *popup_tmp;
	wl_list_for_each_safe(popup, popup_tmp, &surface->popups, link) {
		wyo_xdg_popup_destroy(popup);
	}

	struct WyoLayerSurfaceConfigure *configure, *tmp;
	wl_list_for_each_safe(configure, tmp, &surface->configure_list, link) {
		ls_configure_destroy(configure);
	}
}

static void ls_destroy(struct WyoLayerSurface *surface) {
	wyo_surface_unmap(surface->surface);
	ls_reset(surface);

	wl_signal_emit_mutable(&surface->events.destroy, surface);

	assert(wl_list_empty(&surface->events.destroy.listener_list));
	assert(wl_list_empty(&surface->events.new_popup.listener_list));

	wyo_surface_synced_finish(&surface->synced);
	wl_resource_set_user_data(surface->resource, NULL);
	free(surface->namespace);
	free(surface);
}

static struct WyoLayerShell *ls_shell_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &zwlr_layer_shell_v1_interface,
		&ls_shell_impl));
	return wl_resource_get_user_data(resource);
}

struct WyoLayerSurface *wyo_layer_surface_from_resource(
		struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &zwlr_layer_surface_v1_interface,
		&ls_surface_impl));
	return wl_resource_get_user_data(resource);
}

static const struct wyo_surface_role ls_surface_role;

struct WyoLayerSurface *wyo_layer_surface_try_from_surface(
		struct wyo_surface *surface) {
	if (surface->role != &ls_surface_role || surface->role_resource == NULL) {
		return NULL;
	}
	return wyo_layer_surface_from_resource(surface->role_resource);
}

static void ls_handle_ack_configure(struct wl_client *client,
		struct wl_resource *resource, uint32_t serial) {
	struct WyoLayerSurface *surface =
		wyo_layer_surface_from_resource(resource);

	if (!surface) {
		return;
	}

	// First find the ack'ed configure
	bool found = false;
	struct WyoLayerSurfaceConfigure *configure, *tmp;
	wl_list_for_each(configure, &surface->configure_list, link) {
		if (configure->serial == serial) {
			found = true;
			break;
		}
	}
	if (!found) {
		/* Clients that ack late (e.g. from a render loop) may ack a
		 * serial that a newer ack already superseded and pruned.
		 * Ignore those instead of disconnecting the client; the
		 * pending state already reflects the newer configure.
		 * Serials are display-global and monotonic (wrap is
		 * practically unreachable within a session). */
		if (serial <= surface->pending.configure_serial ||
				serial <= surface->last_configure_serial) {
			return;
		}
		wl_resource_post_error(resource,
			ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
			"wrong configure serial: %" PRIu32, serial);
		return;
	}
	// Then remove old configures from the list
	wl_list_for_each_safe(configure, tmp, &surface->configure_list, link) {
		if (configure->serial == serial) {
			break;
		}
		ls_configure_destroy(configure);
	}

	surface->pending.configure_serial = configure->serial;
	surface->pending.actual_width = configure->width;
	surface->pending.actual_height = configure->height;

	surface->configured = true;

	ls_configure_destroy(configure);
}

static void ls_handle_set_size(struct wl_client *client,
		struct wl_resource *resource, uint32_t width, uint32_t height) {
	struct WyoLayerSurface *surface =
		wyo_layer_surface_from_resource(resource);

	if (!surface) {
		return;
	}

	if (width > INT32_MAX || height > INT32_MAX) {
		wl_client_post_implementation_error(client,
			"zwlr_layer_surface_v1.set_size: width and height can't be greater than INT32_MAX");
		return;
	}

	if (surface->pending.desired_width == width
			&& surface->pending.desired_height == height) {
		return;
	}

	surface->pending.committed |= WYO_LAYER_SURFACE_V1_STATE_DESIRED_SIZE;
	surface->pending.desired_width = width;
	surface->pending.desired_height = height;
}

static void ls_handle_set_anchor(struct wl_client *client,
		struct wl_resource *resource, uint32_t anchor) {
	uint32_t version = wl_resource_get_version(resource);
	if (!zwlr_layer_surface_v1_anchor_is_valid(anchor, version)) {
		wl_resource_post_error(resource,
			ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_ANCHOR,
			"invalid anchor %" PRIu32, anchor);
	}
	struct WyoLayerSurface *surface =
		wyo_layer_surface_from_resource(resource);

	if (!surface) {
		return;
	}

	if (surface->pending.anchor == anchor) {
		return;
	}

	surface->pending.committed |= WYO_LAYER_SURFACE_V1_STATE_ANCHOR;
	surface->pending.anchor = anchor;
}

static void ls_handle_set_exclusive_zone(struct wl_client *client,
		struct wl_resource *resource, int32_t zone) {
	struct WyoLayerSurface *surface = wyo_layer_surface_from_resource(resource);

	if (!surface) {
		return;
	}

	if (surface->pending.exclusive_zone == zone) {
		return;
	}

	surface->pending.committed |= WYO_LAYER_SURFACE_V1_STATE_EXCLUSIVE_ZONE;
	surface->pending.exclusive_zone = zone;
}

static void ls_handle_set_margin(
		struct wl_client *client, struct wl_resource *resource,
		int32_t top, int32_t right, int32_t bottom, int32_t left) {
	struct WyoLayerSurface *surface =
		wyo_layer_surface_from_resource(resource);

	if (!surface) {
		return;
	}

	if (surface->pending.margin.top == top
			&& surface->pending.margin.right == right
			&& surface->pending.margin.bottom == bottom
			&& surface->pending.margin.left == left) {
		return;
	}

	surface->pending.committed |= WYO_LAYER_SURFACE_V1_STATE_MARGIN;
	surface->pending.margin.top = top;
	surface->pending.margin.right = right;
	surface->pending.margin.bottom = bottom;
	surface->pending.margin.left = left;
}

static void ls_handle_set_keyboard_interactivity(
		struct wl_client *client, struct wl_resource *resource,
		uint32_t interactive) {
	struct WyoLayerSurface *surface = wyo_layer_surface_from_resource(resource);

	if (!surface) {
		return;
	}

	surface->pending.committed |= WYO_LAYER_SURFACE_V1_STATE_KEYBOARD_INTERACTIVITY;
	uint32_t version = wl_resource_get_version(resource);
	if (version < ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND_SINCE_VERSION) {
		surface->pending.keyboard_interactive = !!interactive;
	} else {
		if (!zwlr_layer_surface_v1_keyboard_interactivity_is_valid(interactive, version)) {
			wl_resource_post_error(resource,
				ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_KEYBOARD_INTERACTIVITY,
				"wrong keyboard interactivity value: %" PRIu32, interactive);
		} else {
			surface->pending.keyboard_interactive = interactive;
		}
	}
}

static void ls_handle_get_popup(struct wl_client *client,
		struct wl_resource *layer_resource,
		struct wl_resource *popup_resource) {
	struct WyoLayerSurface *parent =
		wyo_layer_surface_from_resource(layer_resource);
	struct wyo_xdg_popup *popup =
		wyo_xdg_popup_from_resource(popup_resource);

	if (!parent) {
		return;
	}
	if (popup->parent != NULL) {
		wl_resource_post_error(layer_resource, -1, "xdg_popup already has a parent");
		return;
	}
	popup->parent = parent->surface;
	wl_list_insert(&parent->popups, &popup->link);
	wl_signal_emit_mutable(&parent->events.new_popup, popup);
}

static void ls_handle_set_layer(struct wl_client *client,
		struct wl_resource *surface_resource, uint32_t layer) {
	struct WyoLayerSurface *surface =
			wyo_layer_surface_from_resource(surface_resource);
	if (!surface) {
		return;
	}
	uint32_t version = wl_resource_get_version(surface->resource);
	if (!zwlr_layer_shell_v1_layer_is_valid(layer, version)) {
		// XXX: this sends a zwlr_layer_shell_v1 error to a zwlr_layer_surface_v1 object
		wl_resource_post_error(surface->resource,
				ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER,
				"Invalid layer %" PRIu32, layer);
		return;
	}

	if (surface->pending.layer == layer) {
		return;
	}

	surface->pending.committed |= WYO_LAYER_SURFACE_V1_STATE_LAYER;
	surface->pending.layer = layer;
}

static void ls_handle_set_exclusive_edge(struct wl_client *client,
		struct wl_resource *surface_resource, uint32_t edge) {
	struct WyoLayerSurface *surface =
		wyo_layer_surface_from_resource(surface_resource);
	if (!surface) {
		return;
	}
	uint32_t version = wl_resource_get_version(surface->resource);
	if (!zwlr_layer_surface_v1_anchor_is_valid(edge, version)) {
		wl_resource_post_error(surface->resource,
				ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_EXCLUSIVE_EDGE,
				"invalid exclusive edge %" PRIu32, edge);
		return;
	}

	surface->pending.committed |= WYO_LAYER_SURFACE_V1_STATE_EXCLUSIVE_EDGE;
	surface->pending.exclusive_edge = edge;
}

static const struct zwlr_layer_surface_v1_interface ls_surface_impl = {
	.destroy = ls_resource_handle_destroy,
	.ack_configure = ls_handle_ack_configure,
	.set_size = ls_handle_set_size,
	.set_anchor = ls_handle_set_anchor,
	.set_exclusive_zone = ls_handle_set_exclusive_zone,
	.set_margin = ls_handle_set_margin,
	.set_keyboard_interactivity = ls_handle_set_keyboard_interactivity,
	.get_popup = ls_handle_get_popup,
	.set_layer = ls_handle_set_layer,
	.set_exclusive_edge = ls_handle_set_exclusive_edge,
};

uint32_t wyo_layer_surface_configure(struct WyoLayerSurface *surface,
		uint32_t width, uint32_t height) {
	assert(surface->initialized);

	struct wl_display *display =
		wl_client_get_display(wl_resource_get_client(surface->resource));
	/* Don't spam identical configures: if the pending configure
	 * (unacked or already acked) already has this size, reuse it. */
	if (surface->configured &&
			surface->pending.actual_width == width &&
			surface->pending.actual_height == height) {
		return surface->pending.configure_serial;
	}
	struct WyoLayerSurfaceConfigure *last =
		wl_container_of(surface->configure_list.prev,
			last, link);
	if (!wl_list_empty(&surface->configure_list) &&
			last->width == width && last->height == height) {
		return last->serial;
	}

	struct WyoLayerSurfaceConfigure *configure = calloc(1, sizeof(*configure));
	if (configure == NULL) {
		wl_client_post_no_memory(wl_resource_get_client(surface->resource));
		return surface->pending.configure_serial;
	}
	wl_list_insert(surface->configure_list.prev, &configure->link);
	configure->width = width;
	configure->height = height;
	configure->serial = wl_display_next_serial(display);
	surface->last_configure_serial = configure->serial;
	zwlr_layer_surface_v1_send_configure(surface->resource,
			configure->serial, configure->width,
			configure->height);
	return configure->serial;
}

void wyo_layer_surface_destroy(struct WyoLayerSurface *surface) {
	if (surface == NULL) {
		return;
	}
	zwlr_layer_surface_v1_send_closed(surface->resource);
	ls_destroy(surface);
}

static void ls_role_client_commit(struct wyo_surface *wyo_surface) {
	struct WyoLayerSurface *surface =
		wyo_layer_surface_try_from_surface(wyo_surface);
	if (surface == NULL) {
		return;
	}

	if (wyo_surface_state_has_buffer(&wyo_surface->pending) && !surface->configured) {
		wyo_surface_reject_pending(wyo_surface, surface->resource,
			ZWLR_LAYER_SHELL_V1_ERROR_ALREADY_CONSTRUCTED,
			"layer_surface has never been configured");
		return;
	}

	uint32_t anchor = surface->pending.anchor;

	const uint32_t horiz = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
	if (surface->pending.desired_width == 0 && (anchor & horiz) != horiz) {
		wyo_surface_reject_pending(wyo_surface, surface->resource,
			ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SIZE,
			"width 0 requested without setting left and right anchors");
		return;
	}

	const uint32_t vert = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM;
	if (surface->pending.desired_height == 0 && (anchor & vert) != vert) {
		wyo_surface_reject_pending(wyo_surface, surface->resource,
			ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SIZE,
			"height 0 requested without setting top and bottom anchors");
		return;
	}

	if ((anchor & surface->pending.exclusive_edge) != surface->pending.exclusive_edge) {
		wyo_surface_reject_pending(wyo_surface, surface->resource,
			ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_EXCLUSIVE_EDGE,
			"exclusive edge is invalid given the surface anchors");
	}
}

static void ls_role_commit(struct wyo_surface *wyo_surface) {
	struct WyoLayerSurface *surface =
		wyo_layer_surface_try_from_surface(wyo_surface);
	if (surface == NULL) {
		return;
	}

	/*
	 * wyo_surface's unmap_commit is private in wlroots 0.20. A surface
	 * that was initialized and is no longer mapped has just been
	 * unmapped, which is exactly the case that needs a reset.
	 */
	// Only reset on a genuine unmap (the surface was mapped with a
	// buffer before). A no-buffer commit before the first buffer
	// commit - GLFW commits empty twice during window setup, once
	// after acking - must not reset: discarding the acked configure
	// made the first real buffer commit get rejected as "never
	// been configured".
	if (!surface->surface->mapped && surface->initialized &&
			surface->was_mapped) {
		ls_reset(surface);

		assert(!surface->initialized);
		surface->initial_commit = false;
	} else {
		surface->initial_commit = !surface->initialized;
		surface->initialized = true;
	}

	if (wyo_surface_has_buffer(wyo_surface)) {
		surface->was_mapped = true;
		wyo_surface_map(wyo_surface);
	}
}

static void ls_role_destroy(struct wyo_surface *wyo_surface) {
	struct WyoLayerSurface *surface =
		wyo_layer_surface_try_from_surface(wyo_surface);
	if (surface == NULL) {
		return;
	}

	ls_destroy(surface);
}

static const struct wyo_surface_role ls_surface_role = {
	.name = "zwlr_layer_surface_v1",
	.client_commit = ls_role_client_commit,
	.commit = ls_role_commit,
	.destroy = ls_role_destroy,
};

static void ls_synced_move_state(void *_dst, void *_src) {
	struct WyoLayerSurfaceState *dst = _dst, *src = _src;
	*dst = *src;
	src->committed = 0;
}

static const struct wyo_surface_synced_impl ls_synced_impl = {
	.state_size = sizeof(struct WyoLayerSurfaceState),
	.move_state = ls_synced_move_state,
};

static void ls_handle_get_layer_surface(struct wl_client *wl_client,
		struct wl_resource *client_resource, uint32_t id,
		struct wl_resource *surface_resource,
		struct wl_resource *output_resource,
		uint32_t layer, const char *namespace) {
	struct WyoLayerShell *shell =
		ls_shell_from_resource(client_resource);
	struct wyo_surface *wyo_surface =
		wyo_surface_from_resource(surface_resource);

	uint32_t version = wl_resource_get_version(client_resource);
	if (!zwlr_layer_shell_v1_layer_is_valid(layer, version)) {
		wl_resource_post_error(client_resource,
			ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER,
			"Invalid layer %" PRIu32, layer);
		return;
	}

	struct WyoLayerSurface *surface = calloc(1, sizeof(*surface));
	if (surface == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}

	if (!wyo_surface_set_role(wyo_surface, &ls_surface_role,
			client_resource, ZWLR_LAYER_SHELL_V1_ERROR_ROLE)) {
		free(surface);
		return;
	}

	surface->shell = shell;
	surface->surface = wyo_surface;
	if (output_resource) {
		surface->output = wyo_output_from_resource(output_resource);
	}
	surface->namespace = strdup(namespace);
	if (surface->namespace == NULL) {
		goto error_surface;
	}

	if (!wyo_surface_synced_init(&surface->synced, wyo_surface,
			&ls_synced_impl, &surface->pending, &surface->current)) {
		goto error_namespace;
	}

	surface->current.layer = surface->pending.layer = layer;

	struct wyo_surface_state *cached;
	wl_list_for_each(cached, &wyo_surface->cached, cached_state_link) {
		struct WyoLayerSurfaceState *state =
			wyo_surface_synced_get_state(&surface->synced, cached);
		state->layer = layer;
	}

	surface->resource = wl_resource_create(wl_client, &zwlr_layer_surface_v1_interface,
		wl_resource_get_version(client_resource), id);
	if (surface->resource == NULL) {
		goto error_synced;
	}

	wl_list_init(&surface->configure_list);
	wl_list_init(&surface->popups);

	wl_signal_init(&surface->events.destroy);
	wl_signal_init(&surface->events.new_popup);

	fprintf(stderr, "new layer_surface %p (res %p)",
			surface, surface->resource);
	wl_resource_set_implementation(surface->resource,
		&ls_surface_impl, surface, NULL);

	wyo_surface_set_role_object(wyo_surface, surface->resource);

	wl_signal_emit_mutable(&surface->shell->events.new_surface, surface);

	return;

error_synced:
	wyo_surface_synced_finish(&surface->synced);
error_namespace:
	free(surface->namespace);
error_surface:
	free(surface);
	wl_client_post_no_memory(wl_client);
}

static const struct zwlr_layer_shell_v1_interface ls_shell_impl = {
	.get_layer_surface = ls_handle_get_layer_surface,
	.destroy = ls_resource_handle_destroy,
};

static void ls_bind(struct wl_client *wl_client, void *data,
		uint32_t version, uint32_t id) {
	struct WyoLayerShell *layer_shell = data;

	struct wl_resource *resource = wl_resource_create(
			wl_client, &zwlr_layer_shell_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(wl_client);
		return;
	}
	wl_resource_set_implementation(resource,
			&ls_shell_impl, layer_shell, NULL);
}

static void ls_handle_display_destroy(struct wl_listener *listener, void *data) {
	struct WyoLayerShell *layer_shell =
		wl_container_of(listener, layer_shell, display_destroy);
	wl_signal_emit_mutable(&layer_shell->events.destroy, layer_shell);

	assert(wl_list_empty(&layer_shell->events.new_surface.listener_list));
	assert(wl_list_empty(&layer_shell->events.destroy.listener_list));

	wl_list_remove(&layer_shell->display_destroy.link);
	wl_global_destroy(layer_shell->global);
	free(layer_shell);
}

struct WyoLayerShell *wyo_layer_shell_create(struct wl_display *display,
		uint32_t version) {
	assert(version <= LAYER_SHELL_VERSION);

	struct WyoLayerShell *layer_shell = calloc(1, sizeof(*layer_shell));
	if (!layer_shell) {
		return NULL;
	}

	struct wl_global *global = wl_global_create(display,
		&zwlr_layer_shell_v1_interface, version, layer_shell, ls_bind);
	if (!global) {
		free(layer_shell);
		return NULL;
	}
	layer_shell->global = global;

	wl_signal_init(&layer_shell->events.new_surface);
	wl_signal_init(&layer_shell->events.destroy);

	layer_shell->display_destroy.notify = ls_handle_display_destroy;
	wl_display_add_destroy_listener(display, &layer_shell->display_destroy);

	return layer_shell;
}

struct ls_iterator_data {
	wyo_surface_iterator_func_t user_iterator;
	void *user_data;
	int x, y;
};

static void ls_iterator(struct wyo_surface *surface,
		int sx, int sy, void *data) {
	struct ls_iterator_data *iter_data = data;
	iter_data->user_iterator(surface, iter_data->x + sx, iter_data->y + sy,
		iter_data->user_data);
}

void wyo_layer_surface_for_each_surface(struct WyoLayerSurface *surface,
		wyo_surface_iterator_func_t iterator, void *user_data) {
	wyo_surface_for_each_surface(surface->surface, iterator, user_data);
	wyo_layer_surface_for_each_popup_surface(surface, iterator, user_data);
}

void wyo_layer_surface_for_each_popup_surface(struct WyoLayerSurface *surface,
		wyo_surface_iterator_func_t iterator, void *user_data) {
	struct wyo_xdg_popup *popup;
	wl_list_for_each(popup, &surface->popups, link) {
		if (!popup->base->surface->mapped) {
			continue;
		}

		double popup_sx, popup_sy;
		popup_sx = popup->current.geometry.x - popup->base->geometry.x;
		popup_sy = popup->current.geometry.y - popup->base->geometry.y;

		struct ls_iterator_data data = {
			.user_iterator = iterator,
			.user_data = user_data,
			.x = popup_sx, .y = popup_sy,
		};

		wyo_xdg_surface_for_each_surface(popup->base,
			ls_iterator, &data);
	}
}

struct wyo_surface *wyo_layer_surface_surface_at(
		struct WyoLayerSurface *surface, double sx, double sy,
		double *sub_x, double *sub_y) {
	struct wyo_surface *sub = wyo_layer_surface_popup_surface_at(surface,
			sx, sy, sub_x, sub_y);
	if (sub != NULL) {
		return sub;
	}
	return wyo_surface_surface_at(surface->surface, sx, sy, sub_x, sub_y);
}

struct wyo_surface *wyo_layer_surface_popup_surface_at(
		struct WyoLayerSurface *surface, double sx, double sy,
		double *sub_x, double *sub_y) {
	struct wyo_xdg_popup *popup;
	wl_list_for_each(popup, &surface->popups, link) {
		if (!popup->base->surface->mapped) {
			continue;
		}

		double popup_sx, popup_sy;
		popup_sx = popup->current.geometry.x - popup->base->geometry.x;
		popup_sy = popup->current.geometry.y - popup->base->geometry.y;

		struct wyo_surface *sub = wyo_xdg_surface_surface_at(
			popup->base, sx - popup_sx, sy - popup_sy, sub_x, sub_y);
		if (sub != NULL) {
			return sub;
		}
	}

	return NULL;
}

enum wlr_edges wyo_layer_surface_get_exclusive_edge(struct WyoLayerSurface *surface) {
	if (surface->current.exclusive_zone <= 0) {
		return WLR_EDGE_NONE;
	}
	uint32_t anchor = surface->current.anchor;
	if (surface->current.exclusive_edge != 0) {
		anchor = surface->current.exclusive_edge;
	}
	switch (anchor) {
	case ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP:
	case ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT |
			ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP:
		return WLR_EDGE_TOP;
	case ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM:
	case ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT |
			ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM:
		return WLR_EDGE_BOTTOM;
	case ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT:
	case ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
			ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT:
		return WLR_EDGE_LEFT;
	case ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT:
	case ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
			ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT:
		return WLR_EDGE_RIGHT;
	default:
		return WLR_EDGE_NONE;
	}
}

#pragma GCC diagnostic pop
