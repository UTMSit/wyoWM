#ifndef OUTPUT_H
#define OUTPUT_H

#include <wayland-server.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include "render.h"
#include "xdg-output-unstable-v1-protocol.h"
#include "wlr-gamma-control-unstable-v1-protocol.h"
#include "layout.h"
#include "animation.h"

struct Server;
struct wlr_buffer;
struct wlr_texture;
struct Workspace;

typedef struct Output {
    struct Server *server;
    struct wlr_output *wlr_output;
    struct wlr_output_layout_output *layout_output;
    struct wyo_scene_output *scene_output;
    struct wl_list link;
    struct wl_listener frame;
    struct wl_listener destroy;
    int x;
    int y;
    int width;
    int height;
    int usable_x;
    int usable_y;
    int usable_width;
    int usable_height;
    struct Workspace *active_workspace;
    View *focused_view;
    struct wyo_scene_buffer *wallpaper;
    struct wlr_buffer *wallpaper_buffer;
    struct wyo_scene_buffer *wallpaper_fade;
    AnimatedValue wallpaper_fade_anim;
    bool render_pending;

    /* Per-output blur scratch buffers and cached texture views. */
    struct wlr_buffer *blur_backdrop;
    struct wlr_buffer *blur_blurred;
    int blur_backdrop_w;
    int blur_backdrop_h;
    int blur_blurred_w;
    int blur_blurred_h;
    struct wlr_texture *blur_sharp_tex;
    struct wlr_texture *blur_tex;
    struct wlr_buffer *blur_sharp_tex_buf;
    struct wlr_buffer *blur_tex_buf;
    int blur_sharp_tex_w;
    int blur_sharp_tex_h;
    int blur_tex_w;
    int blur_tex_h;
} Output;

Output *output_create(struct Server *server, struct wlr_output *wlr_output);
void output_destroy(Output *output);
void output_update_geometry(Output *output);
Output *output_at(struct Server *server, double lx, double ly);
Output *output_find_by_name(struct Server *server, const char *name);


struct wyo_xdg_output_v1 {
	struct wyo_xdg_output_manager_v1 *manager;
	struct wl_list resources;
	struct wl_list link;

	struct wlr_output_layout_output *layout_output;

	int32_t x, y;
	int32_t width, height;


		struct wl_listener destroy;
		struct wl_listener description;
	};

struct wyo_xdg_output_manager_v1 {
	struct wl_global *global;
	struct wlr_output_layout *layout;

	struct wl_list outputs;

	struct {
		struct wl_signal destroy;
	} events;


		struct wl_listener display_destroy;
		struct wl_listener layout_add;
		struct wl_listener layout_change;
		struct wl_listener layout_destroy;
	};

struct wyo_xdg_output_manager_v1 *wyo_xdg_output_manager_v1_create(
	struct wl_display *display, struct wlr_output_layout *layout);


struct wlr_output;
struct wlr_output_state;

struct wyo_gamma_control_manager_v1 {
	struct wl_global *global;
	struct wl_list controls; // wyo_gamma_control_v1.link

	// Fallback to use when an struct wlr_output doesn't support gamma LUTs.
	// Can be used to apply gamma LUTs via a struct wlr_renderer. Leave zero to
	// indicate that the fallback is unsupported.
	size_t fallback_gamma_size;

	struct {
		struct wl_signal destroy;
		struct wl_signal set_gamma; // struct wyo_gamma_control_manager_v1_set_gamma_event
	} events;

	void *data;


		struct wl_listener display_destroy;
	};

struct wyo_gamma_control_manager_v1_set_gamma_event {
	struct wlr_output *output;
	struct wyo_gamma_control_v1 *control; // may be NULL
};

struct wyo_gamma_control_v1 {
	struct wl_resource *resource;
	struct wlr_output *output;
	struct wyo_gamma_control_manager_v1 *manager;
	struct wl_list link;

	uint16_t *table;
	size_t ramp_size;

	void *data;


		struct wl_listener output_destroy_listener;
	};

struct wyo_gamma_control_manager_v1 *wyo_gamma_control_manager_v1_create(
	struct wl_display *display);
struct wyo_gamma_control_v1 *wyo_gamma_control_manager_v1_get_control(
	struct wyo_gamma_control_manager_v1 *manager, struct wlr_output *output);
bool wyo_gamma_control_v1_apply(struct wyo_gamma_control_v1 *gamma_control,
	struct wlr_output_state *output_state);
struct wlr_color_transform *wyo_gamma_control_v1_get_color_transform(
	struct wyo_gamma_control_v1 *gamma_control);
void wyo_gamma_control_v1_send_failed_and_destroy(struct wyo_gamma_control_v1 *gamma_control);

#endif
