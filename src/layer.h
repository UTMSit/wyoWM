#ifndef LAYER_H
#define LAYER_H

#include <stdbool.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_scene.h>

struct Server;
struct wlr_layer_surface_v1;
struct wlr_scene_layer_surface_v1;

typedef struct LayerSurface {
struct Server *server;
struct wlr_layer_surface_v1 *layer_surface;
struct wlr_scene_layer_surface_v1 *scene;
struct wl_listener map;
struct wl_listener unmap;
struct wl_listener destroy;
struct wl_listener commit;
struct wl_listener new_popup;
struct wl_listener surface_destroy;
struct wl_list link;
bool mapped;
bool initial_configure_sent;

/* Last configure sent while mapped, to avoid duplicate configures. */
bool configured_once;
int last_full_x, last_full_y, last_full_w, last_full_h;
int last_usable_x, last_usable_y, last_usable_w, last_usable_h;
uint32_t last_desired_width, last_desired_height;
uint32_t last_anchor;
int32_t last_exclusive_zone;
int32_t last_margin_top, last_margin_right, last_margin_bottom, last_margin_left;
uint32_t last_layer;
} LayerSurface;

void layer_shell_init(struct Server *server);
void layer_shell_destroy(struct Server *server);
bool layer_shell_arrange(struct Server *server);

#endif
