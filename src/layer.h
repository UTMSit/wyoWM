#ifndef LAYER_H
#define LAYER_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/util/edges.h>
#include "render.h"
#include "input.h"
#include "view.h"
#include "wlr-layer-shell-unstable-v1-protocol.h"

struct Server;
struct wyo_scene_layer_surface_v1;

struct WyoLayerShell {
    struct wl_global *global;

    struct {
        struct wl_signal new_surface;
        struct wl_signal destroy;
    } events;

    void *data;

    struct wl_listener display_destroy;
};

enum WyoLayerSurfaceStateField {
    WYO_LAYER_SURFACE_V1_STATE_DESIRED_SIZE = 1 << 0,
    WYO_LAYER_SURFACE_V1_STATE_ANCHOR = 1 << 1,
    WYO_LAYER_SURFACE_V1_STATE_EXCLUSIVE_ZONE = 1 << 2,
    WYO_LAYER_SURFACE_V1_STATE_MARGIN = 1 << 3,
    WYO_LAYER_SURFACE_V1_STATE_KEYBOARD_INTERACTIVITY = 1 << 4,
    WYO_LAYER_SURFACE_V1_STATE_LAYER = 1 << 5,
    WYO_LAYER_SURFACE_V1_STATE_EXCLUSIVE_EDGE = 1 << 6,
};

struct WyoLayerSurfaceState {
    uint32_t committed;

    uint32_t anchor;
    int32_t exclusive_zone;
    struct {
        int32_t top, right, bottom, left;
    } margin;
    enum zwlr_layer_surface_v1_keyboard_interactivity keyboard_interactive;
    uint32_t desired_width, desired_height;
    enum zwlr_layer_shell_v1_layer layer;
    uint32_t exclusive_edge;

    uint32_t configure_serial;
    uint32_t actual_width, actual_height;
};

struct WyoLayerSurfaceConfigure {
    struct wl_list link;
    uint32_t serial;

    uint32_t width, height;
};

struct WyoLayerSurface {
    struct wyo_surface *surface;
    struct wyo_output *output;
    struct wl_resource *resource;
    struct WyoLayerShell *shell;
    struct wl_list popups;

    char *namespace;

    bool configured;
    struct wl_list configure_list;
    uint32_t last_configure_serial;

    struct WyoLayerSurfaceState current, pending;

    bool initialized;
    bool initial_commit;
    bool was_mapped;

    struct {
        struct wl_signal destroy;
        struct wl_signal new_popup;
    } events;

    void *data;

    struct wyo_surface_synced synced;
};

typedef struct LayerSurface {
struct Server *server;
struct WyoLayerSurface *layer_surface;
struct wyo_scene_layer_surface_v1 *scene;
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

struct WyoLayerShell *wyo_layer_shell_create(struct wl_display *display, uint32_t version);
uint32_t wyo_layer_surface_configure(struct WyoLayerSurface *surface, uint32_t width, uint32_t height);
void wyo_layer_surface_destroy(struct WyoLayerSurface *surface);
struct WyoLayerSurface *wyo_layer_surface_try_from_surface(struct wyo_surface *surface);
enum wlr_edges wyo_layer_surface_get_exclusive_edge(struct WyoLayerSurface *surface);
void wyo_layer_surface_for_each_surface(struct WyoLayerSurface *surface,
    wyo_surface_iterator_func_t iterator, void *user_data);
void wyo_layer_surface_for_each_popup_surface(struct WyoLayerSurface *surface,
    wyo_surface_iterator_func_t iterator, void *user_data);
struct wyo_surface *wyo_layer_surface_surface_at(struct WyoLayerSurface *surface,
    double sx, double sy, double *sub_x, double *sub_y);
struct wyo_surface *wyo_layer_surface_popup_surface_at(struct WyoLayerSurface *surface,
    double sx, double sy, double *sub_x, double *sub_y);

void layer_shell_init(struct Server *server);
void layer_shell_destroy(struct Server *server);
bool layer_shell_arrange(struct Server *server);

#endif
