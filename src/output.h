#ifndef OUTPUT_H
#define OUTPUT_H

#include <wayland-server.h>
struct wlr_buffer_pass_options;
#include "render.h"
#include "xdg-output-unstable-v1-protocol.h"
#include "wlr-gamma-control-unstable-v1-protocol.h"
#include "wlr-output-management-unstable-v1-protocol.h"
#include "layout.h"
#include "animation.h"

struct Server;
struct wlr_buffer;
struct wlr_texture;
struct Workspace;

typedef struct Output {
    struct Server *server;
    struct wyo_output *wyo_output;
    struct wyo_output_layout_output *layout_output;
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
    uint64_t blur_cache_hash;
    uint64_t blur_last_use_ms;
    /* Reusable per-frame scratch (render_direct/render_with_blur):
     * avoids malloc/free of the owned-texture and surface lists on
     * every frame. Freed in render_output_cleanup. */
    struct wlr_texture **frame_textures;
    size_t frame_textures_cap;
    struct wyo_surface **frame_surfaces;
    size_t frame_surfaces_cap;
} Output;

Output *output_create(struct Server *server, struct wyo_output *wyo_output);
void output_destroy(Output *output);
void output_update_geometry(Output *output);
Output *output_at(struct Server *server, double lx, double ly);
Output *output_find_by_name(struct Server *server, const char *name);


struct wyo_xdg_output_v1 {
	struct wyo_xdg_output_manager_v1 *manager;
	struct wl_list resources;
	struct wl_list link;

	struct wyo_output_layout_output *layout_output;

	int32_t x, y;
	int32_t width, height;


		struct wl_listener destroy;
		struct wl_listener description;
	};

struct wyo_xdg_output_manager_v1 {
	struct wl_global *global;
	struct wyo_output_layout *layout;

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
	struct wl_display *display, struct wyo_output_layout *layout);


struct wyo_output;
struct wyo_output_state;

struct wyo_gamma_control_manager_v1 {
	struct wl_global *global;
	struct wl_list controls; // wyo_gamma_control_v1.link

	// Fallback to use when an struct wyo_output doesn't support gamma LUTs.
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
	struct wyo_output *output;
	struct wyo_gamma_control_v1 *control; // may be NULL
};

struct wyo_gamma_control_v1 {
	struct wl_resource *resource;
	struct wyo_output *output;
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
	struct wyo_gamma_control_manager_v1 *manager, struct wyo_output *output);
bool wyo_gamma_control_v1_apply(struct wyo_gamma_control_v1 *gamma_control,
	struct wyo_output_state *output_state);
struct wlr_color_transform *wyo_gamma_control_v1_get_color_transform(
	struct wyo_gamma_control_v1 *gamma_control);
void wyo_gamma_control_v1_send_failed_and_destroy(struct wyo_gamma_control_v1 *gamma_control);


struct wyo_output_manager_v1 {
	struct wl_display *display;
	struct wl_global *global;
	struct wl_list resources; // wl_resource_get_link()

	struct wl_list heads; // wyo_output_head_v1.link
	uint32_t serial;
	bool current_configuration_dirty;

	struct {
		/**
		 * The `apply` and `test` events are emitted when a client requests a
		 * configuration to be applied or tested. The compositor should send
		 * feedback with `wyo_output_configuration_v1_send_succeeded` xor
		 * `wyo_output_configuration_v1_send_failed`.
		 *
		 * The compositor gains ownership over the configuration (passed as the
		 * event data). That is, the compositor is responsible for destroying
		 * the configuration.
		 */
		struct wl_signal apply; // struct wyo_output_configuration_v1
		struct wl_signal test; // struct wyo_output_configuration_v1

		struct wl_signal destroy;
	} events;

	void *data;


		struct wl_listener display_destroy;
	};

struct wyo_output_head_v1_state {
	struct wyo_output *output;

	bool enabled;
	struct wyo_output_mode *mode;
	struct {
		int32_t width, height;
		int32_t refresh;
	} custom_mode;
	int32_t x, y;
	enum wl_output_transform transform;
	float scale;
	bool adaptive_sync_enabled;
};

struct wyo_output_head_v1 {
	struct wyo_output_head_v1_state state;
	struct wyo_output_manager_v1 *manager;
	struct wl_list link; // wyo_output_manager_v1.heads

	struct wl_list resources; // wl_resource_get_link()
	struct wl_list mode_resources; // wl_resource_get_link()


		struct wl_listener output_destroy;
	};

struct wyo_output_configuration_v1 {
	struct wl_list heads; // wyo_output_configuration_head_v1.link

	// client state
	struct wyo_output_manager_v1 *manager;
	uint32_t serial;
	bool finalized; // client has requested to apply the config
	bool finished; // feedback has been sent by the compositor
	struct wl_resource *resource; // can be NULL if destroyed early
};

struct wyo_output_configuration_head_v1 {
	struct wyo_output_head_v1_state state;
	struct wyo_output_configuration_v1 *config;
	struct wl_list link; // wyo_output_configuration_v1.heads

	// client state
	struct wl_resource *resource; // can be NULL if finalized or disabled


		struct wl_listener output_destroy;
	};

/**
 * Create a new output manager. The compositor is responsible for calling
 * wyo_output_manager_v1_set_configuration() whenever the current output
 * configuration changes.
 */
struct wyo_output_manager_v1 *wyo_output_manager_v1_create(
	struct wl_display *display);
/**
 * Updates the output manager's current configuration. This will broadcast any
 * changes to all clients.
 *
 * This function takes ownership over `config`. That is, the compositor must not
 * access the configuration anymore.
 */
void wyo_output_manager_v1_set_configuration(
	struct wyo_output_manager_v1 *manager,
	struct wyo_output_configuration_v1 *config);

/**
 * Create a new, empty output configuration. Compositors should add current head
 * status with wyo_output_configuration_head_v1_create(). They can then call
 * wyo_output_manager_v1_set_configuration().
 */
struct wyo_output_configuration_v1 *wyo_output_configuration_v1_create(void);
void wyo_output_configuration_v1_destroy(
	struct wyo_output_configuration_v1 *config);
/**
 * If the configuration comes from a client request, this sends positive
 * feedback to the client (configuration has been applied).
 */
void wyo_output_configuration_v1_send_succeeded(
	struct wyo_output_configuration_v1 *config);
/**
 * If the configuration comes from a client request, this sends negative
 * feedback to the client (configuration has not been applied).
 */
void wyo_output_configuration_v1_send_failed(
	struct wyo_output_configuration_v1 *config);

/**
 * Create a new configuration head for the given output. This adds the head to
 * the provided output configuration.
 *
 * The configuration head will be pre-filled with data from `output`. The
 * compositor should adjust this data according to its current internal state.
 */
struct wyo_output_configuration_head_v1 *
	wyo_output_configuration_head_v1_create(
	struct wyo_output_configuration_v1 *config, struct wyo_output *output);

/**
 * Apply the head state on the supplied struct wyo_output_state.
 *
 * Compositors can then pass the resulting struct wyo_output_state to
 * wyo_output_commit_state() or wyo_output_test_state().
 *
 * The position needs to be applied manually by the caller.
 */
void wyo_output_head_v1_state_apply(
	const struct wyo_output_head_v1_state *head_state,
	struct wyo_output_state *output_state);

/**
 * Build an array of struct wyo_output_state reflecting the new configuration.
 *
 * The states_len pointer will be populated with the number of elements in the
 * array. The caller is responsible for freeing the array.
 *
 * The returned array can be passed to wlr_backend_test() and
 * wlr_backend_commit().
 */
struct wlr_backend_output_state *wyo_output_configuration_v1_build_state(
	const struct wyo_output_configuration_v1 *config, size_t *states_len);



enum wyo_output_mode_aspect_ratio {
	WYO_OUTPUT_MODE_ASPECT_RATIO_NONE,
	WYO_OUTPUT_MODE_ASPECT_RATIO_4_3,
	WYO_OUTPUT_MODE_ASPECT_RATIO_16_9,
	WYO_OUTPUT_MODE_ASPECT_RATIO_64_27,
	WYO_OUTPUT_MODE_ASPECT_RATIO_256_135,
};

struct wyo_output_mode {
	int32_t width, height;
	int32_t refresh; // mHz
	bool preferred;
	enum wyo_output_mode_aspect_ratio picture_aspect_ratio;
	struct wl_list link;
};

struct wyo_output_cursor {
	struct wyo_output *output;
	double x, y;
	bool enabled;
	bool visible;
	uint32_t width, height;
	struct wlr_fbox src_box;
	enum wl_output_transform transform;
	int32_t hotspot_x, hotspot_y;
	struct wlr_texture *texture;
	bool own_texture;
	struct wlr_drm_syncobj_timeline *wait_timeline;
	uint64_t wait_point;
	struct wl_list link;


		struct wl_listener renderer_destroy;
		struct wlr_color_transform *color_transform;
	};

enum wyo_output_adaptive_sync_status {
	WYO_OUTPUT_ADAPTIVE_SYNC_DISABLED,
	WYO_OUTPUT_ADAPTIVE_SYNC_ENABLED,
};

enum wyo_output_state_field {
	WYO_OUTPUT_STATE_BUFFER = 1 << 0,
	WYO_OUTPUT_STATE_DAMAGE = 1 << 1,
	WYO_OUTPUT_STATE_MODE = 1 << 2,
	WYO_OUTPUT_STATE_ENABLED = 1 << 3,
	WYO_OUTPUT_STATE_SCALE = 1 << 4,
	WYO_OUTPUT_STATE_TRANSFORM = 1 << 5,
	WYO_OUTPUT_STATE_ADAPTIVE_SYNC_ENABLED = 1 << 6,
	WYO_OUTPUT_STATE_RENDER_FORMAT = 1 << 7,
	WYO_OUTPUT_STATE_SUBPIXEL = 1 << 8,
	WYO_OUTPUT_STATE_LAYERS = 1 << 9,
	WYO_OUTPUT_STATE_WAIT_TIMELINE = 1 << 10,
	WYO_OUTPUT_STATE_SIGNAL_TIMELINE = 1 << 11,
	WYO_OUTPUT_STATE_COLOR_TRANSFORM = 1 << 12,
	WYO_OUTPUT_STATE_IMAGE_DESCRIPTION = 1 << 13,
};

enum wyo_output_state_mode_type {
	WYO_OUTPUT_STATE_MODE_FIXED,
	WYO_OUTPUT_STATE_MODE_CUSTOM,
};

/**
 * Colorimetric image description.
 *
 * Carries information about the color encoding used for a struct wlr_buffer.
 *
 * Supported primaries are advertised in wyo_output.supported_primaries.
 * Supported transfer functions are advertised in
 * wyo_output.supported_transfer_functions.
 *
 * mastering_display_primaries, mastering_luminance, max_cll and max_fall are
 * optional. Luminances are given in cd/m².
 */
struct wyo_output_image_description {
	enum wlr_color_named_primaries primaries;
	enum wlr_color_transfer_function transfer_function;

	struct wlr_color_primaries mastering_display_primaries;
	struct {
		double min, max;
	} mastering_luminance;
	double max_cll; // max content light level
	double max_fall; // max frame-average light level
};

/**
 * Holds the double-buffered output state.
 */
#define WYO_OUTPUT_STATE_BACKEND_OPTIONAL (WYO_OUTPUT_STATE_DAMAGE | WYO_OUTPUT_STATE_SCALE | WYO_OUTPUT_STATE_TRANSFORM | WYO_OUTPUT_STATE_RENDER_FORMAT | WYO_OUTPUT_STATE_SUBPIXEL | WYO_OUTPUT_STATE_LAYERS)
struct wyo_output_state {
	uint32_t committed; // enum wyo_output_state_field
	// Set to true to allow output reconfiguration to occur which may result
	// in temporary output disruptions and content misrepresentations.
	bool allow_reconfiguration;
	pixman_region32_t damage; // output-buffer-local coordinates
	bool enabled;
	float scale;
	enum wl_output_transform transform;
	bool adaptive_sync_enabled;
	uint32_t render_format;
	enum wl_output_subpixel subpixel;

	struct wlr_buffer *buffer;
	// Source crop for the buffer.  If all zeros then no crop is applied.
	// As usual with source crop, this is in buffer coordinates.
	// Double-buffered by WYO_OUTPUT_STATE_BUFFER along with `buffer`.
	struct wlr_fbox buffer_src_box;
	// Destination rect to scale the buffer to (after source crop).  If width
	// and height are zero then the buffer is displayed at native size.  The
	// offset is relative to the origin of this output. Double-buffered by
	// WYO_OUTPUT_STATE_BUFFER along with `buffer`.
	struct wlr_box buffer_dst_box;

	/* Request a tearing page-flip. When enabled, this may cause the output to
	 * display a part of the previous buffer and a part of the current buffer at
	 * the same time. The backend may reject the commit if a tearing page-flip
	 * cannot be performed, in which case the caller should fall back to a
	 * regular page-flip at the next wyo_output.frame event. */
	bool tearing_page_flip;

	enum wyo_output_state_mode_type mode_type;
	struct wyo_output_mode *mode;
	struct {
		int32_t width, height;
		int32_t refresh; // mHz, may be zero
	} custom_mode;

	struct wyo_output_layer_state *layers;
	size_t layers_len;

	struct wlr_drm_syncobj_timeline *wait_timeline;
	uint64_t wait_point;
	struct wlr_drm_syncobj_timeline *signal_timeline;
	uint64_t signal_point;

	struct wlr_color_transform *color_transform;

	struct wyo_output_image_description *image_description;
};

struct wyo_output_impl;
struct wlr_render_pass;

/**
 * A compositor output region. This typically corresponds to a monitor that
 * displays part of the compositor space.
 *
 * The `frame` event will be emitted when it is a good time for the compositor
 * to submit a new frame.
 *
 * To render a new frame compositors should call wyo_output_begin_render_pass(),
 * perform rendering on that render pass, and finally call
 * wyo_output_commit_state().
 */
struct wyo_output {
	const struct wyo_output_impl *impl;
	struct wlr_backend *backend;
	struct wl_event_loop *event_loop;

	struct wl_global *global;
	struct wl_list resources;

	char *name;
	char *description; // may be NULL
	char *make, *model, *serial; // may be NULL
	int32_t phys_width, phys_height; // mm
	const struct wlr_color_primaries *default_primaries; // may be NULL

	// Note: some backends may have zero modes
	struct wl_list modes; // wyo_output_mode.link
	struct wyo_output_mode *current_mode;
	int32_t width, height;
	int32_t refresh; // mHz, may be zero

	uint32_t supported_primaries; // bitfield of enum wlr_color_named_primaries
	uint32_t supported_transfer_functions; // bitfield of enum wlr_color_transfer_function

	bool enabled;
	float scale;
	enum wl_output_subpixel subpixel;
	enum wl_output_transform transform;
	enum wyo_output_adaptive_sync_status adaptive_sync_status;
	uint32_t render_format;
	const struct wyo_output_image_description *image_description;

	// Indicates whether making changes to adaptive sync status is supported.
	// If false, changes to adaptive sync status is guaranteed to fail. If
	// true, changes may either succeed or fail.
	bool adaptive_sync_supported;

	bool needs_frame;
	// damage for cursors and fullscreen surface, in output-local coordinates
	bool frame_pending;

	// true for example with VR headsets
	bool non_desktop;

	// Commit sequence number. Incremented on each commit, may overflow.
	uint32_t commit_seq;

	struct {
		// Request to render a frame
		struct wl_signal frame;
		// Emitted when software cursors or backend-specific logic damage the
		// output
		struct wl_signal damage; // struct wyo_output_event_damage
		// Emitted when a new frame needs to be committed (because of
		// backend-specific logic)
		struct wl_signal needs_frame;
		// Emitted right before commit
		struct wl_signal precommit; // struct wyo_output_event_precommit
		// Emitted right after commit
		struct wl_signal commit; // struct wyo_output_event_commit
		// Emitted right after a commit has been presented to the user for
		// enabled outputs
		struct wl_signal present; // struct wyo_output_event_present
		// Emitted after a client bound the wl_output global
		struct wl_signal bind; // struct wyo_output_event_bind
		struct wl_signal description;
		struct wl_signal request_state; // struct wyo_output_event_request_state
		struct wl_signal destroy;
	} events;

	struct wl_event_source *idle_frame;
	struct wl_event_source *idle_done;

	int attach_render_locks; // number of locks forcing rendering

	struct wl_list cursors; // wyo_output_cursor.link
	struct wyo_output_cursor *hardware_cursor;
	struct wlr_swapchain *cursor_swapchain;
	struct wlr_buffer *cursor_front_buffer;
	int software_cursor_locks; // number of locks forcing software cursors

	struct wl_list layers; // wyo_output_layer.link

	struct wlr_allocator *allocator;
	struct wlr_renderer *renderer;
	struct wlr_swapchain *swapchain;

	struct wlr_addon_set addons;

	void *data;


		struct wl_listener display_destroy;
		struct wyo_output_image_description image_description_value;
		struct wlr_color_transform *color_transform;
		struct wlr_color_primaries default_primaries_value;
	};

struct wyo_output_event_damage {
	struct wyo_output *output;
	const pixman_region32_t *damage; // output-buffer-local coordinates
};

struct wyo_output_event_precommit {
	struct wyo_output *output;
	struct timespec when;
	const struct wyo_output_state *state;
};

struct wyo_output_event_commit {
	struct wyo_output *output;
	struct timespec when;
	const struct wyo_output_state *state;
};

enum wyo_output_present_flag {
	// The presentation was synchronized to the "vertical retrace" by the
	// display hardware such that tearing does not happen.
	WYO_OUTPUT_PRESENT_VSYNC = 0x1,
	// The display hardware provided measurements that the hardware driver
	// converted into a presentation timestamp.
	WYO_OUTPUT_PRESENT_HW_CLOCK = 0x2,
	// The display hardware signalled that it started using the new image
	// content.
	WYO_OUTPUT_PRESENT_HW_COMPLETION = 0x4,
	// The presentation of this update was done zero-copy.
	WYO_OUTPUT_PRESENT_ZERO_COPY = 0x8,
};

struct wyo_output_event_present {
	struct wyo_output *output;
	// Frame submission for which this presentation event is for (see
	// wyo_output.commit_seq).
	uint32_t commit_seq;
	// Whether the frame was presented at all.
	bool presented;
	// Time when the content update turned into light the first time.
	struct timespec when;
	// Vertical retrace counter. Zero if unavailable.
	unsigned seq;
	// Prediction of how many nanoseconds after `when` the very next output
	// refresh may occur. Zero if unknown.
	int refresh; // nsec
	uint32_t flags; // enum wyo_output_present_flag
};

struct wyo_output_event_bind {
	struct wyo_output *output;
	struct wl_resource *resource;
};

struct wyo_output_event_request_state {
	struct wyo_output *output;
	const struct wyo_output_state *state;
};

void wyo_output_create_global(struct wyo_output *output, struct wl_display *display);
void wyo_output_destroy_global(struct wyo_output *output);
/**
 * Initialize the output's rendering subsystem with the provided allocator and
 * renderer. After initialization, this function may invoked again to reinitialize
 * the allocator and renderer to different values.
 *
 * Call this function prior to any call to wyo_output_begin_render_pass(),
 * wyo_output_commit_state() or wyo_output_cursor_create().
 *
 * The buffer capabilities of the provided must match the capabilities of the
 * output's backend. Returns false otherwise.
 */
bool wyo_output_init_render(struct wyo_output *output,
	struct wlr_allocator *allocator, struct wlr_renderer *renderer);
/**
 * Returns the preferred mode for this output. If the output doesn't support
 * modes, returns NULL.
 */
struct wyo_output_mode *wyo_output_preferred_mode(struct wyo_output *output);
/**
 * Set the output name.
 *
 * Output names are subject to the following rules:
 *
 * - Each output name must be unique.
 * - The name cannot change after the output has been advertised to clients.
 *
 * For more details, see the protocol documentation for wl_output.name.
 */
void wyo_output_set_name(struct wyo_output *output, const char *name);
void wyo_output_set_description(struct wyo_output *output, const char *desc);
/**
 * Schedule a done event.
 *
 * This is intended to be used by wl_output add-on interfaces.
 */
void wyo_output_schedule_done(struct wyo_output *output);
void wyo_output_destroy(struct wyo_output *output);
/**
 * Computes the transformed output resolution.
 */
void wyo_output_transformed_resolution(struct wyo_output *output,
	int *width, int *height);
/**
 * Computes the transformed and scaled output resolution.
 */
void wyo_output_effective_resolution(struct wyo_output *output,
	int *width, int *height);
/**
 * Test whether this output state would be accepted by the backend. If this
 * function returns true, wyo_output_commit_state() will only fail due to a
 * runtime error. This function does not change the current state of the
 * output.
 */
bool wyo_output_test_state(struct wyo_output *output,
	const struct wyo_output_state *state);
/**
 * Attempts to apply the state to this output. This function may fail for any
 * reason and return false. If failed, none of the state would have been applied,
 * this function is atomic. If the commit succeeded, true is returned.
 *
 * Note: wyo_output_state_finish() would typically be called after the state
 * has been committed.
 */
bool wyo_output_commit_state(struct wyo_output *output,
	const struct wyo_output_state *state);
/**
 * Manually schedules a `frame` event. If a `frame` event is already pending,
 * it is a no-op.
 */
void wyo_output_schedule_frame(struct wyo_output *output);
/**
 * Returns the maximum length of each gamma ramp, or 0 if unsupported.
 */
size_t wyo_output_get_gamma_size(struct wyo_output *output);
/**
 * Returns the wyo_output matching the provided wl_output resource. If the
 * resource isn't a wl_output, it aborts. If the resource is inert (because the
 * wyo_output has been destroyed), NULL is returned.
 */
struct wyo_output *wyo_output_from_resource(struct wl_resource *resource);
struct wlr_screencopy_manager_v1 *wyo_screencopy_manager_v1_create(struct wl_display *display);
void wyo_image_capture_create(struct wl_display *display);
/**
 * Locks the output to only use rendering instead of direct scan-out. This is
 * useful if direct scan-out needs to be temporarily disabled (e.g. during
 * screen capture). There must be as many unlocks as there have been locks to
 * restore the original state. There should never be an unlock before a lock.
 */
void wyo_output_lock_attach_render(struct wyo_output *output, bool lock);
/**
 * Locks the output to only use software cursors instead of hardware cursors.
 * This is useful if hardware cursors need to be temporarily disabled (e.g.
 * during screen capture). There must be as many unlocks as there have been
 * locks to restore the original state. There should never be an unlock before
 * a lock.
 */
void wyo_output_lock_software_cursors(struct wyo_output *output, bool lock);
/**
 * Render software cursors. The damage is in buffer-local coordinate space.
 *
 * This is a utility function that can be called when compositors render.
 */
void wyo_output_add_software_cursors_to_render_pass(struct wyo_output *output,
	struct wlr_render_pass *render_pass, const pixman_region32_t *damage);
/**
 * Get the set of DRM formats suitable for the primary buffer, assuming a
 * buffer with the specified capabilities.
 *
 * NULL is returned if the backend doesn't have any format constraint, ie. all
 * formats are supported. An empty set is returned if the backend doesn't
 * support any format.
 */
const struct wlr_drm_format_set *wyo_output_get_primary_formats(
	struct wyo_output *output, uint32_t buffer_caps);
/**
 * Check whether direct scan-out is allowed on the output.
 *
 * Direct scan-out is typically disallowed when there are software cursors or
 * during screen capture.
 */
bool wyo_output_is_direct_scanout_allowed(struct wyo_output *output);


struct wyo_output_cursor *wyo_output_cursor_create(struct wyo_output *output);
bool wyo_output_cursor_set_buffer(struct wyo_output_cursor *cursor,
	struct wlr_buffer *buffer, int32_t hotspot_x, int32_t hotspot_y);
bool wyo_output_cursor_move(struct wyo_output_cursor *cursor,
	double x, double y);
void wyo_output_cursor_destroy(struct wyo_output_cursor *cursor);

/**
 * Initialize an output state.
 */
void wyo_output_state_init(struct wyo_output_state *state);
/**
 * Releases all resources associated with an output state.
 */
void wyo_output_state_finish(struct wyo_output_state *state);
/**
 * Enables or disables an output. A disabled output is turned off and doesn't
 * emit `frame` events.
 *
 * This state will be applied once wyo_output_commit_state() is called.
 */
void wyo_output_state_set_enabled(struct wyo_output_state *state,
	bool enabled);
/**
 * Sets the output mode of an output. An output mode will specify the resolution
 * and refresh rate, among other things.
 *
 * This state will be applied once wyo_output_commit_state() is called.
 */
void wyo_output_state_set_mode(struct wyo_output_state *state,
	struct wyo_output_mode *mode);
/**
 * Sets a custom output mode for an output. See wyo_output_state_set_mode()
 * for details.
 *
 * When the output advertises fixed modes, custom modes are not guaranteed to
 * work correctly, they may result in visual artifacts. If a suitable fixed mode
 * is available, compositors should prefer it and use wyo_output_state_set_mode()
 * instead of custom modes.
 *
 * Setting `refresh` to zero lets the backend pick a preferred value. The
 * output needs to be enabled.
 *
 * This state will be applied once wyo_output_commit_state() is called.
 */
void wyo_output_state_set_custom_mode(struct wyo_output_state *state,
	int32_t width, int32_t height, int32_t refresh);
/**
 * Sets the scale of an output. The scale is used to increase the size of UI
 * elements to aid users who use high DPI outputs.
 *
 * This state will be applied once wyo_output_commit_state() is called.
 */
void wyo_output_state_set_scale(struct wyo_output_state *state, float scale);
/**
 * Sets the transform of an output. The transform is used to rotate or flip
 * the contents of the screen.
 *
 * This state will be applied once wyo_output_commit_state() is called.
 */
void wyo_output_state_set_transform(struct wyo_output_state *state,
	enum wl_output_transform transform);
/**
 * Enables or disable adaptive sync for an output (ie. variable refresh rate).
 * Compositors can inspect `wyo_output.adaptive_sync_status` to query the
 * effective status. Backends that don't support adaptive sync will reject the
 * output commit.
 *
 * This state will be applied once wyo_output_commit_state() is called.
 */
void wyo_output_state_set_adaptive_sync_enabled(struct wyo_output_state *state,
	bool enabled);
/**
 * Sets the render format for an output.
 *
 * The default value is DRM_FORMAT_XRGB8888.
 *
 * While high bit depth render formats are necessary for a monitor to receive
 * useful high bit data, they do not guarantee it; a DRM_FORMAT_XBGR2101010
 * buffer will only lead to sending 10-bpc image data to the monitor if
 * hardware and software permit this.
 *
 * This only affects the format of the output buffer used when rendering using
 * the output's own swapchain as with wyo_output_begin_render_pass(). It has no
 * impact on the cursor buffer format, or on the formats supported for direct
 * scan-out (see also wyo_output_state_set_buffer()).
 *
 * This state will be applied once wyo_output_commit_state() is called.
 */
void wyo_output_state_set_render_format(struct wyo_output_state *state,
	uint32_t format);
/**
 * Sets the subpixel layout hint for an output. Note that this is only a hint
 * and may be ignored. The default value depends on the backend.
 *
 * This state will be applied once wyo_output_commit_state() is called.
 */
void wyo_output_state_set_subpixel(struct wyo_output_state *state,
	enum wl_output_subpixel subpixel);
/**
 * Sets the buffer for an output. The buffer contains the contents of the
 * screen. If the compositor wishes to present a new frame, they must commit
 * with a buffer.
 *
 * This state will be applied once wyo_output_commit_state() is called.
 */
void wyo_output_state_set_buffer(struct wyo_output_state *state,
	struct wlr_buffer *buffer);
/**
 * Sets the damage region for an output. This is used as a hint to the backend
 * and can be used to reduce power consumption or increase performance on some
 * devices.
 *
 * This should be called in along with wyo_output_state_set_buffer().
 * This state will be applied once wyo_output_commit_state() is called.
 */
void wyo_output_state_set_damage(struct wyo_output_state *state,
	const pixman_region32_t *damage);
/**
 * Set the output layers for an output. Output layers are used to try and take
 * advantage of backend features that may reduce the amount of things that
 * need to be composited.
 *
 * The array must be kept valid by the caller until wyo_output_state_finish()
 * and all copies of the state have been finished as well.
 * This state will be applied once wyo_output_commit_state() is called.
 */
void wyo_output_state_set_layers(struct wyo_output_state *state,
	struct wyo_output_layer_state *layers, size_t layers_len);
/**
 * Set a timeline point to wait on before displaying the next frame.
 *
 * Committing a wait timeline point without a buffer is invalid.
 *
 * There is only a single wait timeline point, waiting for multiple timeline
 * points is unsupported.
 *
 * Support for this feature is advertised by the timeline field in
 * struct wyo_output.
 */
void wyo_output_state_set_wait_timeline(struct wyo_output_state *state,
	struct wlr_drm_syncobj_timeline *timeline, uint64_t src_point);
/**
 * Set a timeline point to be signalled when the frame is no longer being used
 * by the backend.
 *
 * Committing a signal timeline point without a buffer is invalid.
 *
 * There is only a single signal timeline point, signalling multiple timeline
 * points is unsupported.
 *
 * Support for this feature is advertised by the timeline field in
 * struct wyo_output.
 */
void wyo_output_state_set_signal_timeline(struct wyo_output_state *state,
	struct wlr_drm_syncobj_timeline *timeline, uint64_t dst_point);
/**
 * Set the color transform for an output.
 *
 * The color transform is applied after blending output layers.
 */
void wyo_output_state_set_color_transform(struct wyo_output_state *state,
	struct wlr_color_transform *tr);

/**
 * Set the colorimetry image description.
 */
bool wyo_output_state_set_image_description(struct wyo_output_state *state,
	const struct wyo_output_image_description *image_desc);

/**
 * Copies the output state from src to dst. It is safe to then
 * wyo_output_state_finish() src and have dst still be valid.
 *
 * Note: The lifetime of the output layers inside the state are not managed. It
 * is the responsibility of the constructor of the output layers to make sure
 * they remain valid for the output state and all copies made.
 */
bool wyo_output_state_copy(struct wyo_output_state *dst,
	const struct wyo_output_state *src);


/**
 * Re-configure the swapchain as required for the output's primary buffer.
 *
 * If a NULL swapchain is passed in, a new swapchain is allocated. If the
 * swapchain is already suitable for the output's primary buffer, this function
 * is a no-op.
 *
 * The state describes the output changes the swapchain's buffers will be
 * committed with. A NULL state indicates no change.
 */
bool wyo_output_configure_primary_swapchain(struct wyo_output *output,
	const struct wyo_output_state *state, struct wlr_swapchain **swapchain);
/**
 * Begin a render pass on this output.
 *
 * Compositors can call this function to begin rendering. After the render pass
 * has been submitted, they should call wyo_output_commit_state() to submit the
 * new frame.
 *
 * On error, NULL is returned. Creating a render pass on a disabled output is
 * an error.
 *
 * The state describes the output changes the rendered frame will be
 * committed with. A NULL state indicates no change.
 *
 * If non-NULL, buffer_age is set to the drawing buffer age in number of
 * frames or -1 if unknown. This is useful for damage tracking.
 */
struct wlr_render_pass *wyo_output_begin_render_pass(struct wyo_output *output,
	struct wyo_output_state *state, struct wlr_buffer_pass_options *render_options);


struct wlr_box;

/**
 * Helper to arrange outputs in a 2D coordinate space. The output effective
 * resolution is used, see wyo_output_effective_resolution().
 *
 * Outputs added to the output layout are automatically exposed to clients (see
 * wyo_output_create_global()). They are no longer exposed when removed from the
 * layout.
 */
struct wyo_output_layout {
	struct wl_list outputs;
	struct wl_display *display;

	struct {
		struct wl_signal add; // struct wyo_output_layout_output
		struct wl_signal change;
		struct wl_signal destroy;
	} events;

	void *data;


		struct wl_listener display_destroy;
	};

struct wyo_output_layout_output {
	struct wyo_output_layout *layout;

	struct wyo_output *output;

	int x, y;
	struct wl_list link;

	bool auto_configured;

	struct {
		struct wl_signal destroy;
	} events;


		struct wlr_addon addon;

		struct wl_listener commit;
	};

struct wyo_output_layout *wyo_output_layout_create(struct wl_display *display);

void wyo_output_layout_destroy(struct wyo_output_layout *layout);

/**
 * Get the output layout for the specified output. Returns NULL if no output
 * matches.
 */
struct wyo_output_layout_output *wyo_output_layout_get(
	struct wyo_output_layout *layout, struct wyo_output *reference);

/**
 * Get the output at the specified layout coordinates. Returns NULL if no
 * output matches the coordinates.
 */
struct wyo_output *wyo_output_layout_output_at(
	struct wyo_output_layout *layout, double lx, double ly);

/**
 * Add the output to the layout at the specified coordinates. If the output is
 * already a part of the output layout, it will become manually configured and
 * will be moved to the specified coordinates.
 *
 * Returns the output's output layout, or NULL on error.
 */
struct wyo_output_layout_output *wyo_output_layout_add(struct wyo_output_layout *layout,
	struct wyo_output *output, int lx, int ly);

/**
 * Add the output to the layout as automatically configured. This will place
 * the output in a sensible location in the layout. The coordinates of
 * the output in the layout will be adjusted dynamically when the layout
 * changes. If the output is already a part of the layout, it will become
 * automatically configured.
 *
 * Returns the output's output layout, or NULL on error.
 */
struct wyo_output_layout_output *wyo_output_layout_add_auto(struct wyo_output_layout *layout,
	struct wyo_output *output);

/**
 * Remove the output from the layout. If the output is already not a part of
 * the layout, this function is a no-op.
 */
void wyo_output_layout_remove(struct wyo_output_layout *layout,
	struct wyo_output *output);

/**
 * Given x and y in layout coordinates, adjusts them to local output
 * coordinates relative to the given reference output.
 */
void wyo_output_layout_output_coords(struct wyo_output_layout *layout,
	struct wyo_output *reference, double *lx, double *ly);

bool wyo_output_layout_contains_point(struct wyo_output_layout *layout,
	struct wyo_output *reference, int lx, int ly);

bool wyo_output_layout_intersects(struct wyo_output_layout *layout,
	struct wyo_output *reference, const struct wlr_box *target_lbox);

/**
 * Get the closest point on this layout from the given point from the reference
 * output. If reference is NULL, gets the closest point from the entire layout.
 * If the layout is empty, the result is the given point itself.
 */
void wyo_output_layout_closest_point(struct wyo_output_layout *layout,
	struct wyo_output *reference, double lx, double ly,
	double *dest_lx, double *dest_ly);

/**
 * Get the box of the layout for the given reference output in layout
 * coordinates. If `reference` is NULL, the box will be for the extents of the
 * entire layout. If the output isn't in the layout, the box will be empty.
 */
void wyo_output_layout_get_box(struct wyo_output_layout *layout,
	struct wyo_output *reference, struct wlr_box *dest_box);

/**
 * Get the output closest to the center of the layout extents.
 */
struct wyo_output *wyo_output_layout_get_center_output(
	struct wyo_output_layout *layout);

enum wlr_direction {
	WLR_DIRECTION_UP = 1 << 0,
	WLR_DIRECTION_DOWN = 1 << 1,
	WLR_DIRECTION_LEFT = 1 << 2,
	WLR_DIRECTION_RIGHT = 1 << 3,
};

/**
 * Get the closest adjacent output to the reference output from the reference
 * point in the given direction.
 */
struct wyo_output *wyo_output_layout_adjacent_output(
	struct wyo_output_layout *layout, enum wlr_direction direction,
	struct wyo_output *reference, double ref_lx, double ref_ly);
struct wyo_output *wyo_output_layout_farthest_output(
	struct wyo_output_layout *layout, enum wlr_direction direction,
	struct wyo_output *reference, double ref_lx, double ref_ly);


struct wlr_input_device;
struct wlr_surface;
struct wlr_xcursor_manager;

/**
 * wyo_cursor implements the behavior of the "cursor", that is, the image on the
 * screen typically moved about with a mouse or so. It provides tracking for
 * this in global coordinates, and integrates with struct wyo_output,
 * struct wyo_output_layout, and struct wlr_input_device. You can use it to
 * abstract multiple input devices over a single cursor, constrain cursor
 * movement to the usable area of a struct wyo_output_layout and communicate
 * position updates to the hardware cursor, constrain specific input devices to
 * specific outputs or regions of the screen, and so on.
 */

struct wlr_box;
struct wyo_cursor_state;

struct wyo_cursor {
	struct wyo_cursor_state *state;
	double x, y;

	/**
	 * The interpretation of these signals is the responsibility of the
	 * compositor, but some helpers are provided for your benefit. If you
	 * receive a relative motion event, for example, you may want to call
	 * wyo_cursor_move(). If you receive an absolute event, call
	 * wyo_cursor_warp_absolute(). If you pass an input device into these
	 * functions, it will apply the region/output constraints associated with
	 * that device to the resulting cursor motion. If an output layout is
	 * attached, these functions will constrain the resulting cursor motion to
	 * within the usable space of the output layout.
	 *
	 * Re-broadcasting these signals to, for example, a struct wlr_seat, is also
	 * your responsibility.
	 */
	struct {
		struct wl_signal motion; // struct wlr_pointer_motion_event
		struct wl_signal motion_absolute; // struct wlr_pointer_motion_absolute_event
		struct wl_signal button; // struct wlr_pointer_button_event
		struct wl_signal axis; // struct wlr_pointer_axis_event
		struct wl_signal frame;
		struct wl_signal swipe_begin; // struct wlr_pointer_swipe_begin_event
		struct wl_signal swipe_update; // struct wlr_pointer_swipe_update_event
		struct wl_signal swipe_end; // struct wlr_pointer_swipe_end_event
		struct wl_signal pinch_begin; // struct wlr_pointer_pinch_begin_event
		struct wl_signal pinch_update; // struct wlr_pointer_pinch_update_event
		struct wl_signal pinch_end; // struct wlr_pointer_pinch_end_event
		struct wl_signal hold_begin; // struct wlr_pointer_hold_begin_event
		struct wl_signal hold_end; // struct wlr_pointer_hold_end_event

		struct wl_signal touch_up; // struct wlr_touch_up_event
		struct wl_signal touch_down; // struct wlr_touch_down_event
		struct wl_signal touch_motion; // struct wlr_touch_motion_event
		struct wl_signal touch_cancel; // struct wlr_touch_cancel_event
		struct wl_signal touch_frame;

		struct wl_signal tablet_tool_axis; // struct wlr_tablet_tool_axis_event
		struct wl_signal tablet_tool_proximity; // struct wlr_tablet_tool_proximity_event
		struct wl_signal tablet_tool_tip; // struct wlr_tablet_tool_tip_event
		struct wl_signal tablet_tool_button; // struct wlr_tablet_tool_button_event
	} events;

	void *data;
};

struct wyo_cursor *wyo_cursor_create(void);

void wyo_cursor_destroy(struct wyo_cursor *cur);

/**
 * Warp the cursor to the given x and y in layout coordinates. If x and y are
 * out of the layout boundaries or constraints, no warp will happen.
 *
 * `dev` may be passed to respect device mapping constraints. If `dev` is NULL,
 * device mapping constraints will be ignored.
 *
 * Returns true when the cursor warp was successful.
 */
bool wyo_cursor_warp(struct wyo_cursor *cur, struct wlr_input_device *dev,
	double lx, double ly);

/**
 * Convert absolute 0..1 coordinates to layout coordinates.
 *
 * `dev` may be passed to respect device mapping constraints. If `dev` is NULL,
 * device mapping constraints will be ignored.
 */
void wyo_cursor_absolute_to_layout_coords(struct wyo_cursor *cur,
	struct wlr_input_device *dev, double x, double y, double *lx, double *ly);


/**
 * Warp the cursor to the given x and y coordinates. If the given point is out
 * of the layout boundaries or constraints, the closest point will be used.
 * If one coordinate is NAN, it will be ignored.
 *
 * `dev` may be passed to respect device mapping constraints. If `dev` is NULL,
 * device mapping constraints will be ignored.
 */
void wyo_cursor_warp_closest(struct wyo_cursor *cur,
	struct wlr_input_device *dev, double x, double y);

/**
 * Warp the cursor to the given x and y in absolute 0..1 coordinates. If the
 * given point is out of the layout boundaries or constraints, the closest point
 * will be used. If one coordinate is NAN, it will be ignored.
 *
 * `dev` may be passed to respect device mapping constraints. If `dev` is NULL,
 * device mapping constraints will be ignored.
 */
void wyo_cursor_warp_absolute(struct wyo_cursor *cur,
	struct wlr_input_device *dev, double x, double y);

/**
 * Move the cursor in the direction of the given x and y layout coordinates. If
 * one coordinate is NAN, it will be ignored.
 *
 * `dev` may be passed to respect device mapping constraints. If `dev` is NULL,
 * device mapping constraints will be ignored.
 */
void wyo_cursor_move(struct wyo_cursor *cur, struct wlr_input_device *dev,
	double delta_x, double delta_y);

/**
 * Set the cursor buffer.
 *
 * The buffer is used on all outputs and is scaled accordingly. The hotspot is
 * expressed in logical coordinates. A NULL buffer hides the cursor.
 */
void wyo_cursor_set_buffer(struct wyo_cursor *cur, struct wlr_buffer *buffer,
	int32_t hotspot_x, int32_t hotspot_y, float scale);

/**
 * Hide the cursor image.
 */
void wyo_cursor_unset_image(struct wyo_cursor *cur);

/**
 * Set the cursor image from an XCursor theme.
 *
 * The image will be loaded from the struct wlr_xcursor_manager.
 */
void wyo_cursor_set_xcursor(struct wyo_cursor *cur,
	struct wlr_xcursor_manager *manager, const char *name);

/**
 * Set the cursor surface. The surface can be committed to update the cursor
 * image. The surface position is subtracted from the hotspot. A NULL surface
 * commit hides the cursor.
 */
void wyo_cursor_set_surface(struct wyo_cursor *cur, struct wlr_surface *surface,
	int32_t hotspot_x, int32_t hotspot_y);

/**
 * Attaches this input device to this cursor. The input device must be one of:
 *
 * - WLR_INPUT_DEVICE_POINTER
 * - WLR_INPUT_DEVICE_TOUCH
 * - WLR_INPUT_DEVICE_TABLET
 */
void wyo_cursor_attach_input_device(struct wyo_cursor *cur,
		struct wlr_input_device *dev);

void wyo_cursor_detach_input_device(struct wyo_cursor *cur,
		struct wlr_input_device *dev);
/**
 * Uses the given layout to establish the boundaries and movement semantics of
 * this cursor. Cursors without an output layout allow infinite movement in any
 * direction and do not support absolute input events.
 */
void wyo_cursor_attach_output_layout(struct wyo_cursor *cur,
	struct wyo_output_layout *l);

/**
 * Attaches this cursor to the given output, which must be among the outputs in
 * the current output_layout for this cursor. This call is invalid for a cursor
 * without an associated output layout.
 */
void wyo_cursor_map_to_output(struct wyo_cursor *cur,
	struct wyo_output *output);

/**
 * Maps all input from a specific input device to a given output. The input
 * device must be attached to this cursor and the output must be among the
 * outputs in the attached output layout.
 */
void wyo_cursor_map_input_to_output(struct wyo_cursor *cur,
	struct wlr_input_device *dev, struct wyo_output *output);

/**
 * Maps this cursor to an arbitrary region on the associated
 * struct wyo_output_layout.
 */
void wyo_cursor_map_to_region(struct wyo_cursor *cur, const struct wlr_box *box);

/**
 * Maps inputs from this input device to an arbitrary region on the associated
 * struct wyo_output_layout.
 */
void wyo_cursor_map_input_to_region(struct wyo_cursor *cur,
	struct wlr_input_device *dev, const struct wlr_box *box);


/**
 * An output layer.
 *
 * Output layers are displayed between the output primary buffer (see
 * wyo_output_attach_buffer()) and the cursor buffer. They can offload some
 * rendering work to the backend.
 *
 * To configure output layers, callers should call wyo_output_layer_create() to
 * create layers, attach struct wyo_output_layer_state onto
 * struct wyo_output_state via wyo_output_state_set_layers() to describe their new
 * state, and commit the output via wyo_output_commit_state().
 *
 * Backends may have arbitrary limitations when it comes to displaying output
 * layers. Backends indicate whether or not a layer can be displayed via
 * wyo_output_layer_state.accepted after wyo_output_test_state() or
 * wyo_output_commit_state() is called. Compositors using the output layers API
 * directly are expected to setup layers, call wyo_output_test_state(), paint
 * the layers that the backend rejected with the renderer, then call
 * wyo_output_commit_state().
 *
 * Callers are responsible for disabling output layers when they need the full
 * output contents to be composited onto a single buffer, e.g. during screen
 * capture.
 *
 * Callers must always include the state for all layers on output test/commit.
 */
struct wyo_output_layer {
	struct wl_list link; // wyo_output.layers
	struct wlr_addon_set addons;

	struct {
		struct wl_signal feedback; // struct wyo_output_layer_feedback_event
	} events;

	void *data;


		struct wlr_fbox src_box;
		struct wlr_box dst_box;
	};

/**
 * State for an output layer.
 */
struct wyo_output_layer_state {
	struct wyo_output_layer *layer;

	// Buffer to display, or NULL to disable the layer
	struct wlr_buffer *buffer;
	// Source box, leave empty to use the whole buffer
	struct wlr_fbox src_box;
	// Destination box in output-buffer-local coordinates
	struct wlr_box dst_box;
	// Damaged region since last commit in buffer-local coordinates. Leave NULL
	// to damage the whole buffer.
	const pixman_region32_t *damage;

	// Populated by the backend after wyo_output_test_state() and
	// wyo_output_commit_state(), indicates whether the backend has acknowledged
	// and will take care of displaying the layer
	bool accepted;
};

/**
 * Feedback for an output layer.
 *
 * After an output commit, if the backend is not able to display a layer, it
 * can send feedback events. These events can be used to re-allocate the
 * layer's buffers so that they have a higher chance to get displayed.
 */
struct wyo_output_layer_feedback_event {
	dev_t target_device;
	const struct wlr_drm_format_set *formats;
};

/**
 * Create a new output layer.
 */
struct wyo_output_layer *wyo_output_layer_create(struct wyo_output *output);

/**
 * Destroy an output layer.
 */
void wyo_output_layer_destroy(struct wyo_output_layer *layer);

enum wl_output_transform wyo_output_transform_invert(enum wl_output_transform tr);
enum wl_output_transform wyo_output_transform_compose(enum wl_output_transform tr_a, enum wl_output_transform tr_b);
void wyo_output_transform_coords(enum wl_output_transform tr, int *x, int *y);

/* Output backend interface and private helpers, ported in-tree from wlroots 0.20.2 (MIT). */
struct wyo_output_cursor_size {
	int width, height;
};

/**
 * A backend implementation of struct wyo_output.
 *
 * The commit function is mandatory. Other functions are optional.
 */
struct wyo_output_impl {
	/**
	 * Set the output cursor plane image.
	 *
	 * If buffer is NULL, the cursor should be hidden.
	 *
	 * The hotspot indicates the offset that needs to be applied to the
	 * top-left corner of the image to match the cursor position. In other
	 * words, the image should be displayed at (x - hotspot_x, y - hotspot_y).
	 * The hotspot is given in the buffer's coordinate space.
	 */
	bool (*set_cursor)(struct wyo_output *output, struct wlr_buffer *buffer,
		int hotspot_x, int hotspot_y);
	/**
	 * Set the output cursor plane position.
	 *
	 * The position is relative to the cursor hotspot, see set_cursor.
	 */
	bool (*move_cursor)(struct wyo_output *output, int x, int y);
	/**
	 * Cleanup backend-specific resources tied to the output.
	 */
	void (*destroy)(struct wyo_output *output);
	/**
	 * Check that the supplied output state is a valid configuration.
	 *
	 * If this function returns true, commit can only fail due to a runtime
	 * error.
	 */
	bool (*test)(struct wyo_output *output, const struct wyo_output_state *state);
	/**
	 * Commit the supplied output state.
	 *
	 * If a buffer has been attached, a frame event is scheduled.
	 */
	bool (*commit)(struct wyo_output *output, const struct wyo_output_state *state);
	/**
	 * Get the maximum number of gamma LUT elements for each channel.
	 *
	 * Zero can be returned if the output doesn't support gamma LUTs.
	 */
	size_t (*get_gamma_size)(struct wyo_output *output);
	/**
	 * Get the list of formats suitable for the cursor, assuming a buffer with
	 * the specified capabilities.
	 *
	 * If unimplemented, the cursor buffer has no format constraint. If NULL is
	 * returned, no format is suitable.
	 */
	const struct wlr_drm_format_set *(*get_cursor_formats)(
		struct wyo_output *output, uint32_t buffer_caps);
	/**
	 * Get the list of sizes suitable for the cursor buffer. Attempts to use a
	 * different size for the cursor may fail.
	 */
	const struct wyo_output_cursor_size *(*get_cursor_sizes)(struct wyo_output *output,
		size_t *len);
	/**
	 * Get the list of DRM formats suitable for the primary buffer,
	 * assuming a buffer with the specified capabilities.
	 *
	 * If unimplemented, the primary buffer has no format constraint. If NULL
	 * is returned, no format is suitable.
	 */
	const struct wlr_drm_format_set *(*get_primary_formats)(
		struct wyo_output *output, uint32_t buffer_caps);
};

/**
 * Initialize a new output.
 */
void wyo_output_init(struct wyo_output *output, struct wlr_backend *backend,
	const struct wyo_output_impl *impl, struct wl_event_loop *event_loop,
	const struct wyo_output_state *state);
/**
 * Emit the destroy event and clean up common output state.
 */
void wyo_output_finish(struct wyo_output *output);
/**
 * Notify compositors that they need to submit a new frame in order to apply
 * output changes.
 */
void wyo_output_update_needs_frame(struct wyo_output *output);
/**
 * Send a frame event.
 *
 * See wyo_output.events.frame.
 */
void wyo_output_send_frame(struct wyo_output *output);
/**
 * Send a present event.
 *
 * See wyo_output.events.present.
 */
void wyo_output_send_present(struct wyo_output *output,
	struct wyo_output_event_present *event);
/**
 * Request the compositor to apply new state.
 */
void wyo_output_send_request_state(struct wyo_output *output,
	const struct wyo_output_state *state);


void output_pending_resolution(struct wyo_output *output,
	const struct wyo_output_state *state, int *width, int *height);
bool output_pending_enabled(struct wyo_output *output,
	const struct wyo_output_state *state);
const struct wyo_output_image_description *output_pending_image_description(
	struct wyo_output *output, const struct wyo_output_state *state);

bool output_pick_format(struct wyo_output *output,
	const struct wlr_drm_format_set *display_formats,
	struct wlr_drm_format *format, uint32_t fmt);
bool output_ensure_buffer(struct wyo_output *output,
	struct wyo_output_state *state, bool *new_back_buffer);

bool output_cursor_set_texture(struct wyo_output_cursor *cursor,
	struct wlr_texture *texture, bool own_texture, const struct wlr_fbox *src_box,
	int dst_width, int dst_height, enum wl_output_transform transform,
	int32_t hotspot_x, int32_t hotspot_y, struct wlr_drm_syncobj_timeline *wait_timeline,
	uint64_t wait_point);
bool output_cursor_refresh_color_transform(struct wyo_output_cursor *cursor,
	const struct wyo_output_image_description *img_desc);

void output_defer_present(struct wyo_output *output, struct wyo_output_event_present event);

bool output_prepare_commit(struct wyo_output *output, const struct wyo_output_state *state);
void output_apply_commit(struct wyo_output *output, const struct wyo_output_state *state);
void output_send_commit_event(struct wyo_output *output, const struct wyo_output_state *state);

void output_state_get_buffer_src_box(const struct wyo_output_state *state,
	struct wlr_fbox *out);
void output_state_get_buffer_dst_box(const struct wyo_output_state *state,
	struct wlr_box *out);
void wyo_global_destroy_safe(struct wl_global *global);
bool wyo_output_env_parse_bool(const char *option);
#endif
