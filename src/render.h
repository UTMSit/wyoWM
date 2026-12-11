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
void wyo_scene_buffer_set_filter_mode(struct wyo_scene_buffer *scene_buffer, enum wlr_scale_filter_mode filter_mode);
void wyo_scene_buffer_send_frame_done(struct wyo_scene_buffer *scene_buffer, struct wyo_scene_frame_done_event *event);
struct wyo_scene_output *wyo_scene_output_create(struct wyo_scene *scene, struct wyo_output *output);
void wyo_scene_output_destroy(struct wyo_scene_output *scene_output);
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


#endif
