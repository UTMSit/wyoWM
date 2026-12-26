#ifndef RENDER_H
#define RENDER_H

#include <stdbool.h>
#include <time.h>
#include <wlr/render/drm_format_set.h>
struct wyo_surface;
#include "presentation-time-protocol.h"

struct wyo_output;
struct wyo_output_state;
struct wyo_scene_output_state_options;
struct Output;
struct Server;

bool output_render_custom(struct Output *output);
bool output_has_fullscreen_view(struct Output *output);
bool output_try_direct_scanout(struct Output *output);
void render_output_cleanup(struct Output *output);
void render_frame_timing_begin(struct timespec *start);
void render_frame_timing_end(const struct timespec *start);
void render_cleanup(struct Server *server);
void render_trim_idle_blur(struct Server *server, uint64_t now_ms);


#include <pixman.h>
#include <stdbool.h>
#include <time.h>
#include <stdint.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/types/wlr_damage_ring.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_color_management_v1.h>
#include <wlr/types/wlr_color_representation_v1.h>
#include <wlr/types/wlr_alpha_modifier_v1.h>
#include <wlr/util/addon.h>
#include <wlr/util/box.h>

struct wyo_output_layout;
struct wyo_output_layout_output;
struct wyo_xdg_surface;
struct WyoLayerSurface;
struct wyo_drag_icon;
struct wlr_swapchain;

struct wyo_scene;
struct wyo_scene_node;
struct wyo_scene_tree;
struct wyo_scene_buffer;
struct wyo_scene_rect;
struct wyo_scene_surface;
struct wyo_scene_output;
struct wyo_scene_output_layout;

struct wlr_surface;

struct wlr_dmabuf_v1_buffer {
	struct wlr_buffer base;

	struct wl_resource *resource; // can be NULL if the client destroyed it
	struct wlr_dmabuf_attributes attributes;


		struct wl_listener release;
	};

/**
 * Returns the struct wlr_dmabuf_buffer if the given resource was created
 * via the linux-dmabuf buffer protocol or NULL otherwise.
 */
struct wlr_dmabuf_v1_buffer *wlr_dmabuf_v1_buffer_try_from_buffer_resource(
	struct wl_resource *buffer_resource);

struct wyo_linux_dmabuf_feedback_v1 {
	dev_t main_device;
	struct wl_array tranches; // struct wyo_linux_dmabuf_feedback_v1_tranche
};

struct wyo_linux_dmabuf_feedback_v1_tranche {
	dev_t target_device;
	uint32_t flags; // bitfield of enum zwp_linux_dmabuf_feedback_v1_tranche_flags
	struct wlr_drm_format_set formats;
};

/* the protocol interface */
struct wyo_linux_dmabuf_v1 {
	struct wl_global *global;

	struct {
		struct wl_signal destroy;
	} events;


		struct wyo_linux_dmabuf_feedback_v1_compiled *default_feedback;
		struct wlr_drm_format_set default_formats; // for legacy clients
		struct wl_list surfaces; // wyo_linux_dmabuf_v1_surface.link

		int main_device_fd; // to sanity check FDs sent by clients, -1 if unavailable

		struct wl_listener display_destroy;

		bool (*check_dmabuf_callback)(struct wlr_dmabuf_attributes *attribs, void *data);
		void *check_dmabuf_callback_data;
	};

/**
 * Create the linux-dmabuf-v1 global.
 *
 * Compositors using struct wlr_renderer should use
 * wyo_linux_dmabuf_v1_create_with_renderer() instead.
 */
struct wyo_linux_dmabuf_v1 *wyo_linux_dmabuf_v1_create(struct wl_display *display,
	uint32_t version, const struct wyo_linux_dmabuf_feedback_v1 *default_feedback);

/**
 * Create the linux-dmabuf-v1 global.
 *
 * The default DMA-BUF feedback is initialized from the struct wlr_renderer.
 */
struct wyo_linux_dmabuf_v1 *wyo_linux_dmabuf_v1_create_with_renderer(struct wl_display *display,
	uint32_t version, struct wlr_renderer *renderer);

/**
 * Set the dmabuf import check callback
 *
 * This can be used by consumers who want to implement specific dmabuf checks. Useful for
 * users such as gamescope who do not use the rendering logic of wlroots.
 */
void wyo_linux_dmabuf_v1_set_check_dmabuf_callback(struct wyo_linux_dmabuf_v1 *linux_dmabuf,
	bool (*callback)(struct wlr_dmabuf_attributes *attribs, void *data), void *data);

/**
 * Set a surface's DMA-BUF feedback.
 *
 * Passing a NULL feedback resets it to the default feedback.
 */
bool wyo_linux_dmabuf_v1_set_surface_feedback(
	struct wyo_linux_dmabuf_v1 *linux_dmabuf, struct wyo_surface *surface,
	const struct wyo_linux_dmabuf_feedback_v1 *feedback);

/**
 * Append a tranche at the end of the DMA-BUF feedback list.
 *
 * Tranches must be added with decreasing priority.
 */
struct wyo_linux_dmabuf_feedback_v1_tranche *wyo_linux_dmabuf_feedback_add_tranche(
	struct wyo_linux_dmabuf_feedback_v1 *feedback);

/**
 * Release resources allocated by a DMA-BUF feedback object.
 */
void wyo_linux_dmabuf_feedback_v1_finish(struct wyo_linux_dmabuf_feedback_v1 *feedback);

struct wyo_linux_dmabuf_feedback_v1_init_options {
	// Main renderer used by the compositor
	struct wlr_renderer *main_renderer;
	// Output on which direct scan-out is possible on the primary plane, or NULL
	struct wyo_output *scanout_primary_output;
	// Output layer feedback event, or NULL
	const struct wyo_output_layer_feedback_event *output_layer_feedback_event;
};

/**
 * Initialize a DMA-BUF feedback object with the provided options.
 *
 * The caller is responsible for calling wyo_linux_dmabuf_feedback_v1_finish() after use.
 */
bool wyo_linux_dmabuf_feedback_v1_init_with_options(struct wyo_linux_dmabuf_feedback_v1 *feedback,
	const struct wyo_linux_dmabuf_feedback_v1_init_options *options);

typedef bool (*wyo_scene_buffer_point_accepts_input_func_t)(
	struct wyo_scene_buffer *buffer, double *sx, double *sy);

typedef void (*wyo_scene_buffer_iterator_func_t)(
	struct wyo_scene_buffer *buffer, int sx, int sy, void *user_data);

enum wyo_scene_node_type {
	WYO_SCENE_NODE_TREE,
	WYO_SCENE_NODE_RECT,
	WYO_SCENE_NODE_BUFFER,
};

struct wyo_scene_node {
	enum wyo_scene_node_type type;
	struct wyo_scene_tree *parent;

	struct wl_list link;

	bool enabled;
	int x, y;
	/* Depth-first scene traversal index, reassigned each blurred
	 * frame by render_with_blur for stacking comparisons. */
	int blur_order;

	struct {
		struct wl_signal destroy;
	} events;

	void *data;

	struct wlr_addon_set addons;

	pixman_region32_t visible;
};

enum wyo_scene_debug_damage_option {
	WYO_SCENE_DEBUG_DAMAGE_NONE,
	WYO_SCENE_DEBUG_DAMAGE_RERENDER,
	WYO_SCENE_DEBUG_DAMAGE_HIGHLIGHT
};

struct wyo_scene_tree {
	struct wyo_scene_node node;
	struct wl_list children;
};

struct wyo_scene {
	struct wyo_scene_tree tree;
	struct wl_list outputs;

	struct wyo_linux_dmabuf_v1 *linux_dmabuf_v1;

	bool restack_xwayland_surfaces;

	struct wl_listener linux_dmabuf_v1_destroy;

	enum wyo_scene_debug_damage_option debug_damage_option;
	bool direct_scanout;
	bool calculate_visibility;
	bool highlight_transparent_region;
};

struct wyo_scene_surface {
	struct wyo_scene_buffer *buffer;
	struct wyo_surface *surface;

	struct wlr_box clip;

	struct wlr_addon addon;

	struct wl_listener outputs_update;
	struct wl_listener output_sample;
	struct wl_listener frame_done;
	struct wl_listener surface_destroy;
	struct wl_listener surface_commit;
};

struct wyo_scene_rect {
	struct wyo_scene_node node;
	int width, height;
	float color[4];
	float corner_radius;
	float inner_inset;
	float inner_radius;
};

struct wyo_scene_outputs_update_event {
	struct wyo_scene_output **active;
	size_t size;
};

struct wyo_scene_output_sample_event {
	struct wyo_scene_output *output;
	bool direct_scanout;
	struct wlr_drm_syncobj_timeline *release_timeline;
	uint64_t release_point;
};

struct wyo_scene_frame_done_event {
	struct wyo_scene_output *output;
	struct timespec when;
};

struct wyo_scene_buffer {
	struct wyo_scene_node node;

	struct wlr_buffer *buffer;

	struct {
		struct wl_signal outputs_update;
		struct wl_signal output_enter;
		struct wl_signal output_leave;
		struct wl_signal output_sample;
		struct wl_signal frame_done;
	} events;

	wyo_scene_buffer_point_accepts_input_func_t point_accepts_input;

	struct wyo_scene_output *primary_output;

	float opacity;
	float corner_radius;
	enum wlr_scale_filter_mode filter_mode;
	struct wlr_fbox src_box;
	int dst_width, dst_height;
	enum wl_output_transform transform;
	pixman_region32_t opaque_region;
	enum wlr_color_transfer_function transfer_function;
	enum wlr_color_named_primaries primaries;
	enum wlr_color_encoding color_encoding;
	enum wlr_color_range color_range;

	uint64_t active_outputs;
	struct wlr_texture *texture;
	struct wyo_linux_dmabuf_feedback_v1_init_options prev_feedback_options;

	bool own_buffer;
	int buffer_width, buffer_height;
	bool buffer_is_opaque;

	struct wlr_drm_syncobj_timeline *wait_timeline;
	uint64_t wait_point;

	struct wl_listener buffer_release;
	struct wl_listener renderer_destroy;

	bool is_single_pixel_buffer;
	uint32_t single_pixel_buffer_color[4];
};

struct wyo_scene_output {
	struct wyo_output *output;
	struct wl_list link;
	struct wyo_scene *scene;
	struct wlr_addon addon;

	struct wlr_damage_ring damage_ring;

	int x, y;

	struct {
		struct wl_signal destroy;
	} events;

	pixman_region32_t pending_commit_damage;

	uint8_t index;

	uint8_t dmabuf_feedback_debounce;
	bool prev_scanout;

	// Negative cache for failed direct-scanout atomic TEST commits:
	// re-testing the same buffer at the same dst box on the same
	// output size fails identically, so skip the ioctl (see
	// scene_entry_try_direct_scanout).
	struct wlr_buffer *scanout_failed_buffer;
	int scanout_failed_dst_x, scanout_failed_dst_y;
	int scanout_failed_dst_w, scanout_failed_dst_h;
	int scanout_failed_out_w, scanout_failed_out_h;

	struct wl_listener output_commit;
	struct wl_listener output_damage;
	struct wl_listener output_needs_frame;

	struct wl_list damage_highlight_regions;

	struct wl_array render_list;

	struct wlr_drm_syncobj_timeline *in_timeline;
	uint64_t in_point;
	struct wlr_drm_syncobj_timeline *out_timeline;
	uint64_t out_point;

	struct wlr_swapchain *swapchain;
};

struct wyo_scene_timer {
	int64_t pre_render_duration;
	struct wlr_render_timer *render_timer;
};

struct wyo_scene_layer_surface_v1 {
	struct wyo_scene_tree *tree;
	struct WyoLayerSurface *layer_surface;

	struct wl_listener tree_destroy;
	struct wl_listener layer_surface_destroy;
	struct wl_listener layer_surface_map;
	struct wl_listener layer_surface_unmap;
};

struct wyo_scene_output_state_options {
	struct wyo_scene_timer *timer;
	struct wlr_swapchain *swapchain;
};

void wyo_scene_node_destroy(struct wyo_scene_node *node);
void wyo_scene_node_set_enabled(struct wyo_scene_node *node, bool enabled);
void wyo_scene_node_set_position(struct wyo_scene_node *node, int x, int y);
void wyo_scene_node_place_above(struct wyo_scene_node *node, struct wyo_scene_node *sibling);
void wyo_scene_node_place_below(struct wyo_scene_node *node, struct wyo_scene_node *sibling);
void wyo_scene_node_raise_to_top(struct wyo_scene_node *node);
void wyo_scene_node_lower_to_bottom(struct wyo_scene_node *node);
void wyo_scene_node_reparent(struct wyo_scene_node *node, struct wyo_scene_tree *new_parent);
bool wyo_scene_node_coords(struct wyo_scene_node *node, int *lx, int *ly);
void wyo_scene_node_for_each_buffer(struct wyo_scene_node *node,
	wyo_scene_buffer_iterator_func_t iterator, void *user_data);
struct wyo_scene_node *wyo_scene_node_at(struct wyo_scene_node *node,
	double lx, double ly, double *nx, double *ny);
struct wyo_scene *wyo_scene_create(void);
void wyo_scene_set_linux_dmabuf_v1(struct wyo_scene *scene, struct wyo_linux_dmabuf_v1 *linux_dmabuf_v1);
struct wyo_scene_tree *wyo_scene_tree_create(struct wyo_scene_tree *parent);
struct wyo_scene_surface *wyo_scene_surface_create(struct wyo_scene_tree *parent, struct wyo_surface *surface);
struct wyo_scene_buffer *wyo_scene_buffer_from_node(struct wyo_scene_node *node);
struct wyo_scene_tree *wyo_scene_tree_from_node(struct wyo_scene_node *node);
struct wyo_scene_rect *wyo_scene_rect_from_node(struct wyo_scene_node *node);
struct wyo_scene_surface *wyo_scene_surface_try_from_buffer(struct wyo_scene_buffer *scene_buffer);
void wyo_scene_surface_send_frame_done(struct wyo_scene_surface *scene_surface, const struct timespec *when);
struct wyo_scene_rect *wyo_scene_rect_create(struct wyo_scene_tree *parent, int width, int height, const float color[static 4]);
void wyo_scene_rect_set_size(struct wyo_scene_rect *rect, int width, int height);
void wyo_scene_rect_set_color(struct wyo_scene_rect *rect, const float color[static 4]);
void wyo_scene_rect_set_corner_radius(struct wyo_scene_rect *rect, float radius);
void wyo_scene_rect_set_inner(struct wyo_scene_rect *rect, float inset, float inner_radius);
struct wyo_scene_buffer *wyo_scene_buffer_create(struct wyo_scene_tree *parent, struct wlr_buffer *buffer);
void wyo_scene_buffer_set_buffer(struct wyo_scene_buffer *scene_buffer, struct wlr_buffer *buffer);
void wyo_scene_buffer_set_buffer_with_damage(struct wyo_scene_buffer *scene_buffer, struct wlr_buffer *buffer, const pixman_region32_t *region);
struct wyo_scene_buffer_set_buffer_options {
	const pixman_region32_t *damage;
	struct wlr_drm_syncobj_timeline *wait_timeline;
	uint64_t wait_point;
};
void wyo_scene_buffer_set_buffer_with_options(struct wyo_scene_buffer *scene_buffer, struct wlr_buffer *buffer, const struct wyo_scene_buffer_set_buffer_options *options);
void wyo_scene_buffer_set_opaque_region(struct wyo_scene_buffer *scene_buffer, const pixman_region32_t *region);
void wyo_scene_buffer_set_source_box(struct wyo_scene_buffer *scene_buffer, const struct wlr_fbox *box);
void wyo_scene_buffer_set_dest_size(struct wyo_scene_buffer *scene_buffer, int width, int height);
void wyo_scene_buffer_set_transform(struct wyo_scene_buffer *scene_buffer, enum wl_output_transform transform);
void wyo_scene_buffer_set_opacity(struct wyo_scene_buffer *scene_buffer, float opacity);
void wyo_scene_buffer_set_corner_radius(struct wyo_scene_buffer *scene_buffer, float radius);
void wyo_scene_buffer_set_filter_mode(struct wyo_scene_buffer *scene_buffer, enum wlr_scale_filter_mode filter_mode);
void wyo_scene_buffer_send_frame_done(struct wyo_scene_buffer *scene_buffer, struct wyo_scene_frame_done_event *event);
struct wyo_scene_output *wyo_scene_output_create(struct wyo_scene *scene, struct wyo_output *output);
void wyo_scene_output_destroy(struct wyo_scene_output *scene_output);
void wyo_scene_output_damage_whole(struct wyo_scene_output *scene_output);
void wyo_scene_output_set_position(struct wyo_scene_output *scene_output, int lx, int ly);
bool wyo_scene_output_needs_frame(struct wyo_scene_output *scene_output);
bool wyo_scene_output_commit(struct wyo_scene_output *scene_output, const struct wyo_scene_output_state_options *options);
bool wyo_scene_output_build_state(struct wyo_scene_output *scene_output, struct wyo_output_state *state, const struct wyo_scene_output_state_options *options);
int64_t wyo_scene_timer_get_duration_ns(struct wyo_scene_timer *timer);
void wyo_scene_timer_finish(struct wyo_scene_timer *timer);
void wyo_scene_output_send_frame_done(struct wyo_scene_output *scene_output, struct timespec *now);
void wyo_scene_output_for_each_buffer(struct wyo_scene_output *scene_output, wyo_scene_buffer_iterator_func_t iterator, void *user_data);
struct wyo_scene_output *wyo_scene_get_scene_output(struct wyo_scene *scene, struct wyo_output *output);
struct wyo_scene_output_layout *wyo_scene_attach_output_layout(struct wyo_scene *scene, struct wyo_output_layout *output_layout);
void wyo_scene_output_layout_add_output(struct wyo_scene_output_layout *sol, struct wyo_output_layout_output *lo, struct wyo_scene_output *so);
struct wyo_scene_tree *wyo_scene_subsurface_tree_create(struct wyo_scene_tree *parent, struct wyo_surface *surface);
void wyo_scene_subsurface_tree_set_clip(struct wyo_scene_node *node, const struct wlr_box *clip);
struct wyo_scene_tree *wyo_scene_xdg_surface_create(struct wyo_scene_tree *parent, struct wyo_xdg_surface *xdg_surface);
struct wyo_scene_layer_surface_v1 *wyo_scene_layer_surface_v1_create(struct wyo_scene_tree *parent, struct WyoLayerSurface *layer_surface);
void wyo_scene_layer_surface_v1_configure(struct wyo_scene_layer_surface_v1 *scene_layer_surface, const struct wlr_box *full_area, struct wlr_box *usable_area);



struct wyo_surface;

struct wyo_output;
struct wyo_output_event_present;

struct wyo_presentation {
	struct wl_global *global;

	struct {
		struct wl_signal destroy;
	} events;


		struct wl_listener display_destroy;
	};

struct wyo_presentation_feedback {
	struct wl_list resources; // wl_resource_get_link()

	// Only when the wyo_presentation_surface_textured_on_output() or
	// wyo_presentation_surface_scanned_out_on_output() helper has been called.
	struct wyo_output *output;
	bool output_committed;
	uint32_t output_commit_seq;
	bool zero_copy;


		struct wl_listener output_commit;
		struct wl_listener output_present;
		struct wl_listener output_destroy;
	};

struct wyo_presentation_event {
	struct wyo_output *output;
	uint64_t tv_sec;
	uint32_t tv_nsec;
	uint32_t refresh;
	uint64_t seq;
	uint32_t flags; // enum wp_presentation_feedback_kind
};

struct wlr_backend;

struct wyo_presentation *wyo_presentation_create(struct wl_display *display,
	struct wlr_backend *backend, uint32_t version);
/**
 * Mark the current surface's buffer as sampled.
 *
 * The compositor must call this function when it uses the surface's current
 * contents (e.g. when rendering the surface's current texture, when
 * referencing its current buffer, or when directly scanning out its current
 * buffer). A wyo_presentation_feedback is returned. The compositor should call
 * wyo_presentation_feedback_send_presented() if this content has been displayed,
 * then wyo_presentation_feedback_destroy().
 *
 * NULL is returned if the client hasn't requested presentation feedback for
 * this surface.
 */
struct wyo_presentation_feedback *wyo_presentation_surface_sampled(
	struct wyo_surface *surface);
void wyo_presentation_feedback_send_presented(
	struct wyo_presentation_feedback *feedback,
	const struct wyo_presentation_event *event);
void wyo_presentation_feedback_destroy(
	struct wyo_presentation_feedback *feedback);

/**
 * Fill a wyo_presentation_event from a struct wyo_output_event_present.
 */
void wyo_presentation_event_from_output(struct wyo_presentation_event *event,
		const struct wyo_output_event_present *output_event);

/**
 * Mark the current surface's buffer as textured on the given output.
 *
 * Instead of calling wyo_presentation_surface_sampled() and managing the
 * struct wyo_presentation_feedback itself, the compositor can call this function
 * before a wyo_output_commit_state() call to indicate that the surface's current
 * contents have been copied to a buffer which will be displayed on the output.
 */
void wyo_presentation_surface_textured_on_output(struct wyo_surface *surface,
	struct wyo_output *output);
/**
 * Mark the current surface's buffer as scanned out on the given output.
 *
 * Same as wyo_presentation_surface_textured_on_output(), but indicates direct
 * scan-out.
 */
void wyo_presentation_surface_scanned_out_on_output(struct wyo_surface *surface,
	struct wyo_output *output);

/* Box/region/addon/damage-ring, ported in-tree from wlroots 0.20.2 (MIT). */
void wyo_box_closest_point(const struct wlr_box *box, double x, double y, double *dest_x, double *dest_y);
bool wyo_box_intersection(struct wlr_box *dest, const struct wlr_box *box_a, const struct wlr_box *box_b);
bool wyo_box_contains_point(const struct wlr_box *box, double x, double y);
bool wyo_box_contains_box(const struct wlr_box *bigger, const struct wlr_box *smaller);
bool wyo_box_empty(const struct wlr_box *box);
void wyo_box_transform(struct wlr_box *dest, const struct wlr_box *box, enum wl_output_transform transform, int width, int height);
bool wyo_box_equal(const struct wlr_box *a, const struct wlr_box *b);
bool wyo_fbox_empty(const struct wlr_fbox *box);
void wyo_fbox_transform(struct wlr_fbox *dest, const struct wlr_fbox *box, enum wl_output_transform transform, double width, double height);
bool wyo_fbox_equal(const struct wlr_fbox *a, const struct wlr_fbox *b);
void wyo_region_scale(pixman_region32_t *dst, const pixman_region32_t *src, float scale);
void wyo_region_scale_xy(pixman_region32_t *dst, const pixman_region32_t *src, float scale_x, float scale_y);
void wyo_region_transform(pixman_region32_t *dst, const pixman_region32_t *src, enum wl_output_transform transform, int width, int height);
void wyo_region_expand(pixman_region32_t *dst, const pixman_region32_t *src, int distance);
void wyo_region_rotated_bounds(pixman_region32_t *dst, const pixman_region32_t *src, float rotation, int ox, int oy);
bool wyo_region_confine(const pixman_region32_t *region, double x1, double y1, double x2, double y2, double *x2_out, double *y2_out);
void wyo_addon_set_init(struct wlr_addon_set *set);
void wyo_addon_set_finish(struct wlr_addon_set *set);
void wyo_addon_init(struct wlr_addon *addon, struct wlr_addon_set *set, const void *owner, const struct wlr_addon_interface *impl);
void wyo_addon_finish(struct wlr_addon *addon);
struct wlr_addon *wyo_addon_find(struct wlr_addon_set *set, const void *owner, const struct wlr_addon_interface *impl);
void wyo_damage_ring_init(struct wlr_damage_ring *ring);
void wyo_damage_ring_finish(struct wlr_damage_ring *ring);
void wyo_damage_ring_add(struct wlr_damage_ring *ring, const pixman_region32_t *damage);
void wyo_damage_ring_add_box(struct wlr_damage_ring *ring, const struct wlr_box *box);
void wyo_damage_ring_add_whole(struct wlr_damage_ring *ring);
void wyo_damage_ring_rotate_buffer(struct wlr_damage_ring *ring, struct wlr_buffer *buffer, pixman_region32_t *damage);
const pixman_region32_t *wyo_region_from_resource(struct wl_resource *resource);

/* Buffer types, ported in-tree from wlroots 0.20.2 (MIT). */
struct wlr_readonly_data_buffer {
	struct wlr_buffer base;

	const void *data;
	uint32_t format;
	size_t stride;

	void *saved_data;
};

/**
 * Wraps a read-only data pointer into a wlr_buffer. The data pointer may be
 * accessed until readonly_data_buffer_drop() is called.
 */
struct wlr_readonly_data_buffer *readonly_data_buffer_create(uint32_t format,
		size_t stride, uint32_t width, uint32_t height, const void *data);
/**
 * Drops ownership of the buffer (see wyo_buffer_drop() for more details) and
 * perform a copy of the data pointer if a consumer still has the buffer locked.
 */
bool readonly_data_buffer_drop(struct wlr_readonly_data_buffer *buffer);

struct wlr_dmabuf_buffer {
	struct wlr_buffer base;
	struct wlr_dmabuf_attributes dmabuf;
	bool saved;
};

/**
 * Wraps a DMA-BUF into a wlr_buffer. The DMA-BUF may be accessed until
 * dmabuf_buffer_drop() is called.
 */
struct wlr_dmabuf_buffer *dmabuf_buffer_create(
	struct wlr_dmabuf_attributes *dmabuf);
/**
 * Drops ownership of the buffer (see wyo_buffer_drop() for more details) and
 * takes a reference to the DMA-BUF (by dup'ing its file descriptors) if a
 * consumer still has the buffer locked.
 */
bool dmabuf_buffer_drop(struct wlr_dmabuf_buffer *buffer);

/**
 * Creates a struct wlr_client_buffer from a given struct wlr_buffer by creating
 * a texture from it, and copying its struct wl_resource.
 */
struct wlr_client_buffer *wyo_client_buffer_create(struct wlr_buffer *buffer,
	struct wlr_renderer *renderer);
/**
 * Try to update the buffer's content.
 *
 * Fails if there's more than one reference to the buffer or if the texture
 * isn't mutable.
 */
bool wyo_client_buffer_apply_damage(struct wlr_client_buffer *client_buffer,
	struct wlr_buffer *next, const pixman_region32_t *damage);

/**
 * Return the DRM format of the buffer. If this buffer isn't shared
 * memory or a DMA-BUF, returns DRM_FORMAT_INVALID.
 */
uint32_t buffer_get_drm_format(struct wlr_buffer *buffer);


struct wlr_client_buffer *wyo_client_buffer_create(struct wlr_buffer *buffer,
	struct wlr_renderer *renderer);
bool wyo_client_buffer_apply_damage(struct wlr_client_buffer *client_buffer,
	struct wlr_buffer *next, const pixman_region32_t *damage);
uint32_t buffer_get_drm_format(struct wlr_buffer *buffer);
void wyo_buffer_init(struct wlr_buffer *buffer, const struct wlr_buffer_impl *impl, int width, int height);
void wyo_buffer_finish(struct wlr_buffer *buffer);
struct wlr_buffer *wyo_buffer_try_from_resource(struct wl_resource *resource);
void wyo_buffer_register_resource_interface(const struct wlr_buffer_resource_interface *iface);
struct wlr_single_pixel_buffer_v1 *wyo_single_pixel_buffer_v1_try_from_buffer(struct wlr_buffer *buffer);
struct wlr_buffer *wyo_buffer_lock(struct wlr_buffer *buffer);
void wyo_buffer_unlock(struct wlr_buffer *buffer);
void wyo_buffer_drop(struct wlr_buffer *buffer);
bool wyo_buffer_get_dmabuf(struct wlr_buffer *buffer, struct wlr_dmabuf_attributes *attribs);
bool wyo_buffer_begin_data_ptr_access(struct wlr_buffer *buffer, uint32_t flags, void **data, uint32_t *format, size_t *stride);
void wyo_buffer_end_data_ptr_access(struct wlr_buffer *buffer);
bool wyo_buffer_get_shm(struct wlr_buffer *buffer, struct wlr_shm_attributes *attribs);
bool wyo_buffer_is_opaque(struct wlr_buffer *buffer);
struct wlr_client_buffer *wyo_client_buffer_get(struct wlr_buffer *buffer);

/* Pixel format info, ported in-tree from wlroots 0.20.2 (MIT). */
struct wlr_pixel_format_info {
	uint32_t drm_format;

	
	uint32_t opaque_substitute;

	
	uint32_t bytes_per_block;
	
	uint32_t block_width, block_height;
};


const struct wlr_pixel_format_info *drm_get_pixel_format_info(uint32_t fmt);

uint32_t pixel_format_info_pixels_per_block(const struct wlr_pixel_format_info *info);

int32_t pixel_format_info_min_stride(const struct wlr_pixel_format_info *info, int32_t width);

bool pixel_format_info_check_stride(const struct wlr_pixel_format_info *info,
	int32_t stride, int32_t width);


uint32_t convert_wl_shm_format_to_drm(enum wl_shm_format fmt);

enum wl_shm_format convert_drm_format_to_wl_shm(uint32_t fmt);


bool pixel_format_has_alpha(uint32_t fmt);


bool pixel_format_is_ycbcr(uint32_t fmt);

#include <wlr/render/allocator.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/pass.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/color.h>
/* Renderer core, ported in-tree from wlroots 0.20.2 (MIT). */
enum wlr_color_transform_type {
	COLOR_TRANSFORM_INVERSE_EOTF,
	COLOR_TRANSFORM_LCMS2,
	COLOR_TRANSFORM_LUT_3X1D,
	COLOR_TRANSFORM_MATRIX,
	COLOR_TRANSFORM_PIPELINE,
};

struct wlr_color_transform {
	int ref_count;
	struct wlr_addon_set addons; // per-renderer helper state

	enum wlr_color_transform_type type;
};

struct wlr_color_transform_inverse_eotf {
	struct wlr_color_transform base;

	enum wlr_color_transfer_function tf;
};


struct wlr_color_transform_lut_3x1d {
	struct wlr_color_transform base;

	uint16_t *lut_3x1d;
	size_t dim;
};

struct wlr_color_transform_matrix {
	struct wlr_color_transform base;

	float matrix[9];
};

struct wlr_color_transform_pipeline {
	struct wlr_color_transform base;

	struct wlr_color_transform **transforms;
	size_t len;
};

void wlr_color_transform_init(struct wlr_color_transform *tr,
	enum wlr_color_transform_type type);


struct wlr_color_transform_lcms2 *color_transform_lcms2_from_base(
	struct wlr_color_transform *tr);

void color_transform_lcms2_finish(struct wlr_color_transform_lcms2 *tr);


void color_transform_lcms2_eval(struct wlr_color_transform_lcms2 *tr,
	float out[static 3], const float in[static 3]);


struct wlr_color_transform_inverse_eotf *wlr_color_transform_inverse_eotf_from_base(
	struct wlr_color_transform *tr);


struct wlr_color_transform_lut_3x1d *color_transform_lut_3x1d_from_base(
	struct wlr_color_transform *tr);


bool color_transform_compose(struct wlr_color_transform **result,
	struct wlr_color_transform **transforms, size_t len);


void wlr_color_primaries_to_xyz(const struct wlr_color_primaries *primaries, float matrix[static 9]);


void wlr_color_transfer_function_get_default_luminance(enum wlr_color_transfer_function tf,
	struct wlr_color_luminances *lum);


bool wyo_texture_read_pixels(struct wlr_texture *texture, const struct wlr_texture_read_pixels_options *options);
uint32_t wyo_texture_preferred_read_format(struct wlr_texture *texture);
struct wlr_texture *wyo_texture_from_pixels(struct wlr_renderer *renderer, uint32_t fmt, uint32_t stride, uint32_t width, uint32_t height, const void *data);
struct wlr_texture *wyo_texture_from_dmabuf(struct wlr_renderer *renderer, struct wlr_dmabuf_attributes *attribs);
bool wyo_texture_update_from_buffer(struct wlr_texture *texture, struct wlr_buffer *buffer, const pixman_region32_t *damage);
void wyo_texture_destroy(struct wlr_texture *texture);
struct wlr_texture *wyo_texture_from_buffer(struct wlr_renderer *renderer, struct wlr_buffer *buffer);
struct wlr_renderer *wyo_renderer_autocreate(struct wlr_backend *backend);
const struct wlr_drm_format_set *wyo_renderer_get_texture_formats( struct wlr_renderer *r, uint32_t buffer_caps);
bool wyo_renderer_init_wl_display(struct wlr_renderer *r, struct wl_display *wl_display);
bool wyo_renderer_init_wl_shm(struct wlr_renderer *r, struct wl_display *wl_display);
int wyo_renderer_get_drm_fd(struct wlr_renderer *r);
void wyo_renderer_destroy(struct wlr_renderer *renderer);
struct wlr_render_pass *wyo_renderer_begin_buffer_pass(struct wlr_renderer *renderer, struct wlr_buffer *buffer, const struct wlr_buffer_pass_options *options);
bool wyo_render_pass_submit(struct wlr_render_pass *render_pass);
void wyo_render_pass_add_texture(struct wlr_render_pass *render_pass, const struct wlr_render_texture_options *options);
void wyo_render_pass_add_rect(struct wlr_render_pass *render_pass, const struct wlr_render_rect_options *options);
struct wlr_swapchain *wyo_swapchain_create( struct wlr_allocator *alloc, int width, int height, const struct wlr_drm_format *format);
void wyo_swapchain_destroy(struct wlr_swapchain *swapchain);
struct wlr_buffer *wyo_swapchain_acquire(struct wlr_swapchain *swapchain);
bool wyo_swapchain_has_buffer(struct wlr_swapchain *swapchain, struct wlr_buffer *buffer);
void wyo_drm_format_finish(struct wlr_drm_format *format);
void wyo_drm_format_set_finish(struct wlr_drm_format_set *set);
const struct wlr_drm_format *wyo_drm_format_set_get( const struct wlr_drm_format_set *set, uint32_t format);
bool wyo_drm_format_set_remove(struct wlr_drm_format_set *set, uint32_t format, uint64_t modifier);
bool wyo_drm_format_set_has(const struct wlr_drm_format_set *set, uint32_t format, uint64_t modifier);
bool wyo_drm_format_set_add(struct wlr_drm_format_set *set, uint32_t format, uint64_t modifier);
bool wyo_drm_format_set_intersect(struct wlr_drm_format_set *dst, const struct wlr_drm_format_set *a, const struct wlr_drm_format_set *b);
bool wyo_drm_format_set_union(struct wlr_drm_format_set *dst, const struct wlr_drm_format_set *a, const struct wlr_drm_format_set *b);
bool wyo_drm_format_has(const struct wlr_drm_format *fmt, uint64_t modifier);
bool wyo_drm_format_add(struct wlr_drm_format *fmt, uint64_t modifier);
bool wyo_drm_format_copy(struct wlr_drm_format *dst, const struct wlr_drm_format *src);
bool wyo_drm_format_intersect(struct wlr_drm_format *dst, const struct wlr_drm_format *a, const struct wlr_drm_format *b);
bool wyo_drm_format_set_copy(struct wlr_drm_format_set *dst, const struct wlr_drm_format_set *src);
struct wlr_drm_syncobj_timeline *wyo_drm_syncobj_timeline_create(int drm_fd);
struct wlr_drm_syncobj_timeline *wyo_drm_syncobj_timeline_import(int drm_fd, int drm_syncobj_fd);
struct wlr_drm_syncobj_timeline *wyo_drm_syncobj_timeline_ref(struct wlr_drm_syncobj_timeline *timeline);
void wyo_drm_syncobj_timeline_unref(struct wlr_drm_syncobj_timeline *timeline);
int wyo_drm_syncobj_timeline_export(struct wlr_drm_syncobj_timeline *timeline);
bool wyo_drm_syncobj_timeline_transfer(struct wlr_drm_syncobj_timeline *dst, uint64_t dst_point, struct wlr_drm_syncobj_timeline *src, uint64_t src_point);
bool wyo_drm_syncobj_timeline_check(struct wlr_drm_syncobj_timeline *timeline, uint64_t point, uint32_t flags, bool *result);
bool wyo_drm_syncobj_timeline_signal(struct wlr_drm_syncobj_timeline *timeline, uint64_t point);
bool wyo_drm_syncobj_timeline_waiter_init(struct wlr_drm_syncobj_timeline_waiter *waiter, struct wlr_drm_syncobj_timeline *timeline, uint64_t point, uint32_t flags, struct wl_event_loop *loop, wlr_drm_syncobj_timeline_ready_callback callback);
void wyo_drm_syncobj_timeline_waiter_finish(struct wlr_drm_syncobj_timeline_waiter *waiter);
int wyo_drm_syncobj_timeline_export_sync_file(struct wlr_drm_syncobj_timeline *timeline, uint64_t src_point);
bool wyo_drm_syncobj_timeline_import_sync_file(struct wlr_drm_syncobj_timeline *timeline, uint64_t dst_point, int sync_file_fd);
struct wlr_color_transform *wyo_color_transform_init_linear_to_icc( const void *data, size_t size);
struct wlr_color_transform *wyo_color_transform_init_linear_to_inverse_eotf( enum wlr_color_transfer_function tf);
struct wlr_color_transform *wyo_color_transform_init_lut_3x1d(size_t dim, const uint16_t *r, const uint16_t *g, const uint16_t *b);
struct wlr_color_transform *wyo_color_transform_init_matrix(const float matrix[static 9]);
struct wlr_color_transform *wyo_color_transform_init_pipeline( struct wlr_color_transform **transforms, size_t len);
struct wlr_color_transform *wyo_color_transform_ref(struct wlr_color_transform *tr);
void wyo_color_transform_unref(struct wlr_color_transform *tr);
void wyo_color_transform_eval(struct wlr_color_transform *tr, float out[static 3], const float in[static 3]);
void wyo_color_primaries_from_named(struct wlr_color_primaries *out, enum wlr_color_named_primaries named);
void wyo_color_primaries_transform_absolute_colorimetric( const struct wlr_color_primaries *source, const struct wlr_color_primaries *destination, float matrix[static 9]);
const struct wlr_drm_format_set *wyo_renderer_get_render_formats( struct wlr_renderer *renderer);
struct wlr_renderer *renderer_autocreate_with_drm_fd(int drm_fd);
void wyo_drm_format_init(struct wlr_drm_format *fmt, uint32_t format);
bool wyo_renderer_is_gles2(struct wlr_renderer *renderer);

/* DRM syncobj merger, ported in-tree from wlroots 0.20.2 (MIT). */
struct wlr_drm_syncobj_merger {
	int n_ref;
	struct wlr_drm_syncobj_timeline *dst_timeline;
	uint64_t dst_point;
	int sync_fd;
};
struct wlr_drm_syncobj_merger *wyo_drm_syncobj_merger_create(struct wlr_drm_syncobj_timeline *dst_timeline, uint64_t dst_point);
struct wlr_drm_syncobj_merger *wyo_drm_syncobj_merger_ref(struct wlr_drm_syncobj_merger *merger);
void wyo_drm_syncobj_merger_unref(struct wlr_drm_syncobj_merger *merger);
bool wyo_drm_syncobj_merger_add(struct wlr_drm_syncobj_merger *merger, struct wlr_drm_syncobj_timeline *dst_timeline, uint64_t dst_point, struct wl_event_loop *loop);
void matrix_invert(float out[9], float m[9]);
bool wyo_env_parse_bool_common(const char *option);
size_t wyo_env_parse_switch_common(const char *option, const char **switches);
void wyo_color_transfer_function_get_default_luminance(enum wlr_color_transfer_function tf, struct wlr_color_luminances *lum);

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <wlr/util/log.h>
/* EGL types, ported in-tree from wlroots 0.20.2 (MIT). */
struct wlr_egl {
	EGLDisplay display;
	EGLContext context;
	EGLDeviceEXT device; // may be EGL_NO_DEVICE_EXT
	struct gbm_device *gbm_device;

	struct {
		// Display extensions
		bool KHR_image_base;
		bool EXT_image_dma_buf_import;
		bool EXT_image_dma_buf_import_modifiers;
		bool IMG_context_priority;
		bool EXT_create_context_robustness;

		// Device extensions
		bool EXT_device_drm;
		bool EXT_device_drm_render_node;

		// Client extensions
		bool EXT_device_query;
		bool KHR_platform_gbm;
		bool EXT_platform_device;
		bool KHR_display_reference;
	} exts;

	struct {
		PFNEGLGETPLATFORMDISPLAYEXTPROC eglGetPlatformDisplayEXT;
		PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR;
		PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR;
		PFNEGLQUERYDMABUFFORMATSEXTPROC eglQueryDmaBufFormatsEXT;
		PFNEGLQUERYDMABUFMODIFIERSEXTPROC eglQueryDmaBufModifiersEXT;
		PFNEGLDEBUGMESSAGECONTROLKHRPROC eglDebugMessageControlKHR;
		PFNEGLQUERYDISPLAYATTRIBEXTPROC eglQueryDisplayAttribEXT;
		PFNEGLQUERYDEVICESTRINGEXTPROC eglQueryDeviceStringEXT;
		PFNEGLQUERYDEVICESEXTPROC eglQueryDevicesEXT;
		PFNEGLCREATESYNCKHRPROC eglCreateSyncKHR;
		PFNEGLDESTROYSYNCKHRPROC eglDestroySyncKHR;
		PFNEGLDUPNATIVEFENCEFDANDROIDPROC eglDupNativeFenceFDANDROID;
		PFNEGLWAITSYNCKHRPROC eglWaitSyncKHR;
	} procs;

	bool has_modifiers;
	struct wlr_drm_format_set dmabuf_texture_formats;
	struct wlr_drm_format_set dmabuf_render_formats;
};

struct wlr_egl_context {
	EGLDisplay display;
	EGLContext context;
	EGLSurface draw_surface;
	EGLSurface read_surface;
};


struct wlr_egl *wyo_egl_create_with_drm_fd(int drm_fd);


void wyo_egl_destroy(struct wlr_egl *egl);


EGLImageKHR wyo_egl_create_image_from_dmabuf(struct wlr_egl *egl,
	struct wlr_dmabuf_attributes *attributes, bool *external_only);


const struct wlr_drm_format_set *wyo_egl_get_dmabuf_texture_formats(
	struct wlr_egl *egl);

const struct wlr_drm_format_set *wyo_egl_get_dmabuf_render_formats(
	struct wlr_egl *egl);


bool wyo_egl_destroy_image(struct wlr_egl *egl, EGLImageKHR image);

int wyo_egl_dup_drm_fd(struct wlr_egl *egl);


bool wyo_egl_restore_context(struct wlr_egl_context *context);


bool wyo_egl_make_current(struct wlr_egl *egl, struct wlr_egl_context *save_context);

bool wyo_egl_unset_current(struct wlr_egl *egl);

EGLSyncKHR wyo_egl_create_sync(struct wlr_egl *egl, int fence_fd);

void wyo_egl_destroy_sync(struct wlr_egl *egl, EGLSyncKHR sync);

int wyo_egl_dup_fence_fd(struct wlr_egl *egl, EGLSyncKHR sync);

bool wyo_egl_wait_sync(struct wlr_egl *egl, EGLSyncKHR sync);
EGLDisplay wyo_egl_get_display(struct wlr_egl *egl);
EGLContext wyo_egl_get_context(struct wlr_egl *egl);

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <wlr/render/interface.h>
/* GLES2 types, ported in-tree from wlroots 0.20.2 (MIT). */
struct wlr_renderer *wyo_gles2_renderer_create_with_drm_fd(int drm_fd);
struct wlr_render_timer {
	const struct wlr_render_timer_impl *impl;
};
struct wlr_render_timer_impl {
	int (*get_duration_ns)(struct wlr_render_timer *timer);
	void (*destroy)(struct wlr_render_timer *timer);
};
struct wyo_gles2_pixel_format {
	uint32_t drm_format;
	GLint gl_internalformat;
	GLint gl_format, gl_type;
};
struct wyo_gles2_tex_shader {
	GLuint program;
	GLint proj;
	GLint tex_proj;
	GLint tex;
	GLint alpha;
	GLint pos_attrib;
	/* Only used by tex_rgba_ct (input color transform) */
	GLint color_mat;
	GLint ycbcr_mat;
	GLint tf_mode;
	GLint encoding_mode;
	GLint range_params;
	GLint chroma_params;
	GLint premultiplied;
	GLint corner_radius;
	GLint dst_size;
};
struct wyo_gles2_renderer {
	struct wlr_renderer wlr_renderer;

	struct wlr_egl *egl;
	int drm_fd;

	struct wlr_drm_format_set shm_texture_formats;

	const char *exts_str;
	struct {
		bool EXT_read_format_bgra;
		bool KHR_debug;
		bool OES_egl_image_external;
		bool OES_egl_image;
		bool EXT_texture_type_2_10_10_10_REV;
		bool OES_texture_half_float_linear;
		bool EXT_texture_norm16;
		bool EXT_disjoint_timer_query;
	} exts;

	struct {
		PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES;
		PFNGLDEBUGMESSAGECALLBACKKHRPROC glDebugMessageCallbackKHR;
		PFNGLDEBUGMESSAGECONTROLKHRPROC glDebugMessageControlKHR;
		PFNGLPOPDEBUGGROUPKHRPROC glPopDebugGroupKHR;
		PFNGLPUSHDEBUGGROUPKHRPROC glPushDebugGroupKHR;
		PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC glEGLImageTargetRenderbufferStorageOES;
		PFNGLGETGRAPHICSRESETSTATUSKHRPROC glGetGraphicsResetStatusKHR;
		PFNGLGENQUERIESEXTPROC glGenQueriesEXT;
		PFNGLDELETEQUERIESEXTPROC glDeleteQueriesEXT;
		PFNGLQUERYCOUNTEREXTPROC glQueryCounterEXT;
		PFNGLGETQUERYOBJECTIVEXTPROC glGetQueryObjectivEXT;
		PFNGLGETQUERYOBJECTUI64VEXTPROC glGetQueryObjectui64vEXT;
		PFNGLGETINTEGER64VEXTPROC glGetInteger64vEXT;
	} procs;

	struct {
		struct {
			GLuint program;
			GLint proj;
			GLint color;
			GLint corner_radius;
			GLint dst_size;
			GLint inner_inset;
			GLint inner_radius;
			GLint pos_attrib;
		} quad;
		struct wyo_gles2_tex_shader tex_rgba;
		struct wyo_gles2_tex_shader tex_rgbx;
		struct wyo_gles2_tex_shader tex_ext;
		struct wyo_gles2_tex_shader tex_rgba_ct;
		struct wyo_gles2_tex_shader tex_ext_ct;
	} shaders;

	struct wl_list buffers; // wyo_gles2_buffer.link
	struct wl_list textures; // wyo_gles2_texture.link
};

struct wyo_gles2_render_timer {
	struct wlr_render_timer base;
	struct wyo_gles2_renderer *renderer;
	struct timespec cpu_start;
	struct timespec cpu_end;
	GLuint id;
	GLint64 gl_cpu_end;
};

struct wyo_gles2_buffer {
	struct wlr_buffer *buffer;
	struct wyo_gles2_renderer *renderer;
	struct wl_list link; // wyo_gles2_renderer.buffers
	bool external_only;

	EGLImageKHR image;
	GLuint rbo;
	GLuint fbo;
	GLuint tex;

	struct wlr_addon addon;
};

struct wyo_gles2_texture {
	struct wlr_texture wlr_texture;
	struct wyo_gles2_renderer *renderer;
	struct wl_list link; // wyo_gles2_renderer.textures

	GLenum target;

	// If this texture is imported from a buffer, the texture is does not own
	// these states. These cannot be destroyed along with the texture in this
	// case.
	GLuint tex;
	GLuint fbo;

	bool has_alpha;

	uint32_t drm_format; // for mutable textures only, used to interpret upload data
	struct wyo_gles2_buffer *buffer; // for DMA-BUF imports only
};

struct wlr_egl_context {
	EGLDisplay display;
	EGLContext context;
	EGLSurface draw_surface;
	EGLSurface read_surface;
};
struct wyo_gles2_render_pass {
	struct wlr_render_pass base;
	struct wyo_gles2_buffer *buffer;
	float projection_matrix[9];
	struct wlr_egl_context prev_ctx;
	struct wyo_gles2_render_timer *timer;
	struct wlr_drm_syncobj_timeline *signal_timeline;
	uint64_t signal_point;
};

bool is_gles2_pixel_format_supported(const struct wyo_gles2_renderer *renderer,
	const struct wyo_gles2_pixel_format *format);
const struct wyo_gles2_pixel_format *get_gles2_format_from_drm(uint32_t fmt);
const struct wyo_gles2_pixel_format *get_gles2_format_from_gl(
	GLint gl_format, GLint gl_type, bool alpha);
void get_gles2_shm_formats(const struct wyo_gles2_renderer *renderer,
	struct wlr_drm_format_set *out);

GLuint gles2_buffer_get_fbo(struct wyo_gles2_buffer *buffer);

struct wyo_gles2_renderer *gles2_get_renderer(
	struct wlr_renderer *wlr_renderer);
struct wyo_gles2_render_timer *gles2_get_render_timer(
	struct wlr_render_timer *timer);
struct wyo_gles2_texture *gles2_get_texture(
	struct wlr_texture *wlr_texture);
struct wyo_gles2_buffer *gles2_buffer_get_or_create(struct wyo_gles2_renderer *renderer,
	struct wlr_buffer *wlr_buffer);

struct wlr_texture *gles2_texture_from_buffer(struct wlr_renderer *wlr_renderer,
	struct wlr_buffer *buffer);
void gles2_texture_destroy(struct wyo_gles2_texture *texture);

void push_gles2_debug_(struct wyo_gles2_renderer *renderer,
	const char *file, const char *func);
#define push_gles2_debug(renderer) push_gles2_debug_(renderer, _WLR_FILENAME, __func__)
void pop_gles2_debug(struct wyo_gles2_renderer *renderer);

struct wyo_gles2_render_pass *begin_gles2_buffer_pass(struct wyo_gles2_buffer *buffer,
	struct wlr_egl_context *prev_ctx, struct wyo_gles2_render_timer *timer,
	struct wlr_drm_syncobj_timeline *signal_timeline, uint64_t signal_point);
struct wlr_egl *wyo_gles2_renderer_get_egl(struct wlr_renderer *renderer);
GLuint wyo_gles2_renderer_get_buffer_fbo(struct wlr_renderer *renderer, struct wlr_buffer *buffer);
struct wlr_renderer *wyo_gles2_renderer_create(struct wlr_egl *egl);
bool wyo_gles2_renderer_check_ext(struct wlr_renderer *renderer, const char *ext);
struct wyo_gles2_texture_attribs {
	GLenum target;
	GLuint tex;
	bool has_alpha;
};
bool wyo_texture_is_gles2(struct wlr_texture *texture);
bool wyo_render_timer_is_gles2(struct wlr_render_timer *timer);

/* Allocator types, ported in-tree from wlroots 0.20.2 (MIT). */
struct wlr_gbm_buffer {
	struct wlr_buffer base;

	struct wl_list link; // wlr_gbm_allocator.buffers

	struct gbm_bo *gbm_bo; // NULL if the gbm_device has been destroyed
	struct wlr_dmabuf_attributes dmabuf;
};

struct wlr_gbm_allocator {
	struct wlr_allocator base;

	int fd;
	struct gbm_device *gbm_device;

	struct wl_list buffers; // wlr_gbm_buffer.link
};


struct wlr_allocator *wyo_gbm_allocator_create(int drm_fd);


struct wyo_shm_allocator_buffer {
	struct wlr_buffer base;
	struct wlr_shm_attributes shm;
	void *data;
	size_t size;
};

struct wlr_shm_allocator {
	struct wlr_allocator base;
};


struct wlr_allocator *wyo_shm_allocator_create(void);


struct wlr_drm_dumb_buffer {
	struct wlr_buffer base;
	struct wl_list link; // wlr_drm_dumb_allocator.buffers

	int drm_fd; // -1 if the allocator has been destroyed
	struct wlr_dmabuf_attributes dmabuf;

	uint32_t format;
	uint32_t handle;
	uint32_t stride;
	uint32_t width, height;

	uint64_t size;
	void *data;
};

struct wlr_drm_dumb_allocator {
	struct wlr_allocator base;
	struct wl_list buffers; // wlr_drm_dumb_buffer.link
	int drm_fd;
};


struct wlr_allocator *wyo_drm_dumb_allocator_create(int fd);


struct wlr_udmabuf_buffer {
	struct wlr_buffer base;

	size_t size;
	struct wlr_shm_attributes shm;
	struct wlr_dmabuf_attributes dmabuf;
};

struct wlr_udmabuf_allocator {
	struct wlr_allocator base;

	int fd;
};

struct wlr_allocator *wyo_udmabuf_allocator_create(void);
void wyo_allocator_init(struct wlr_allocator *alloc, const struct wlr_allocator_interface *impl, uint32_t buffer_caps);
struct wlr_allocator *wyo_allocator_autocreate(struct wlr_backend *backend, struct wlr_renderer *renderer);
struct wlr_buffer *wyo_allocator_create_buffer(struct wlr_allocator *alloc, int width, int height, const struct wlr_drm_format *format);
bool allocate_shm_file_pair(size_t size, int *rw_fd_ptr, int *ro_fd_ptr);
int allocate_shm_file(size_t size);
struct wlr_shm *wyo_shm_create(struct wl_display *display, uint32_t version, const uint32_t *formats, size_t formats_len);
struct wlr_shm *wyo_shm_create_with_renderer(struct wl_display *display, uint32_t version, struct wlr_renderer *renderer);

#include <pixman.h>
/* Pixman renderer types, ported in-tree from wlroots 0.20.2 (MIT). */
struct wyo_pixman_pixel_format {
	uint32_t drm_format;
	pixman_format_code_t pixman_format;
};

struct wyo_pixman_buffer;

struct wyo_pixman_renderer {
	struct wlr_renderer wlr_renderer;

	struct wl_list buffers; // wyo_pixman_buffer.link
	struct wl_list textures; // wyo_pixman_texture.link

	struct wlr_drm_format_set drm_formats;
};

struct wyo_pixman_buffer {
	struct wlr_buffer *buffer;
	struct wyo_pixman_renderer *renderer;

	pixman_image_t *image;

	struct wl_listener buffer_destroy;
	struct wl_list link; // wyo_pixman_renderer.buffers
};

struct wyo_pixman_texture {
	struct wlr_texture wlr_texture;
	struct wyo_pixman_renderer *renderer;
	struct wl_list link; // wyo_pixman_renderer.textures

	pixman_image_t *image;
	pixman_format_code_t format;
	const struct wlr_pixel_format_info *format_info;

	void *data; // if created via texture_from_pixels
	struct wlr_buffer *buffer; // if created via texture_from_buffer
};

struct wyo_pixman_render_pass {
	struct wlr_render_pass base;
	struct wyo_pixman_buffer *buffer;
};

pixman_format_code_t get_pixman_format_from_drm(uint32_t fmt);
uint32_t get_drm_format_from_pixman(pixman_format_code_t fmt);
const uint32_t *get_pixman_drm_formats(size_t *len);

bool begin_pixman_data_ptr_access(struct wlr_buffer *buffer, pixman_image_t **image_ptr,
	uint32_t flags);

struct wyo_pixman_render_pass *begin_pixman_render_pass(
	struct wyo_pixman_buffer *buffer);
struct wlr_renderer *wyo_pixman_renderer_create(void);

const struct wlr_alpha_modifier_surface_v1_state *wyo_alpha_modifier_v1_get_surface_state(struct wyo_surface *surface);
const struct wlr_color_representation_v1_surface_state *wyo_color_representation_v1_get_surface_state(struct wyo_surface *surface);
const struct wlr_image_description_v1_data *wyo_surface_get_image_description_v1_data(struct wyo_surface *surface);
struct wlr_linux_drm_syncobj_surface_v1_state *wyo_linux_drm_syncobj_v1_get_surface_state(struct wyo_surface *surface);
bool wyo_linux_drm_syncobj_v1_state_add_release_point(struct wlr_linux_drm_syncobj_surface_v1_state *state, struct wlr_drm_syncobj_timeline *timeline, uint64_t point, struct wl_event_loop *loop);
bool wyo_linux_drm_syncobj_v1_state_signal_release_with_buffer(struct wlr_linux_drm_syncobj_surface_v1_state *state, struct wlr_buffer *buffer);
enum wlr_color_named_primaries wyo_color_manager_v1_primaries_to_wlr(enum wp_color_manager_v1_primaries primaries);
enum wlr_color_transfer_function wyo_color_manager_v1_transfer_function_to_wlr(enum wp_color_manager_v1_transfer_function tf);
enum wlr_color_encoding wyo_color_representation_v1_color_encoding_to_wlr(enum wp_color_representation_surface_v1_coefficients wp_val);
enum wlr_color_range wyo_color_representation_v1_color_range_to_wlr(enum wp_color_representation_surface_v1_range wp_val);
void wyo_dmabuf_attributes_finish(struct wlr_dmabuf_attributes *attribs);
bool wyo_dmabuf_attributes_copy(struct wlr_dmabuf_attributes *dst, const struct wlr_dmabuf_attributes *src);
enum wlr_log_importance wyo_log_get_verbosity(void);
#endif
