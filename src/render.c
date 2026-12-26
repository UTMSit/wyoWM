#define _GNU_SOURCE 1
#include "render.h"
#include "single-pixel-buffer-v1-protocol.h"
#include <xf86drm.h>
#include <wlr/render/interface.h>
#include <gbm.h>
#include <xf86drmMode.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_shm.h>
#include <wlr/config.h>
#include <errno.h>
#include <unistd.h>
#include <linux/sync_file.h>
#define HAVE_LINUX_SYNC_FILE 1
#include <lcms2.h>
#include "view.h"
#include "output.h"
#include "server.h"
#include "blur.h"
#include <assert.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>
#include <time.h>
#include <math.h>
#include <string.h>
#include <strings.h>
#include <pixman.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/render/pass.h>
#include <wlr/render/gles2.h>
#include <wlr/render/egl.h>
#include "render.h"
#include "layer.h"
#include <wlr/util/box.h>
#include <wlr/util/region.h>
#include <wlr/util/transform.h>
#include <wlr/backend.h>
#include <wlr/render/drm_syncobj.h>
#include <wlr/render/swapchain.h>
#include <wlr/types/wlr_alpha_modifier_v1.h>
#include <wlr/types/wlr_color_management_v1.h>
#include <wlr/types/wlr_color_representation_v1.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_viewporter.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <drm_fourcc.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/dmabuf.h>
#include <wlr/types/wlr_buffer.h>

#define MAX_BLUR_RECTS 64
#define BLUR_MODE_ALL 0
#define BLUR_MODE_SKIP 1
#define BLUR_MODE_ONLY 2
/* Render everything in a tree on top, without frame-done duplicates. */
#define BLUR_MODE_ABOVE 3
/* Same, but leave blurred surfaces out (floating X11 popups, etc.). */
#define BLUR_MODE_ABOVE_NOBLUR 4

static uint64_t render_now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static BlurContext g_blur = {0};
static bool g_blur_tried = false;

static struct wyo_scene_rect *g_blur_borders[MAX_BLUR_RECTS * 4];
static int g_blur_border_count = 0;

/* Post-blur ABOVE pass state (set only around the above-trees loop
 * in render_with_blur). g_above_seen_blurred tracks whether the
 * floating-tree traversal has passed a blurred buffer yet, for
 * border rects which carry no view identity. */
static BlurRect *g_above_rects;
static int g_above_num_rects;
static bool g_above_seen_blurred;

typedef struct GLScope {
	EGLDisplay old_dpy;
	EGLContext old_ctx;
	EGLSurface old_draw;
	EGLSurface old_read;
	bool restore;
} GLScope;

static bool gl_scope_begin(Server *server, GLScope *scope) {
	struct wlr_egl *egl = wyo_gles2_renderer_get_egl(server->renderer);
	if (!egl) {
		return false;
	}

	EGLDisplay egl_dpy = wyo_egl_get_display(egl);
	EGLContext egl_ctx = wyo_egl_get_context(egl);
	if (egl_dpy == EGL_NO_DISPLAY || egl_ctx == EGL_NO_CONTEXT) {
		return false;
	}

	scope->old_dpy = eglGetCurrentDisplay();
	scope->old_ctx = eglGetCurrentContext();
	scope->old_draw = eglGetCurrentSurface(EGL_DRAW);
	scope->old_read = eglGetCurrentSurface(EGL_READ);
	scope->restore = scope->old_dpy != EGL_NO_DISPLAY && scope->old_ctx != EGL_NO_CONTEXT;

	if (!eglMakeCurrent(egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, egl_ctx)) {
		scope->restore = false;
		return false;
	}

	return true;
}

static void gl_scope_end(Server *server, GLScope *scope) {
	if (scope->restore) {
		eglMakeCurrent(scope->old_dpy, scope->old_draw, scope->old_read, scope->old_ctx);
		return;
	}

	struct wlr_egl *egl = wyo_gles2_renderer_get_egl(server->renderer);
	if (egl) {
		eglMakeCurrent(
			wyo_egl_get_display(egl),
			EGL_NO_SURFACE,
			EGL_NO_SURFACE,
			wyo_egl_get_context(egl)
		);
	}
}

typedef struct FrameTextureList {
	struct wlr_texture **items;
	size_t count;
	size_t capacity;
} FrameTextureList;

typedef struct FrameSurfaceList {
	struct wyo_surface **items;
	size_t count;
	size_t capacity;
} FrameSurfaceList;

static void ftl_push(FrameTextureList *list, struct wlr_texture *texture) {
	if (!list || !texture) {
		return;
	}

	if (list->count == list->capacity) {
		size_t cap = list->capacity ? list->capacity * 2 : 16;
		struct wlr_texture **items = realloc(list->items, cap * sizeof(*items));
		if (!items) {
			return;
		}
		list->items = items;
		list->capacity = cap;
	}

	list->items[list->count++] = texture;
}

/* Destroys owned textures and resets count, but KEEPS the backing
 * array for reuse (per-output scratch, freed in render_output_cleanup). */
static void ftl_finish(FrameTextureList *list) {
	if (!list) {
		return;
	}
	for (size_t i = 0; i < list->count; i++) {
		if (list->items[i]) {
			wyo_texture_destroy(list->items[i]);
		}
	}
	list->count = 0;
}


static void fsl_push(FrameSurfaceList *list, struct wyo_surface *surface) {
	if (!list || !surface) {
		return;
	}

	if (list->count == list->capacity) {
		size_t cap = list->capacity ? list->capacity * 2 : 32;
		struct wyo_surface **items = realloc(list->items, cap * sizeof(*items));
		if (!items) {
			return;
		}
		list->items = items;
		list->capacity = cap;
	}

	list->items[list->count++] = surface;
}

/* Resets count but KEEPS the backing array for reuse. */
static void fsl_finish(FrameSurfaceList *list) {
	if (!list) {
		return;
	}
	list->count = 0;
}


/* Bind frame lists to the output's reusable scratch arrays. */
static void frame_lists_begin(Output *output, FrameTextureList *tex,
		FrameSurfaceList *surf) {
	tex->items = output->frame_textures;
	tex->count = 0;
	tex->capacity = output->frame_textures_cap;
	surf->items = output->frame_surfaces;
	surf->count = 0;
	surf->capacity = output->frame_surfaces_cap;
}

static void frame_lists_end(Output *output, FrameTextureList *tex,
		FrameSurfaceList *surf) {
	output->frame_textures = tex->items;
	output->frame_textures_cap = tex->capacity;
	output->frame_surfaces = surf->items;
	output->frame_surfaces_cap = surf->capacity;
}

static View *view_from_surface(Server *server, struct wyo_surface *surface) {
	if (!server || !surface) {
		return NULL;
	}

	struct wyo_surface *root = wyo_surface_get_root_surface(surface);
	if (!root) {
		root = surface;
	}

	View *view;
	wl_list_for_each(view, &server->views, link) {
		if (view->type == VIEW_TYPE_XDG &&
			view->xdg.xdg_surface &&
			view->xdg.xdg_surface->surface == root) {
			return view;
		}
#if defined(WYO_HAS_XWAYLAND)
		if (view->type == VIEW_TYPE_XWAYLAND &&
			view->xwayland.xsurface &&
			view->xwayland.xsurface->surface == root) {
			return view;
		}
#endif
	}

	return NULL;
}

static bool blur_match_string(const char *pattern, const char *value) {
	if (!pattern || !value || !*pattern || !*value) {
		return false;
	}

	if (strcmp(pattern, "*") == 0) {
		return true;
	}

	return strcasecmp(pattern, value) == 0;
}

static const ConfigBlurRule *surface_blur_rule(Server *server, struct wyo_surface *surface) {
	if (!server || !surface || server->config.blur_rule_count <= 0) {
		return NULL;
	}

	struct wyo_xdg_surface *xdg = wyo_xdg_surface_try_from_wlr_surface(surface);
	if (xdg && xdg->role == WYO_XDG_SURFACE_ROLE_TOPLEVEL && xdg->toplevel) {
		for (int i = 0; i < server->config.blur_rule_count; i++) {
			const ConfigBlurRule *rule = &server->config.blur_rules[i];

			if (rule->type == BLUR_MATCH_APP_ID) {
				if (blur_match_string(rule->pattern, xdg->toplevel->app_id)) {
					return rule;
				}
			} else if (rule->type == BLUR_MATCH_TITLE) {
				if (blur_match_string(rule->pattern, xdg->toplevel->title)) {
					return rule;
				}
			}
		}
	}

	struct WyoLayerSurface *ls = wyo_layer_surface_try_from_surface(surface);
	if (ls) {
		for (int i = 0; i < server->config.blur_rule_count; i++) {
			const ConfigBlurRule *rule = &server->config.blur_rules[i];

			if (rule->type == BLUR_MATCH_NAMESPACE) {
				if (blur_match_string(rule->pattern, ls->namespace)) {
					return rule;
				}
			}
		}
	}

#if defined(WYO_HAS_XWAYLAND)
	View *view = view_from_surface(server, surface);
	if (view && view->type == VIEW_TYPE_XWAYLAND && view->xwayland.xsurface) {
		struct wyo_xwayland_surface *xs = view->xwayland.xsurface;

		for (int i = 0; i < server->config.blur_rule_count; i++) {
			const ConfigBlurRule *rule = &server->config.blur_rules[i];

			if (rule->type == BLUR_MATCH_CLASS) {
				if (blur_match_string(rule->pattern, xs->class)) {
					return rule;
				}
			} else if (rule->type == BLUR_MATCH_INSTANCE) {
				if (blur_match_string(rule->pattern, xs->instance)) {
					return rule;
				}
			} else if (rule->type == BLUR_MATCH_TITLE) {
				if (blur_match_string(rule->pattern, xs->title)) {
					return rule;
				}
			}
		}
	}
#endif

	return NULL;
}

static void blur_add_border(struct wyo_scene_rect *rect) {
	if (!rect) {
		return;
	}

	if (g_blur_border_count >= (int)(sizeof(g_blur_borders) / sizeof(g_blur_borders[0]))) {
		return;
	}

	for (int i = 0; i < g_blur_border_count; i++) {
		if (g_blur_borders[i] == rect) {
			return;
		}
	}

	g_blur_borders[g_blur_border_count++] = rect;
}

static bool blur_rect_is_border(struct wyo_scene_rect *rect) {
	if (!rect) {
		return false;
	}

	for (int i = 0; i < g_blur_border_count; i++) {
		if (g_blur_borders[i] == rect) {
			return true;
		}
	}

	return false;
}

static bool blur_surface_on_output(Server *server, struct wyo_surface *surface, struct Output *output) {
	if (!server || !surface || !output) {
		return false;
	}

	struct wyo_surface *root = wyo_surface_get_root_surface(surface);
	if (!root) {
		root = surface;
	}

	View *view = view_from_surface(server, root);
	if (view) {
		if (view->floating || view->dragging || view->fullscreen) {
			int vx0 = view->x;
			int vy0 = view->y;
			int vx1 = view->x + view->width;
			int vy1 = view->y + view->height;
			int ox0 = output->x;
			int oy0 = output->y;
			int ox1 = output->x + output->width;
			int oy1 = output->y + output->height;
			return vx0 < ox1 && vx1 > ox0 && vy0 < oy1 && vy1 > oy0;
		}

		return view->output == output;
	}

	struct WyoLayerSurface *ls = wyo_layer_surface_try_from_surface(root);
	if (ls) {
		if (ls->output == output->wyo_output) {
			return true;
		}
		if (ls->output == NULL) {
			return true;
		}
		return false;
	}

	return true;
}

static BlurMode resolve_blur_mode(Server *server, const ConfigBlurRule *rule) {
	if (!server || !rule) {
		return server ? server->config.blur_mode : BLUR_MODE_CLASSIC;
	}
	if (rule->mode == BLUR_MODE_LIQUID || rule->mode == BLUR_MODE_CLASSIC) {
		return rule->mode;
	}
	return server->config.blur_mode;
}

static int collect_blur_rects(
	Server *server,
	struct Output *output,
	struct wyo_scene_tree *tree,
	int offset_x,
	int offset_y,
	BlurRect *rects,
	int max_rects,
	int count,
	int *max_radius
) {
	if (!server || !output || !tree || !tree->node.enabled || count >= max_rects) {
		return count;
	}

	struct wyo_scene_node *child;
	wl_list_for_each(child, &tree->children, link) {
		if (!child->enabled) {
			continue;
		}

		int cx = offset_x + child->x;
		int cy = offset_y + child->y;

		if (child->type == WYO_SCENE_NODE_TREE) {
			struct wyo_scene_tree *sub = wyo_scene_tree_from_node(child);
			count = collect_blur_rects(server, output, sub, cx, cy, rects, max_rects, count, max_radius);
			continue;
		}

		if (child->type != WYO_SCENE_NODE_BUFFER) {
			continue;
		}

		struct wyo_scene_buffer *sb = wyo_scene_buffer_from_node(child);
		if (!sb->buffer) {
			continue;
		}

		struct wyo_scene_surface *ss = wyo_scene_surface_try_from_buffer(sb);
		if (!ss || !ss->surface) {
			continue;
		}

		struct wyo_surface *root = wyo_surface_get_root_surface(ss->surface);
		if (!root) {
			root = ss->surface;
		}

		const ConfigBlurRule *rule = surface_blur_rule(server, ss->surface);
		if (!rule && root != ss->surface) {
			rule = surface_blur_rule(server, root);
		}
		/* ext-background-effect: region set by the client itself */
		struct wyo_surface *blur_src = NULL;
		if (!pixman_region32_empty(&ss->surface->bg_blur_current)) {
			blur_src = ss->surface;
		} else if (!pixman_region32_empty(&root->bg_blur_current)) {
			blur_src = root;
		}
		if (!rule && !blur_src) {
			continue;
		}

		if (!blur_surface_on_output(server, root, output)) {
			continue;
		}

		float strength = rule ? (float)rule->strength : 1.0f;
		if (strength <= 0.0f) {
			continue;
		}
		if (strength > 1.0f) {
			strength = 1.0f;
		}

		BlurMode resolved_mode = rule ? resolve_blur_mode(server, rule)
			: server->config.blur_mode;
		int rule_radius = rule ? rule->radius : 16;
		if (rule_radius > *max_radius) {
			*max_radius = rule_radius;
		}

		int w = sb->dst_width > 0 ? sb->dst_width : (int)sb->buffer->width;
		int h = sb->dst_height > 0 ? sb->dst_height : (int)sb->buffer->height;
		if (w <= 0 || h <= 0) {
			continue;
		}

		if (!rule && blur_src) {
			/* Protocol blur: client region (surface-local) mapped
			 * through this buffer's dst scale, clipped to output. */
			int surf_w = ss->surface->current.width;
			int surf_h = ss->surface->current.height;
			float sx_scale = surf_w > 0 ? (float)w / surf_w : 1.0f;
			float sy_scale = surf_h > 0 ? (float)h / surf_h : 1.0f;
			int n_boxes;
			const pixman_box32_t *boxes = pixman_region32_rectangles(
				&blur_src->bg_blur_current, &n_boxes);
			for (int i = 0; i < n_boxes && count < max_rects; i++) {
				int rx = cx + (int)lround(boxes[i].x1 * sx_scale);
				int ry = cy + (int)lround(boxes[i].y1 * sy_scale);
				int rw = (int)lround((boxes[i].x2 - boxes[i].x1) * sx_scale);
				int rh = (int)lround((boxes[i].y2 - boxes[i].y1) * sy_scale);
				if (rx < 0) { rw += rx; rx = 0; }
				if (ry < 0) { rh += ry; ry = 0; }
				if (rx + rw > output->width) { rw = output->width - rx; }
				if (ry + rh > output->height) { rh = output->height - ry; }
				if (rw <= 0 || rh <= 0) {
					continue;
				}
				rects[count].x = rx;
				rects[count].y = ry;
				rects[count].w = rw;
				rects[count].h = rh;
				rects[count].strength = strength;
				rects[count].mode = resolved_mode == BLUR_MODE_LIQUID ? 1 : 0;
				rects[count].corner_radius = 0.0f;
				rects[count].node = &sb->node;
				count++;
			}
			continue;
		}

		View *view = view_from_surface(server, root);
		if (view && view->mapped && view->root_tree && view->width > 0 && view->height > 0) {
			cx = view->root_tree->node.x - output->x;
			cy = view->root_tree->node.y - output->y;

			w = (int)lround(view->anim_w.current * view->anim_scale.current);
			h = (int)lround(view->anim_h.current * view->anim_scale.current);

			if (w <= 0) w = view->width;
			if (h <= 0) h = view->height;

			for (int i = 0; i < 4; i++) {
				blur_add_border(view->border[i]);
			}
			blur_add_border(view->border_backdrop);
		}

		int rx = cx;
		int ry = cy;
		int rw = w;
		int rh = h;

		if (rx < 0) {
			rw += rx;
			rx = 0;
		}
		if (ry < 0) {
			rh += ry;
			ry = 0;
		}
		if (rx + rw > output->width) {
			rw = output->width - rx;
		}
		if (ry + rh > output->height) {
			rh = output->height - ry;
		}

		if (rw <= 0 || rh <= 0) {
			continue;
		}

		if (count < max_rects) {
			rects[count].x = rx;
			rects[count].y = ry;
			rects[count].w = rw;
			rects[count].h = rh;
			rects[count].strength = strength;
			rects[count].mode = resolved_mode == BLUR_MODE_LIQUID ? 1 : 0;
			rects[count].corner_radius = server->config.corner_radius -
				(float)server->config.border_width;
			if (rects[count].corner_radius < 0.0f) {
				rects[count].corner_radius = 0.0f;
			}
			rects[count].node = (view && view->root_tree)
				? &view->root_tree->node : &sb->node;
			count++;
		}
	}

	return count;
}

static bool buffer_visible_on_output(struct wyo_scene_buffer *sb, struct Output *output) {
	if (!sb || !sb->buffer || !output || !output->server) {
		return true;
	}

	struct wyo_scene_surface *ss = wyo_scene_surface_try_from_buffer(sb);
	if (!ss || !ss->surface) {
		return true;
	}

	struct wyo_surface *root = wyo_surface_get_root_surface(ss->surface);
	if (!root) {
		return true;
	}

	Server *server = output->server;
	View *view;
	wl_list_for_each(view, &server->views, link) {
		bool match = false;

		if (view->type == VIEW_TYPE_XDG &&
			view->xdg.xdg_surface &&
			view->xdg.xdg_surface->surface == root) {
			match = true;
		}
#if defined(WYO_HAS_XWAYLAND)
		else if (view->type == VIEW_TYPE_XWAYLAND &&
				 view->xwayland.xsurface &&
				 view->xwayland.xsurface->surface == root) {
			match = true;
		}
#endif

		if (!match) {
			continue;
		}

		if (view->floating || view->fullscreen) {
			int vx0 = view->x;
			int vy0 = view->y;
			int vx1 = view->x + view->width;
			int vy1 = view->y + view->height;
			int ox0 = output->x;
			int oy0 = output->y;
			int ox1 = output->x + output->width;
			int oy1 = output->y + output->height;
			return vx0 < ox1 && vx1 > ox0 && vy0 < oy1 && vy1 > oy0;
		}

		return view->output == output;
	}

	return true;
}

static void render_scene_tree(
	struct wlr_render_pass *pass,
	struct wlr_renderer *renderer,
	struct wyo_scene_tree *tree,
	int offset_x,
	int offset_y,
	float scale,
	FrameTextureList *owned,
	FrameSurfaceList *surfaces,
	int blur_mode,
	struct Output *output
) {
	if (!tree || !tree->node.enabled) {
		return;
	}

	struct wyo_scene_node *child;
	wl_list_for_each(child, &tree->children, link) {
		if (!child->enabled) {
			continue;
		}

		float base_x = (float)(offset_x + child->x) * scale;
		float base_y = (float)(offset_y + child->y) * scale;

		if (child->type == WYO_SCENE_NODE_TREE) {
			struct wyo_scene_tree *sub = wyo_scene_tree_from_node(child);
			render_scene_tree(
				pass,
				renderer,
				sub,
				offset_x + child->x,
				offset_y + child->y,
				scale,
				owned,
				surfaces,
				blur_mode,
				output
			);
			continue;
		}

		if (child->type == WYO_SCENE_NODE_RECT) {
			struct wyo_scene_rect *rect = wyo_scene_rect_from_node(child);

			if (blur_mode == BLUR_MODE_ONLY && !blur_rect_is_border(rect)) {
				continue;
			}
			/* ABOVE passes redraw non-blurred surfaces above the
			 * blur composite. Blurred views' borders were
			 * already drawn in the ONLY pass; redrawing them
			 * here paints back windows' outlines OVER front
			 * blurred windows' contents. */
			if ((blur_mode == BLUR_MODE_ABOVE ||
				 blur_mode == BLUR_MODE_ABOVE_NOBLUR) &&
					blur_rect_is_border(rect)) {
				continue;
			}
			/* Floating-tree ABOVE pass: rects of windows stacked
			 * below the first blurred buffer in this traversal
			 * were already painted correctly into the backdrop;
			 * repainting them here would punch sharp content
			 * through the blur composite. */
			if (blur_mode == BLUR_MODE_ABOVE_NOBLUR &&
					!g_above_seen_blurred) {
				continue;
			}

			if (rect->width <= 0 || rect->height <= 0) {
				continue;
			}
			if (rect->color[3] <= 0.0f) {
				continue;
			}

			struct wlr_render_rect_options opts = {0};
			opts.box.x = (int)lround(base_x);
			opts.box.y = (int)lround(base_y);
			opts.box.width = (int)lround((float)rect->width * scale);
			opts.box.height = (int)lround((float)rect->height * scale);
			opts.color.r = rect->color[0] * rect->color[3];
			opts.color.g = rect->color[1] * rect->color[3];
			opts.color.b = rect->color[2] * rect->color[3];
			opts.color.a = rect->color[3];
			opts.corner_radius = rect->corner_radius * scale;
			opts.inner_inset = rect->inner_inset * scale;
			opts.inner_radius = rect->inner_radius * scale;

			wyo_render_pass_add_rect(pass, &opts);
			continue;
		}

		if (child->type != WYO_SCENE_NODE_BUFFER) {
			continue;
		}

		struct wyo_scene_buffer *sb = wyo_scene_buffer_from_node(child);
		if (!sb->buffer) {
			continue;
		}
		if (sb->opacity <= 0.0f) {
			continue;
		}
		if (!buffer_visible_on_output(sb, output)) {
			continue;
		}

		struct wyo_scene_surface *ss = wyo_scene_surface_try_from_buffer(sb);
		bool needs_blur = false;

		if (ss && ss->surface && output && output->server) {
			const ConfigBlurRule *rule = surface_blur_rule(output->server, ss->surface);
			if (!rule) {
				struct wyo_surface *root = wyo_surface_get_root_surface(ss->surface);
				if (root && root != ss->surface) {
					rule = surface_blur_rule(output->server, root);
				}
			}
			needs_blur = rule != NULL;
		}

		/*
		 * Popups are drawn by their parent window, so they must follow it
		 * into the post-blur pass even without a blur rule of their own.
		 */
		bool is_popup = ss && ss->surface &&
			wyo_xdg_popup_try_from_wlr_surface(ss->surface) != NULL;

		if ((blur_mode == BLUR_MODE_SKIP ||
		     blur_mode == BLUR_MODE_ABOVE_NOBLUR) && needs_blur) {
			if (blur_mode == BLUR_MODE_ABOVE_NOBLUR) {
				g_above_seen_blurred = true;
			}
			continue;
		}
		if (blur_mode == BLUR_MODE_ONLY && !needs_blur && !is_popup) {
			continue;
		}

		struct wlr_texture *texture = NULL;
		if (ss && ss->surface) {
			texture = wyo_surface_get_texture(ss->surface);
		}

		if (!texture) {
			texture = wyo_texture_from_buffer(renderer, sb->buffer);
			if (!texture) {
				continue;
			}
			ftl_push(owned, texture);
		}

		int dst_w = sb->dst_width;
		int dst_h = sb->dst_height;

		if (dst_w <= 0) {
			dst_w = sb->src_box.width > 0.0
				? (int)sb->src_box.width
				: (int)texture->width;
		}
		if (dst_h <= 0) {
			dst_h = sb->src_box.height > 0.0
				? (int)sb->src_box.height
				: (int)texture->height;
		}
		if (dst_w <= 0 || dst_h <= 0) {
			continue;
		}

		/* Floating-tree ABOVE pass: a non-blurred buffer stacked
		 * BELOW a blurred view must not be repainted over the
		 * blur composite where they overlap (e.g. a floating
		 * parent under its blurred transient child - its sharp
		 * contents were already blurred into the composite).
		 * Buffers above every intersected blurred rect, or not
		 * intersecting any, are redrawn as before. */
		if (blur_mode == BLUR_MODE_ABOVE_NOBLUR && g_above_rects) {
			int bx = offset_x + child->x;
			int by = offset_y + child->y;
			bool below_blurred = false;
			for (int i = 0; i < g_above_num_rects; i++) {
				const BlurRect *r = &g_above_rects[i];
				if (!r->node || child->blur_order >= r->node->blur_order) {
					continue;
				}
				if (bx < r->x + r->w && bx + dst_w > r->x &&
						by < r->y + r->h && by + dst_h > r->y) {
					below_blurred = true;
					break;
				}
			}
			if (below_blurred) {
				continue;
			}
		}

		struct wlr_render_texture_options opts = {0};
		opts.texture = texture;
		opts.src_box = sb->src_box;
		opts.dst_box.x = (int)lround(base_x);
		opts.dst_box.y = (int)lround(base_y);
		opts.dst_box.width = (int)lround((float)dst_w * scale);
		opts.dst_box.height = (int)lround((float)dst_h * scale);
		opts.transform = sb->transform;
		opts.filter_mode = sb->filter_mode;
		opts.corner_radius = sb->corner_radius * scale;

		if (sb->opacity < 1.0f) {
			opts.alpha = &sb->opacity;
		}

		wyo_render_pass_add_texture(pass, &opts);

		/*
		 * Surfaces redrawn in BLUR_MODE_ABOVE (and extra popups in
		 * BLUR_MODE_ONLY) were already rendered in the sharp pass, so
		 * their frame callbacks have been queued there already.
		 */
		if (ss && ss->surface && blur_mode != BLUR_MODE_ABOVE &&
		    blur_mode != BLUR_MODE_ABOVE_NOBLUR &&
		    !(blur_mode == BLUR_MODE_ONLY && !needs_blur)) {
			fsl_push(surfaces, ss->surface);
		}
	}
}

static struct wlr_buffer *ensure_buffer(
	Server *server,
	struct wlr_buffer **buf,
	int *bw,
	int *bh,
	int w,
	int h
) {
	if (*buf && *bw == w && *bh == h) {
		return *buf;
	}

	if (*buf) {
		wyo_buffer_unlock(*buf);
		*buf = NULL;
	}

	const struct wlr_drm_format *fmt = NULL;
	const struct wlr_drm_format_set *formats =
		wyo_renderer_get_texture_formats(server->renderer, WLR_BUFFER_CAP_DMABUF);

	if (formats) {
		fmt = wyo_drm_format_set_get(formats, DRM_FORMAT_ARGB8888);
		if (!fmt) {
			fmt = wyo_drm_format_set_get(formats, DRM_FORMAT_XRGB8888);
		}
	}

	if (!fmt) {
		formats = wyo_renderer_get_texture_formats(server->renderer, 0);
		if (formats) {
			fmt = wyo_drm_format_set_get(formats, DRM_FORMAT_ARGB8888);
		}
	}

	if (!fmt) {
		formats = wyo_renderer_get_texture_formats(server->renderer, WLR_BUFFER_CAP_DATA_PTR);
		if (formats) {
			fmt = wyo_drm_format_set_get(formats, DRM_FORMAT_ARGB8888);
		}
	}

	if (!fmt) {
		return NULL;
	}

	struct wlr_buffer *new_buf = wyo_allocator_create_buffer(server->allocator, w, h, fmt);
	if (!new_buf) {
		return NULL;
	}

	wyo_buffer_lock(new_buf);
	*buf = new_buf;
	*bw = w;
	*bh = h;
	return new_buf;
}

static bool render_direct(struct Output *output) {
	Server *server = output->server;
	struct wyo_output *wyo_output = output->wyo_output;

	struct wyo_output_state state;
	wyo_output_state_init(&state);

	struct wlr_render_pass *pass = wyo_output_begin_render_pass(wyo_output, &state, NULL);
	if (!pass) {
		wyo_output_state_finish(&state);
		return false;
	}

	FrameTextureList owned = {0};
	FrameSurfaceList surfaces = {0};
	frame_lists_begin(output, &owned, &surfaces);
	float scale = wyo_output->scale > 0.0f ? wyo_output->scale : 1.0f;

	render_scene_tree(
		pass,
		server->renderer,
		server->scene_tree,
		-output->x,
		-output->y,
		scale,
		&owned,
		&surfaces,
		BLUR_MODE_ALL,
		output
	);

	int dw = wyo_output->width > 0 ? wyo_output->width : 1;
	int dh = wyo_output->height > 0 ? wyo_output->height : 1;

	pixman_region32_t damage;
	pixman_region32_init_rect(&damage, 0, 0, dw, dh);
	wyo_output_state_set_damage(&state, &damage);
	wyo_output_add_software_cursors_to_render_pass(wyo_output, pass, &damage);

	bool ok = wyo_render_pass_submit(pass);
	if (ok) {
		ok = wyo_output_commit_state(wyo_output, &state);
	}

	if (ok) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		for (size_t i = 0; i < surfaces.count; i++) {
			if (surfaces.items[i]) {
				wyo_surface_send_frame_done(surfaces.items[i], &now);
			}
		}
	}

	pixman_region32_fini(&damage);
	ftl_finish(&owned);
	fsl_finish(&surfaces);
	frame_lists_end(output, &owned, &surfaces);
	wyo_output_state_finish(&state);
	return ok;
}

/* Depth-first stacking index for every scene node (render order).
 * Used only by the post-blur ABOVE passes within one frame. */
static void assign_blur_order(struct wyo_scene_tree *tree, int *counter) {
	struct wyo_scene_node *child;
	wl_list_for_each(child, &tree->children, link) {
		child->blur_order = (*counter)++;
		if (child->type == WYO_SCENE_NODE_TREE) {
			assign_blur_order(wyo_scene_tree_from_node(child), counter);
		}
	}
}

static bool render_with_blur(struct Output *output, BlurRect *rects, int num_rects, int blur_radius) {
	output->blur_last_use_ms = render_now_ms();
	Server *server = output->server;
	struct wyo_output *wyo_output = output->wyo_output;

	int ow = wyo_output->width;
	int oh = wyo_output->height;

	if (ow <= 0 || oh <= 0) {
		return render_direct(output);
	}

	int blur_mode_any = 0;
	for (int i = 0; i < num_rects; i++) {
		if (rects[i].mode == 1) { blur_mode_any = 1; break; }
	}
	int bw = blur_mode_any ? ow : (ow + 3) / 4;
	int bh = blur_mode_any ? oh : (oh + 3) / 4;
	if (bw < 1) bw = 1;
	if (bh < 1) bh = 1;

	struct wlr_buffer *backdrop = ensure_buffer(server, &output->blur_backdrop, &output->blur_backdrop_w, &output->blur_backdrop_h, ow, oh);
	struct wlr_buffer *blurred = ensure_buffer(server, &output->blur_blurred, &output->blur_blurred_w, &output->blur_blurred_h, bw, bh);

	if (!backdrop || !blurred) {
		return render_direct(output);
	}

	// Blur cache: the backdrop (scene without blurred windows) and
	// its blurred copy only change when damage falls outside the
	// blurred rects. Typing in a blurred window damages only its own
	// rect, so on those frames skip the backdrop render + blur chain
	// (two of the three full-screen passes) and composite from the
	// cached textures.
	uint64_t blur_hash = 1469598103934665603ULL;
	{
		uint64_t vals[4 + (size_t)num_rects * 5];
		vals[0] = (uint64_t)(uint32_t)ow;
		vals[1] = (uint64_t)(uint32_t)oh;
		vals[2] = (uint64_t)(uint32_t)blur_radius ^ ((uint64_t)(uint32_t)blur_mode_any << 32) ^ ((uint64_t)(uint32_t)bw << 8) ^ (uint64_t)(uint32_t)bh ^
			((uint64_t)(uint32_t)(int)(server->config.corner_radius * 256.0f) << 40);
		vals[3] = (uint64_t)(uint32_t)num_rects;
		for (int i = 0; i < num_rects; i++) {
			uint32_t sbits;
			memcpy(&sbits, &rects[i].strength, sizeof(sbits));
			vals[4 + i * 5 + 0] = (uint64_t)(uint32_t)rects[i].x;
			vals[4 + i * 5 + 1] = (uint64_t)(uint32_t)rects[i].y;
			vals[4 + i * 5 + 2] = (uint64_t)(uint32_t)rects[i].w;
			vals[4 + i * 5 + 3] = (uint64_t)(uint32_t)rects[i].h;
			vals[4 + i * 5 + 4] = (uint64_t)sbits;
		}
		for (size_t i = 0; i < sizeof(vals) / sizeof(vals[0]); i++) {
			blur_hash ^= vals[i] + 0x9e3779b97f4a7c15ULL + (blur_hash << 6) + (blur_hash >> 2);
		}
	}
	bool backdrop_dirty = true;
	if (output->scene_output) {
		pixman_region32_t dmg;
		pixman_region32_init(&dmg);
		pixman_region32_copy(&dmg, &output->scene_output->pending_commit_damage);
		for (int i = 0; i < num_rects; i++) {
			pixman_region32_t rect;
			pixman_region32_init_rect(&rect, rects[i].x, rects[i].y,
				rects[i].w, rects[i].h);
			pixman_region32_subtract(&dmg, &dmg, &rect);
			pixman_region32_fini(&rect);
		}
		backdrop_dirty = !pixman_region32_empty(&dmg);
		pixman_region32_fini(&dmg);
	}
	bool cache_hit = !backdrop_dirty && output->blur_tex && output->blur_sharp_tex &&
		output->blur_tex_w == bw && output->blur_tex_h == bh &&
		output->blur_sharp_tex_w == ow && output->blur_sharp_tex_h == oh &&
		output->blur_cache_hash == blur_hash;

	struct wlr_buffer_pass_options bpass_opts = {0};
	struct wlr_render_pass *bpass = cache_hit ? NULL :
		wyo_renderer_begin_buffer_pass(server->renderer, backdrop, &bpass_opts);
	if (!cache_hit && !bpass) {
		return render_direct(output);
	}

	FrameTextureList owned = {0};
	FrameSurfaceList surfaces = {0};
	frame_lists_begin(output, &owned, &surfaces);
	float scale = wyo_output->scale > 0.0f ? wyo_output->scale : 1.0f;

	if (!cache_hit) {
	render_scene_tree(
		bpass,
		server->renderer,
		server->scene_tree,
		-output->x,
		-output->y,
		scale,
		&owned,
		&surfaces,
		BLUR_MODE_SKIP,
		output
	);

	if (!wyo_render_pass_submit(bpass)) {
		ftl_finish(&owned);
		fsl_finish(&surfaces);
		frame_lists_end(output, &owned, &surfaces);
		return render_direct(output);
	}

	GLuint src_fbo = wyo_gles2_renderer_get_buffer_fbo(server->renderer, backdrop);
	GLuint dst_fbo = wyo_gles2_renderer_get_buffer_fbo(server->renderer, blurred);

	bool blurred_ok = false;
	if (src_fbo && dst_fbo && g_blur.initialized && blur_radius > 0) {
	GLScope scope;
        if (gl_scope_begin(server, &scope)) {
			if (blur_mode_any) {
				/* Liquid: full backdrop blurred copy at output res
				 * with refraction/rim baked per rect. */
				blurred_ok = blur_apply_rects(&g_blur, src_fbo, dst_fbo, ow, oh,
					blur_radius, rects, num_rects, 1);
			} else {
				/* Classic: quarter-res blurred copy; the caller
				 * composites it with proportional UVs. */
				blurred_ok = blur_apply_rects_dstsize(&g_blur, src_fbo, dst_fbo, ow, oh,
					bw, bh, blur_radius, rects, num_rects, 0);
			}
            gl_scope_end(server, &scope);
        }
	}

	if (!blurred_ok) {
		ftl_finish(&owned);
		fsl_finish(&surfaces);
		frame_lists_end(output, &owned, &surfaces);
		return render_direct(output);
	}
	} // !cache_hit: backdrop + blur

	struct wlr_texture *sharp_tex = output->blur_sharp_tex;
	if (!sharp_tex || output->blur_sharp_tex_buf != backdrop ||
	    output->blur_sharp_tex_w != ow || output->blur_sharp_tex_h != oh) {
		if (sharp_tex) {
			wyo_texture_destroy(sharp_tex);
		}
		sharp_tex = wyo_texture_from_buffer(server->renderer, backdrop);
		output->blur_sharp_tex = sharp_tex;
		output->blur_sharp_tex_buf = sharp_tex ? backdrop : NULL;
		output->blur_sharp_tex_w = sharp_tex ? ow : 0;
		output->blur_sharp_tex_h = sharp_tex ? oh : 0;
	}

	struct wlr_texture *blur_tex = output->blur_tex;
	if (!blur_tex || output->blur_tex_buf != blurred ||
	    output->blur_tex_w != bw || output->blur_tex_h != bh) {
		if (blur_tex) {
			wyo_texture_destroy(blur_tex);
		}
		blur_tex = wyo_texture_from_buffer(server->renderer, blurred);
		output->blur_tex = blur_tex;
		output->blur_tex_buf = blur_tex ? blurred : NULL;
		output->blur_tex_w = blur_tex ? bw : 0;
		output->blur_tex_h = blur_tex ? bh : 0;
	}

	if (!sharp_tex || !blur_tex) {
		ftl_finish(&owned);
		fsl_finish(&surfaces);
		frame_lists_end(output, &owned, &surfaces);
		return render_direct(output);
	}

	if (!cache_hit) {
		output->blur_cache_hash = blur_hash;
	}

	struct wyo_output_state state;
	wyo_output_state_init(&state);

	struct wlr_render_pass *pass = wyo_output_begin_render_pass(wyo_output, &state, NULL);
	if (!pass) {
		wyo_output_state_finish(&state);
		ftl_finish(&owned);
		fsl_finish(&surfaces);
		frame_lists_end(output, &owned, &surfaces);
		return false;
	}

	struct wlr_render_texture_options full = {0};
	full.texture = sharp_tex;
	full.dst_box.x = 0;
	full.dst_box.y = 0;
	full.dst_box.width = ow;
	full.dst_box.height = oh;
	wyo_render_pass_add_texture(pass, &full);

	for (int i = 0; i < num_rects; i++) {
		int rx = (int)lround((float)rects[i].x * scale);
		int ry = (int)lround((float)rects[i].y * scale);
		int rw = (int)lround((float)rects[i].w * scale);
		int rh = (int)lround((float)rects[i].h * scale);

		if (rw <= 0 || rh <= 0) {
			continue;
		}

		float alpha = rects[i].strength;
		if (alpha <= 0.0f) {
			continue;
		}
		if (alpha > 1.0f) {
			alpha = 1.0f;
		}
		/* Liquid rects: blur_apply_rects already mixed strength into
		 * the blurred FBO, so draw at full alpha (no double-blend).
		 * Classic rects blend with their strength over sharp. */
		if (rects[i].mode == 1) {
			alpha = 1.0f;
		}
		struct wlr_render_texture_options opts = {0};
		opts.texture = blur_tex;
		// Match the window content's corner radius (config radius
		// minus border width, as in view_apply_corner_radius) or the
		// square overlay peeks past the rounded arc at the corners.
		float blur_radius_px = server->config.corner_radius -
			(float)server->config.border_width;
		opts.corner_radius = blur_radius_px > 0.0f ? blur_radius_px : 0.0f;
		/* Blur texture may be quarter-res: sample proportionally. */
		double sx_scale = bw > 0 ? (double)bw / (double)ow : 1.0;
		double sy_scale = bh > 0 ? (double)bh / (double)oh : 1.0;
		opts.src_box.x = (double)rx * sx_scale;
		opts.src_box.y = (double)ry * sy_scale;
		opts.src_box.width = (double)rw * sx_scale;
		opts.src_box.height = (double)rh * sy_scale;
		opts.dst_box.x = rx;
		opts.dst_box.y = ry;
		opts.dst_box.width = rw;
		opts.dst_box.height = rh;
		opts.alpha = &alpha;

		wyo_render_pass_add_texture(pass, &opts);
	}

	render_scene_tree(
		pass,
		server->renderer,
		server->scene_tree,
		-output->x,
		-output->y,
		scale,
		&owned,
		&surfaces,
		BLUR_MODE_ONLY,
		output
	);

	/*
	 * Re-rendering blurred windows above the sharp backdrop would bury
	 * everything that normally stacks above them: layer surfaces (bar,
	 * their popups/submenus), fullscreen views and drag icons. Redraw
	 * those trees last so the final frame keeps the scene's z-order.
	 *
	 * The floating-tree pass (BLUR_MODE_ABOVE_NOBLUR) uses stacking
	 * order: assign depth-first indices, then let render_scene_tree
	 * skip floating buffers/rects that sit below a blurred rect
	 * they intersect (they are already correct inside the blur
	 * composite). Without this, a floating parent below its blurred
	 * transient child gets repainted sharp over the child's blur.
	 */
	{
		int counter = 0;
		assign_blur_order(server->scene_tree, &counter);
		g_above_rects = rects;
		g_above_num_rects = num_rects;
		g_above_seen_blurred = false;
		if (server->floating_tree) {
			int floating_order = server->floating_tree->node.blur_order;
			for (int i = 0; i < num_rects; i++) {
				if (rects[i].node &&
						rects[i].node->blur_order < floating_order) {
					/* A blurred view below the floating tree
					 * (e.g. tiled): floating windows stack
					 * above it, so their rects redraw. */
					g_above_seen_blurred = true;
					break;
				}
			}
		}
	}
	struct {
		struct wyo_scene_tree *tree;
		int mode;
	} above_trees[] = {
		/* Floating windows/X11 popups sit below layers but above tiles. */
		{ server->floating_tree, BLUR_MODE_ABOVE_NOBLUR },
		{ server->layer_tree, BLUR_MODE_ABOVE },
		{ server->fullscreen_tree, BLUR_MODE_ABOVE },
		{ server->drag_icon_tree, BLUR_MODE_ABOVE },
	};
	for (size_t i = 0; i < sizeof(above_trees) / sizeof(above_trees[0]); i++) {
		render_scene_tree(
			pass,
			server->renderer,
			above_trees[i].tree,
			-output->x,
			-output->y,
			scale,
			&owned,
			&surfaces,
			above_trees[i].mode,
			output
		);
	}
	g_above_rects = NULL;
	g_above_num_rects = 0;
	g_above_seen_blurred = false;

	pixman_region32_t damage;
	pixman_region32_init_rect(&damage, 0, 0, ow, oh);
	wyo_output_state_set_damage(&state, &damage);
	wyo_output_add_software_cursors_to_render_pass(wyo_output, pass, &damage);

	bool ok = wyo_render_pass_submit(pass);
	if (ok) {
		ok = wyo_output_commit_state(wyo_output, &state);
	}

	if (ok) {
		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		for (size_t i = 0; i < surfaces.count; i++) {
			if (surfaces.items[i]) {
				wyo_surface_send_frame_done(surfaces.items[i], &now);
			}
		}
	}

	pixman_region32_fini(&damage);
	ftl_finish(&owned);
	fsl_finish(&surfaces);
	frame_lists_end(output, &owned, &surfaces);
	wyo_output_state_finish(&state);
	return ok;
}

static bool find_single_scene_surface(
	struct wyo_scene_tree *tree,
	struct wyo_surface **surface_out,
	struct wlr_buffer **buffer_out,
	int *count
) {
	if (!tree) {
		return false;
	}

	struct wyo_scene_node *child;
	wl_list_for_each(child, &tree->children, link) {
		if (!child->enabled) {
			continue;
		}

		if (child->type == WYO_SCENE_NODE_TREE) {
			struct wyo_scene_tree *sub = wyo_scene_tree_from_node(child);
			if (!find_single_scene_surface(sub, surface_out, buffer_out, count)) {
				return false;
			}
		} else if (child->type == WYO_SCENE_NODE_BUFFER) {
			struct wyo_scene_buffer *sb = wyo_scene_buffer_from_node(child);
			struct wyo_scene_surface *ss = wyo_scene_surface_try_from_buffer(sb);

			if (!ss || !ss->surface || !sb->buffer) {
				continue;
			}

			(*count)++;

			if (*count > 1) {
				return false;
			}

			*surface_out = ss->surface;
			*buffer_out = sb->buffer;
		} else {
			return false;
		}
	}

	return true;
}

static bool surface_opaque_covers_buffer(
	struct wyo_surface *surface,
	struct wlr_buffer *buffer
) {
	pixman_box32_t rect = {
		.x1 = 0,
		.y1 = 0,
		.x2 = buffer->width,
		.y2 = buffer->height
	};

	return pixman_region32_contains_rectangle(
		&surface->current.opaque,
		&rect
	);
}

static bool buffer_get_dmabuf_format(struct wlr_buffer *buffer, uint32_t *format_out) {
	struct wlr_dmabuf_attributes attrs = {0};

	if (!wyo_buffer_get_dmabuf(buffer, &attrs)) {
		return false;
	}

	if (format_out) {
		*format_out = attrs.format;
	}

	wyo_dmabuf_attributes_finish(&attrs);
	return true;
}

static bool buffer_format_supported(struct wyo_output *wyo_output, uint32_t format) {
	const struct wlr_drm_format_set *formats =
		wyo_output_get_primary_formats(wyo_output, WLR_BUFFER_CAP_DMABUF);

	if (!formats) {
		return true;
	}

	return wyo_drm_format_set_get(formats, format) != NULL;
}

bool output_try_direct_scanout(Output *output) {
	if (!output || !output->server || output->server->shutting_down || !output->wyo_output) {
		return false;
	}

	Server *server = output->server;

	if (server->drag.active || server->dnd_active) {
		return false;
	}

	if (!wl_list_empty(&server->popup_surfaces)) {
		return false;
	}

	if (output->wallpaper_fade || output->wallpaper_fade_anim.active) {
		return false;
	}

	// Rounded corners are applied in the render pass; direct scanout
	// would present square corners.
	if (server->config.corner_radius > 0.0) {
		return false;
	}

	View *view = output_fullscreen_view(output);
	if (!view || !view->root_tree) {
		return false;
	}

	if (view->anim_x.active ||
		view->anim_y.active ||
		view->anim_w.active ||
		view->anim_h.active ||
		view->anim_scale.active) {
		return false;
	}

	struct wyo_surface *surface = NULL;
	struct wlr_buffer *buffer = NULL;
	int count = 0;

	if (!find_single_scene_surface(view->root_tree, &surface, &buffer, &count)) {
		return false;
	}

	if (count != 1 || !surface || !buffer) {
		return false;
	}

	if (buffer->width != output->wyo_output->width ||
		buffer->height != output->wyo_output->height) {
		return false;
	}

	if (surface->current.transform != output->wyo_output->transform) {
		return false;
	}

	if (surface->current.scale != 1 &&
		(float)surface->current.scale != output->wyo_output->scale) {
		return false;
	}

	if (!surface_opaque_covers_buffer(surface, buffer)) {
		return false;
	}

	uint32_t buffer_format = 0;

	if (!buffer_get_dmabuf_format(buffer, &buffer_format)) {
		return false;
	}

	if (!buffer_format_supported(output->wyo_output, buffer_format)) {
		return false;
	}

	if (!wyo_output_is_direct_scanout_allowed(output->wyo_output)) {
		return false;
	}

	struct wyo_output_state state;
	wyo_output_state_init(&state);
	wyo_output_state_set_buffer(&state, buffer);

	pixman_region32_t damage;
	pixman_region32_init_rect(&damage, 0, 0, buffer->width, buffer->height);
	wyo_output_state_set_damage(&state, &damage);
	pixman_region32_fini(&damage);

	bool ok = wyo_output_commit_state(output->wyo_output, &state);
	wyo_output_state_finish(&state);

	if (ok) {
		output->render_pending = false;

		struct timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		wyo_surface_send_frame_done(surface, &now);
	}

	return ok;
}

bool output_has_fullscreen_view(Output *output) {
	if (!output || !output->server) return false;

	View *view;
	wl_list_for_each(view, &output->server->views, link) {
		if (view->output == output &&
			view->mapped &&
			view->fullscreen &&
			view->root_tree &&
			view->root_tree->node.enabled) {
			return true;
		}
	}

	return false;
}

static bool render_scene_output(Output *output) {
	if (!output || !output->scene_output) {
		return render_direct(output);
	}

	struct timespec ft_start;
	bool ft_active = wyo_scene_output_needs_frame(output->scene_output);
	if (ft_active) render_frame_timing_begin(&ft_start);
	bool ft_ok = wyo_scene_output_commit(output->scene_output, NULL);
	if (ft_active) render_frame_timing_end(&ft_start);
	if (!ft_ok) {
		return false;
	}

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	wyo_scene_output_send_frame_done(output->scene_output, &now);
	return true;
}

bool output_render_custom(struct Output *output) {
	if (!output) {
		return false;
	}

	output->render_pending = false;
	Server *server = output->server;
	if (!server) {
		return false;
	}

	if (!g_blur_tried) {
		g_blur_tried = true;
		if (wyo_renderer_is_gles2(server->renderer)) {
			GLScope scope;
			if (gl_scope_begin(server, &scope)) {
				blur_init(&g_blur, BLUR_MAX_TAPS);
				gl_scope_end(server, &scope);
			}
		}
	}

	BlurRect rects[MAX_BLUR_RECTS];
	int num_rects = 0;
	int blur_radius = 0;
	g_blur_border_count = 0;

	if (g_blur.initialized &&
	    (server->config.blur_rule_count > 0 || wyo_bg_blur_any()) &&
	    !output_has_fullscreen_view(output)) {
		num_rects = collect_blur_rects(
			server,
			output,
			server->scene_tree,
			-output->x,
			-output->y,
			rects,
			MAX_BLUR_RECTS,
			0,
			&blur_radius
		);
	}

	if (num_rects > 0 && blur_radius > 0) {
		return render_with_blur(output, rects, num_rects, blur_radius);
	}

	/*
	 * No blur to apply: let wlroots' scene renderer handle the frame. It
	 * tracks damage, renders only what changed and draws software cursors
	 * for us, which is far cheaper than repainting the whole output by hand
	 * on every cursor motion.
	 */
	return render_scene_output(output);
}

/* Release per-output blur scratch (2 full-res buffers + cached texture
 * views) when the blurred path has been idle >10s. Reallocated lazily
 * on the next blurred frame. Frees GPU/VRAM backing, not host heap. */
void render_trim_idle_blur(Server *server, uint64_t now_ms) {
	if (!server) {
		return;
	}
	Output *output;
	wl_list_for_each(output, &server->outputs, link) {
		if (!output->blur_last_use_ms ||
				now_ms - output->blur_last_use_ms < 10000ull) {
			continue;
		}
		render_output_cleanup(output);
		output->blur_last_use_ms = 0;
	}
}

void render_output_cleanup(Output *output) {
	if (!output) {
		return;
	}

	if (output->blur_sharp_tex) {
		wyo_texture_destroy(output->blur_sharp_tex);
		output->blur_sharp_tex = NULL;
	}
	if (output->blur_tex) {
		wyo_texture_destroy(output->blur_tex);
		output->blur_tex = NULL;
	}
	output->blur_sharp_tex_buf = NULL;
	output->blur_tex_buf = NULL;
	output->blur_sharp_tex_w = 0;
	output->blur_sharp_tex_h = 0;
	output->blur_tex_w = 0;
	output->blur_tex_h = 0;

	free(output->frame_textures);
	output->frame_textures = NULL;
	output->frame_textures_cap = 0;
	free(output->frame_surfaces);
	output->frame_surfaces = NULL;
	output->frame_surfaces_cap = 0;

	if (output->blur_backdrop) {
		wyo_buffer_unlock(output->blur_backdrop);
		output->blur_backdrop = NULL;
	}
	if (output->blur_blurred) {
		wyo_buffer_unlock(output->blur_blurred);
		output->blur_blurred = NULL;
	}

	output->blur_backdrop_w = 0;
	output->blur_backdrop_h = 0;
	output->blur_blurred_w = 0;
	output->blur_blurred_h = 0;
}

void render_cleanup(Server *server) {
	if (server && server->renderer && wyo_renderer_is_gles2(server->renderer)) {
		GLScope scope;
		if (gl_scope_begin(server, &scope)) {
			blur_fini(&g_blur);
			gl_scope_end(server, &scope);
		} else {
			memset(&g_blur, 0, sizeof(g_blur));
		}
	} else if (g_blur.initialized) {
		memset(&g_blur, 0, sizeof(g_blur));
	}
	g_blur_tried = false;

	if (server) {
		Output *output;
		wl_list_for_each(output, &server->outputs, link) {
			render_output_cleanup(output);
		}
	}
}


#define DMABUF_FEEDBACK_DEBOUNCE_FRAMES 30
#define HIGHLIGHT_DAMAGE_FADEOUT_TIME 250

void scene_node_get_size(struct wyo_scene_node *node, int *width, int *height);
struct wyo_scene_surface *wyo_scene_surface_try_from_buffer(
	struct wyo_scene_buffer *scene_buffer);

/*
 * Opt-in frame timing (WYO_FRAME_TIMING=1): measures how long rendering and
 * committing one output frame takes. Logged every 120 frames.
 */
static struct {
    bool initialized;
    bool enabled;
    uint64_t total_ns;
    uint64_t max_ns;
    uint32_t frames;
} frame_timing;

static uint64_t frame_timespec_ns(const struct timespec *ts) {
    return (uint64_t)ts->tv_sec * 1000000000ull + (uint64_t)ts->tv_nsec;
}

void render_frame_timing_begin(struct timespec *start) {
    if (!frame_timing.initialized) {
        frame_timing.enabled = getenv("WYO_FRAME_TIMING") != NULL;
        frame_timing.initialized = true;
    }
    if (frame_timing.enabled) {
        clock_gettime(CLOCK_MONOTONIC, start);
    }
}

void render_frame_timing_end(const struct timespec *start) {
    if (!frame_timing.enabled) return;
    struct timespec end;
    clock_gettime(CLOCK_MONOTONIC, &end);
    uint64_t ns = frame_timespec_ns(&end) - frame_timespec_ns(start);
    frame_timing.total_ns += ns;
    if (ns > frame_timing.max_ns) frame_timing.max_ns = ns;
    frame_timing.frames++;
    if (frame_timing.frames % 120 == 0) {
        fprintf(stderr, "wyoWM: frame timing: avg %.3f ms max %.3f ms over %u frames\n",
            (double)frame_timing.total_ns / frame_timing.frames / 1e6,
            (double)frame_timing.max_ns / 1e6, frame_timing.frames);
    }
}

/* ------------------------------------------------------------------ */
/* Scene graph, ported in-tree from wlroots 0.20.2 (MIT licensed).     */
/* ------------------------------------------------------------------ */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

static bool wyo_env_parse_bool(const char *name) {
	const char *value = getenv(name);
	return value != NULL && value[0] != '\0' && strcmp(value, "0") != 0;
}

static int wyo_env_parse_switch(const char *name, const char **options) {
	const char *value = getenv(name);
	for (int i = 0; value != NULL && options[i] != NULL; i++) {
		if (strcmp(value, options[i]) == 0) {
			return i;
		}
	}
	return 0;
}

static void wyo_timespec_sub(struct timespec *out, const struct timespec *a,
		const struct timespec *b) {
	out->tv_sec = a->tv_sec - b->tv_sec;
	out->tv_nsec = a->tv_nsec - b->tv_nsec;
	if (out->tv_nsec < 0) {
		out->tv_sec--;
		out->tv_nsec += 1000000000L;
	}
}

static int64_t wyo_timespec_to_msec(const struct timespec *ts) {
	return (int64_t)ts->tv_sec * 1000 + ts->tv_nsec / 1000000;
}

static int64_t wyo_timespec_to_nsec(const struct timespec *ts) {
	return (int64_t)ts->tv_sec * 1000000000 + ts->tv_nsec;
}

static void wyo_output_pending_resolution(struct wyo_output *output,
		const struct wyo_output_state *state, int *width, int *height) {
	if (state->committed & WYO_OUTPUT_STATE_MODE) {
		switch (state->mode_type) {
		case WYO_OUTPUT_STATE_MODE_FIXED:
			*width = state->mode->width;
			*height = state->mode->height;
			return;
		case WYO_OUTPUT_STATE_MODE_CUSTOM:
			*width = state->custom_mode.width;
			*height = state->custom_mode.height;
			return;
		}
		// Corrupted state (mode_type out of range): fall back to the
		// output size instead of aborting the compositor.
		static bool warned;
		if (!warned) {
			warned = true;
			fprintf(stderr, "wyoWM: invalid mode_type %d in output state, using output size\n",
				(int)state->mode_type);
		}
		*width = output->width;
		*height = output->height;
		return;
	} else {
		*width = output->width;
		*height = output->height;
	}
}

static void wyo_array_realloc(struct wl_array *arr, size_t size) {
	size_t alloc = arr->alloc > 0 && size > arr->alloc / 4 ? arr->alloc : 16;
	while (alloc < size) {
		alloc *= 2;
	}
	if (alloc == arr->alloc) {
		return;
	}
	void *data = realloc(arr->data, alloc);
	if (data == NULL) {
		return;
	}
	arr->data = data;
	arr->alloc = alloc;
}

struct wyo_scene_tree *wyo_scene_tree_from_node(struct wyo_scene_node *node) {
	assert(node->type == WYO_SCENE_NODE_TREE);
	struct wyo_scene_tree *tree = wl_container_of(node, tree, node);
	return tree;
}

struct wyo_scene_rect *wyo_scene_rect_from_node(struct wyo_scene_node *node) {
	assert(node->type == WYO_SCENE_NODE_RECT);
	struct wyo_scene_rect *rect = wl_container_of(node, rect, node);
	return rect;
}

struct wyo_scene_buffer *wyo_scene_buffer_from_node(
		struct wyo_scene_node *node) {
	assert(node->type == WYO_SCENE_NODE_BUFFER);
	struct wyo_scene_buffer *buffer = wl_container_of(node, buffer, node);
	return buffer;
}

struct wyo_scene *scene_node_get_root(struct wyo_scene_node *node) {
	struct wyo_scene_tree *tree;
	if (node->type == WYO_SCENE_NODE_TREE) {
		tree = wyo_scene_tree_from_node(node);
	} else {
		tree = node->parent;
	}

	while (tree->node.parent != NULL) {
		tree = tree->node.parent;
	}
	struct wyo_scene *scene = wl_container_of(tree, scene, tree);
	return scene;
}

static void scene_node_init(struct wyo_scene_node *node,
		enum wyo_scene_node_type type, struct wyo_scene_tree *parent) {
	*node = (struct wyo_scene_node){
		.type = type,
		.parent = parent,
		.enabled = true,
	};

	wl_list_init(&node->link);

	wl_signal_init(&node->events.destroy);
	pixman_region32_init(&node->visible);

	if (parent != NULL) {
		wl_list_insert(parent->children.prev, &node->link);
	}

	wyo_addon_set_init(&node->addons);
}

struct highlight_region {
	pixman_region32_t region;
	struct timespec when;
	struct wl_list link;
};

static void scene_buffer_set_buffer(struct wyo_scene_buffer *scene_buffer,
	struct wlr_buffer *buffer);
static void scene_buffer_set_texture(struct wyo_scene_buffer *scene_buffer,
	struct wlr_texture *texture);

void wyo_scene_node_destroy(struct wyo_scene_node *node) {
	if (node == NULL) {
		return;
	}

	// We want to call the destroy listeners before we do anything else
	// in case the destroy signal would like to remove children before they
	// are recursively destroyed.
	wl_signal_emit_mutable(&node->events.destroy, NULL);
	wyo_addon_set_finish(&node->addons);

	wyo_scene_node_set_enabled(node, false);

	struct wyo_scene *scene = scene_node_get_root(node);
	if (node->type == WYO_SCENE_NODE_BUFFER) {
		struct wyo_scene_buffer *scene_buffer = wyo_scene_buffer_from_node(node);

		uint64_t active = scene_buffer->active_outputs;
		if (active) {
			struct wyo_scene_output *scene_output;
			wl_list_for_each(scene_output, &scene->outputs, link) {
				if (active & (1ull << scene_output->index)) {
					wl_signal_emit_mutable(&scene_buffer->events.output_leave,
						scene_output);
				}
			}
		}

		scene_buffer_set_buffer(scene_buffer, NULL);
		scene_buffer_set_texture(scene_buffer, NULL);
		pixman_region32_fini(&scene_buffer->opaque_region);
		wyo_drm_syncobj_timeline_unref(scene_buffer->wait_timeline);

		assert(wl_list_empty(&scene_buffer->events.output_leave.listener_list));
		assert(wl_list_empty(&scene_buffer->events.output_enter.listener_list));
		assert(wl_list_empty(&scene_buffer->events.outputs_update.listener_list));
		assert(wl_list_empty(&scene_buffer->events.output_sample.listener_list));
		assert(wl_list_empty(&scene_buffer->events.frame_done.listener_list));
	} else if (node->type == WYO_SCENE_NODE_TREE) {
		struct wyo_scene_tree *scene_tree = wyo_scene_tree_from_node(node);

		if (scene_tree == &scene->tree) {
			assert(!node->parent);
			struct wyo_scene_output *scene_output, *scene_output_tmp;
			wl_list_for_each_safe(scene_output, scene_output_tmp, &scene->outputs, link) {
				wyo_scene_output_destroy(scene_output);
			}

			wl_list_remove(&scene->linux_dmabuf_v1_destroy.link);
		} else {
			assert(node->parent);
		}

		struct wyo_scene_node *child, *child_tmp;
		wl_list_for_each_safe(child, child_tmp,
				&scene_tree->children, link) {
			wyo_scene_node_destroy(child);
		}
	}

	assert(wl_list_empty(&node->events.destroy.listener_list));

	wl_list_remove(&node->link);
	pixman_region32_fini(&node->visible);
	free(node);
}

static void scene_tree_init(struct wyo_scene_tree *tree,
		struct wyo_scene_tree *parent) {
	*tree = (struct wyo_scene_tree){0};
	scene_node_init(&tree->node, WYO_SCENE_NODE_TREE, parent);
	wl_list_init(&tree->children);
}

struct wyo_scene *wyo_scene_create(void) {
	struct wyo_scene *scene = calloc(1, sizeof(*scene));
	if (scene == NULL) {
		return NULL;
	}

	scene_tree_init(&scene->tree, NULL);

	wl_list_init(&scene->outputs);
	wl_list_init(&scene->linux_dmabuf_v1_destroy.link);

	scene->restack_xwayland_surfaces = true;

	const char *debug_damage_options[] = {
		"none",
		"rerender",
		"highlight",
		NULL
	};

	scene->debug_damage_option = wyo_env_parse_switch("WYO_SCENE_DEBUG_DAMAGE", debug_damage_options);
	scene->direct_scanout = !wyo_env_parse_bool("WYO_SCENE_DISABLE_DIRECT_SCANOUT");
	scene->calculate_visibility = !wyo_env_parse_bool("WYO_SCENE_DISABLE_VISIBILITY");
	scene->highlight_transparent_region = wyo_env_parse_bool("WYO_SCENE_HIGHLIGHT_TRANSPARENT_REGION");

	return scene;
}

struct wyo_scene_tree *wyo_scene_tree_create(struct wyo_scene_tree *parent) {
	assert(parent);

	struct wyo_scene_tree *tree = calloc(1, sizeof(*tree));
	if (tree == NULL) {
		return NULL;
	}

	scene_tree_init(tree, parent);
	return tree;
}

typedef bool (*scene_node_box_iterator_func_t)(struct wyo_scene_node *node,
	int sx, int sy, void *data);

static bool _scene_nodes_in_box(struct wyo_scene_node *node, struct wlr_box *box,
		scene_node_box_iterator_func_t iterator, void *user_data, int lx, int ly) {
	if (!node->enabled) {
		return false;
	}

	switch (node->type) {
	case WYO_SCENE_NODE_TREE:;
		struct wyo_scene_tree *scene_tree = wyo_scene_tree_from_node(node);
		struct wyo_scene_node *child;
		wl_list_for_each_reverse(child, &scene_tree->children, link) {
			if (_scene_nodes_in_box(child, box, iterator, user_data, lx + child->x, ly + child->y)) {
				return true;
			}
		}
		break;
	case WYO_SCENE_NODE_RECT:
	case WYO_SCENE_NODE_BUFFER:;
		struct wlr_box node_box = { .x = lx, .y = ly };
		scene_node_get_size(node, &node_box.width, &node_box.height);

		if (wyo_box_intersection(&node_box, &node_box, box) &&
				iterator(node, lx, ly, user_data)) {
			return true;
		}
		break;
	}

	return false;
}

static bool scene_nodes_in_box(struct wyo_scene_node *node, struct wlr_box *box,
		scene_node_box_iterator_func_t iterator, void *user_data) {
	int x, y;
	wyo_scene_node_coords(node, &x, &y);

	return _scene_nodes_in_box(node, box, iterator, user_data, x, y);
}

static void scene_node_opaque_region(struct wyo_scene_node *node, int x, int y,
		pixman_region32_t *opaque) {
	int width, height;
	scene_node_get_size(node, &width, &height);
	// Rounded corners are transparent outside the arc, so the
	// node's opaque region must be inset by the corner radius.
	// Otherwise the visibility pass subtracts the full rectangle
	// from nodes below and the corner cut-outs show whatever was
	// cleared underneath instead of the border/backdrop.
	int inset = 0;

	if (node->type == WYO_SCENE_NODE_RECT) {
		struct wyo_scene_rect *scene_rect = wyo_scene_rect_from_node(node);
		if (scene_rect->color[3] != 1) {
			return;
		}
		inset = (int)lround(scene_rect->corner_radius);
		if (scene_rect->inner_inset > 0.0f) {
			/* Ring rect (border backdrop): only the frame between
			 * the outer box and the inner box is opaque; the centre
			 * is discarded by the shader. Reporting the full box
			 * makes the visibility/background-cull passes treat
			 * the centre as covered, leaving stale pixels there
			 * when nothing below repaints it. */
			int inner = (int)lround(scene_rect->inner_inset);
			int ow = width - 2 * inset, oh = height - 2 * inset;
			int iw = width - 2 * inner, ih = height - 2 * inner;
			pixman_region32_fini(opaque);
			pixman_region32_init_rect(opaque,
				ow > 0 ? x + inset : x, oh > 0 ? y + inset : y,
				ow > 0 ? ow : width, oh > 0 ? oh : height);
			if (iw > 0 && ih > 0) {
				pixman_region32_t hole;
				pixman_region32_init_rect(&hole, x + inner, y + inner, iw, ih);
				pixman_region32_subtract(opaque, opaque, &hole);
				pixman_region32_fini(&hole);
			}
			return;
		}
	} else if (node->type == WYO_SCENE_NODE_BUFFER) {
		struct wyo_scene_buffer *scene_buffer = wyo_scene_buffer_from_node(node);

		if (!scene_buffer->buffer) {
			return;
		}

		if (scene_buffer->opacity != 1) {
			return;
		}

		inset = (int)lround(scene_buffer->corner_radius);
		if (!scene_buffer->buffer_is_opaque) {
			pixman_region32_copy(opaque, &scene_buffer->opaque_region);
			pixman_region32_intersect_rect(opaque, opaque, 0, 0, width, height);
			pixman_region32_translate(opaque, x, y);
			if (inset > 0) {
				pixman_region32_intersect_rect(opaque, opaque,
					x + inset, y + inset,
					width > 2 * inset ? width - 2 * inset : 0,
					height > 2 * inset ? height - 2 * inset : 0);
			}
			return;
		}
	}

	if (inset > 0) {
		width -= 2 * inset;
		height -= 2 * inset;
		x += inset;
		y += inset;
		if (width <= 0 || height <= 0) {
			pixman_region32_fini(opaque);
			pixman_region32_init(opaque);
			return;
		}
	}
	pixman_region32_fini(opaque);
	pixman_region32_init_rect(opaque, x, y, width, height);
}

struct scene_update_data {
	pixman_region32_t *visible;
	const pixman_region32_t *update_region;
	struct wlr_box update_box;
	struct wl_list *outputs;
	bool calculate_visibility;
	bool restack_xwayland_surfaces;

#if WLR_HAS_XWAYLAND
	struct wyo_xwayland_surface *restack_above;
#endif
};

static uint32_t region_area(const pixman_region32_t *region) {
	uint32_t area = 0;

	int nrects;
	pixman_box32_t *rects = pixman_region32_rectangles(region, &nrects);
	for (int i = 0; i < nrects; ++i) {
		area += (rects[i].x2 - rects[i].x1) * (rects[i].y2 - rects[i].y1);
	}

	return area;
}

static void scale_region(pixman_region32_t *region, float scale, bool round_up) {
	wyo_region_scale(region, region, scale);

	if (round_up && floor(scale) != scale) {
		wyo_region_expand(region, region, 1);
	}
}

struct render_data {
	enum wl_output_transform transform;
	float scale;
	struct wlr_box logical;
	int trans_width, trans_height;

	struct wyo_scene_output *output;

	struct wlr_render_pass *render_pass;
	pixman_region32_t damage;
};

static void logical_to_buffer_coords(pixman_region32_t *region, const struct render_data *data,
		bool round_up) {
	enum wl_output_transform transform = wyo_output_transform_invert(data->transform);
	scale_region(region, data->scale, round_up);
	wyo_region_transform(region, region, transform, data->trans_width, data->trans_height);
}

static void output_to_buffer_coords(pixman_region32_t *damage, struct wyo_output *output) {
	int width, height;
	wyo_output_transformed_resolution(output, &width, &height);

	wyo_region_transform(damage, damage,
		wyo_output_transform_invert(output->transform), width, height);
}

static int scale_length(int length, int offset, float scale) {
	return round((offset + length) * scale) - round(offset * scale);
}

static void scale_box(struct wlr_box *box, float scale) {
	box->width = scale_length(box->width, box->x, scale);
	box->height = scale_length(box->height, box->y, scale);
	box->x = round(box->x * scale);
	box->y = round(box->y * scale);
}

static void transform_output_box(struct wlr_box *box, const struct render_data *data) {
	enum wl_output_transform transform = wyo_output_transform_invert(data->transform);
	scale_box(box, data->scale);
	wyo_box_transform(box, box, transform, data->trans_width, data->trans_height);
}

static void scene_output_damage(struct wyo_scene_output *scene_output,
		const pixman_region32_t *damage) {
	struct wyo_output *output = scene_output->output;

	pixman_region32_t clipped;
	pixman_region32_init(&clipped);
	pixman_region32_intersect_rect(&clipped, damage, 0, 0, output->width, output->height);

	if (!pixman_region32_empty(&clipped)) {
		wyo_output_schedule_frame(scene_output->output);
		wyo_damage_ring_add(&scene_output->damage_ring, &clipped);

		pixman_region32_union(&scene_output->pending_commit_damage,
			&scene_output->pending_commit_damage, &clipped);
	}

	pixman_region32_fini(&clipped);
}

static void scene_output_damage_whole(struct wyo_scene_output *scene_output) {
	struct wyo_output *output = scene_output->output;

	pixman_region32_t damage;
	pixman_region32_init_rect(&damage, 0, 0, output->width, output->height);
	scene_output_damage(scene_output, &damage);
	pixman_region32_fini(&damage);
}

/* Public whole-output damage: updates both the damage ring and
 * pending_commit_damage (the region wyo_scene_output_commit actually
 * repaints) and schedules a frame. Damaging only the ring is not
 * enough: needs_frame() keys off pending_commit_damage. */
void wyo_scene_output_damage_whole(struct wyo_scene_output *scene_output) {
	scene_output_damage_whole(scene_output);
}

static void scene_damage_outputs(struct wyo_scene *scene, const pixman_region32_t *damage) {
	if (pixman_region32_empty(damage)) {
		return;
	}

	struct wyo_scene_output *scene_output;
	wl_list_for_each(scene_output, &scene->outputs, link) {
		pixman_region32_t output_damage;
		pixman_region32_init(&output_damage);
		pixman_region32_copy(&output_damage, damage);
		pixman_region32_translate(&output_damage,
			-scene_output->x, -scene_output->y);
		scale_region(&output_damage, scene_output->output->scale, true);
		output_to_buffer_coords(&output_damage, scene_output->output);
		scene_output_damage(scene_output, &output_damage);
		pixman_region32_fini(&output_damage);
	}
}

static void update_node_update_outputs(struct wyo_scene_node *node,
		struct wl_list *outputs, struct wyo_scene_output *ignore,
		struct wyo_scene_output *force) {
	if (node->type != WYO_SCENE_NODE_BUFFER) {
		return;
	}

	struct wyo_scene_buffer *scene_buffer = wyo_scene_buffer_from_node(node);

	uint32_t largest_overlap = 0;
	struct wyo_scene_output *old_primary_output = scene_buffer->primary_output;
	scene_buffer->primary_output = NULL;

	size_t count = 0;
	uint64_t active_outputs = 0;

	if (!pixman_region32_empty(&node->visible)) {
		struct wyo_scene_output *scene_output;

		// Compute the region covered by all outputs, then intersect with the
		// node's visible region
		pixman_region32_t visible;
		pixman_region32_init(&visible);
		wl_list_for_each(scene_output, outputs, link) {
			int width, height;
			wyo_output_effective_resolution(scene_output->output, &width, &height);
			pixman_region32_union_rect(&visible, &visible,
				scene_output->x, scene_output->y, width, height);
		}
		pixman_region32_intersect(&visible, &visible, &node->visible);
		uint32_t visible_area = region_area(&visible);
		pixman_region32_fini(&visible);

		// let's update the outputs in two steps:
		//  - the primary outputs
		//  - the enter/leave signals
		// This ensures that the enter/leave signals can rely on the primary output
		// to have a reasonable value. Otherwise, they may get a value that's in
		// the middle of a calculation.
		wl_list_for_each(scene_output, outputs, link) {
			if (scene_output == ignore) {
				continue;
			}

			if (!scene_output->output->enabled) {
				continue;
			}

			struct wlr_box output_box = {
				.x = scene_output->x,
				.y = scene_output->y,
			};
			wyo_output_effective_resolution(scene_output->output,
				&output_box.width, &output_box.height);

			pixman_region32_t intersection;
			pixman_region32_init(&intersection);
			pixman_region32_intersect_rect(&intersection, &node->visible,
				output_box.x, output_box.y, output_box.width, output_box.height);
			uint32_t overlap = region_area(&intersection);
			pixman_region32_fini(&intersection);

			// If the overlap accounts for 10% of the visible node area or less,
			// ignore this output
			if (overlap > 0.1 * visible_area) {
				if (overlap >= largest_overlap) {
					largest_overlap = overlap;
					scene_buffer->primary_output = scene_output;
				}

				active_outputs |= 1ull << scene_output->index;
				count++;
			}
		}
	}

	uint64_t old_active = scene_buffer->active_outputs;
	scene_buffer->active_outputs = active_outputs;

	struct wyo_scene_output *scene_output;
	wl_list_for_each(scene_output, outputs, link) {
		uint64_t mask = 1ull << scene_output->index;
		bool intersects = active_outputs & mask;
		bool intersects_before = old_active & mask;

		if (intersects && !intersects_before) {
			wl_signal_emit_mutable(&scene_buffer->events.output_enter, scene_output);
		} else if (!intersects && intersects_before) {
			wl_signal_emit_mutable(&scene_buffer->events.output_leave, scene_output);
		}
	}

	// if there are active outputs on this node, we should always have a primary
	// output
	assert(!scene_buffer->active_outputs || scene_buffer->primary_output);

	// Skip output update event if nothing was updated
	if (old_active == active_outputs &&
			(!force || ((1ull << force->index) & ~active_outputs)) &&
			old_primary_output == scene_buffer->primary_output) {
		return;
	}

	struct wyo_scene_output *outputs_array[64];
	struct wyo_scene_outputs_update_event event = {
		.active = outputs_array,
		.size = count,
	};

	size_t i = 0;
	wl_list_for_each(scene_output, outputs, link) {
		if (~active_outputs & (1ull << scene_output->index)) {
			continue;
		}

		assert(i < count);
		outputs_array[i++] = scene_output;
	}

	wl_signal_emit_mutable(&scene_buffer->events.outputs_update, &event);
}

#if WLR_HAS_XWAYLAND
static struct wyo_xwayland_surface *scene_node_try_get_managed_xwayland_surface(
		struct wyo_scene_node *node) {
	if (node->type != WYO_SCENE_NODE_BUFFER) {
		return NULL;
	}

	struct wyo_scene_buffer *buffer_node = wyo_scene_buffer_from_node(node);
	struct wyo_scene_surface *surface_node = wyo_scene_surface_try_from_buffer(buffer_node);
	if (!surface_node) {
		return NULL;
	}

	struct wyo_xwayland_surface *xwayland_surface =
		wyo_xwayland_surface_try_from_surface(surface_node->surface);
	if (!xwayland_surface || xwayland_surface->override_redirect) {
		return NULL;
	}

	return xwayland_surface;
}

static void restack_xwayland_surface(struct wyo_scene_node *node,
		struct wlr_box *box, struct scene_update_data *data) {
	struct wyo_xwayland_surface *xwayland_surface =
		scene_node_try_get_managed_xwayland_surface(node);
	if (!xwayland_surface) {
		return;
	}

	// ensure this node is entirely inside the update region. If not, we can't
	// restack this node since we're not considering the whole thing.
	if (wyo_box_contains_box(&data->update_box, box)) {
		if (data->restack_above) {
			wyo_xwayland_surface_restack(xwayland_surface, data->restack_above, XCB_STACK_MODE_BELOW);
		} else {
			wyo_xwayland_surface_restack(xwayland_surface, NULL, XCB_STACK_MODE_ABOVE);
		}
	}

	data->restack_above = xwayland_surface;
}
#endif

static bool scene_node_update_iterator(struct wyo_scene_node *node,
		int lx, int ly, void *_data) {
	struct scene_update_data *data = _data;

	struct wlr_box box = { .x = lx, .y = ly };
	scene_node_get_size(node, &box.width, &box.height);

	pixman_region32_subtract(&node->visible, &node->visible, data->update_region);
	pixman_region32_union(&node->visible, &node->visible, data->visible);
	pixman_region32_intersect_rect(&node->visible, &node->visible,
		lx, ly, box.width, box.height);

	if (data->calculate_visibility) {
		pixman_region32_t opaque;
		pixman_region32_init(&opaque);
		scene_node_opaque_region(node, lx, ly, &opaque);
		pixman_region32_subtract(data->visible, data->visible, &opaque);
		pixman_region32_fini(&opaque);
	}

	update_node_update_outputs(node, data->outputs, NULL, NULL);
#if WLR_HAS_XWAYLAND
	if (data->restack_xwayland_surfaces) {
		restack_xwayland_surface(node, &box, data);
	}
#endif

	return false;
}

static void scene_node_visibility(struct wyo_scene_node *node,
		pixman_region32_t *visible) {
	if (!node->enabled) {
		return;
	}

	if (node->type == WYO_SCENE_NODE_TREE) {
		struct wyo_scene_tree *scene_tree = wyo_scene_tree_from_node(node);
		struct wyo_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_node_visibility(child, visible);
		}
		return;
	}

	pixman_region32_union(visible, visible, &node->visible);
}

static void scene_node_bounds(struct wyo_scene_node *node,
		int x, int y, pixman_region32_t *visible) {
	if (!node->enabled) {
		return;
	}

	if (node->type == WYO_SCENE_NODE_TREE) {
		struct wyo_scene_tree *scene_tree = wyo_scene_tree_from_node(node);
		struct wyo_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_node_bounds(child, x + child->x, y + child->y, visible);
		}
		return;
	}

	int width, height;
	scene_node_get_size(node, &width, &height);
	pixman_region32_union_rect(visible, visible, x, y, width, height);
}

static void scene_update_region(struct wyo_scene *scene,
		const pixman_region32_t *update_region) {
	pixman_region32_t visible;
	pixman_region32_init(&visible);
	pixman_region32_copy(&visible, update_region);

	struct pixman_box32 *region_box = pixman_region32_extents(update_region);
	struct scene_update_data data = {
		.visible = &visible,
		.update_region = update_region,
		.update_box = {
			.x = region_box->x1,
			.y = region_box->y1,
			.width = region_box->x2 - region_box->x1,
			.height = region_box->y2 - region_box->y1,
		},
		.outputs = &scene->outputs,
		.calculate_visibility = scene->calculate_visibility,
		.restack_xwayland_surfaces = scene->restack_xwayland_surfaces,
	};

	// update node visibility and output enter/leave events
	scene_nodes_in_box(&scene->tree.node, &data.update_box, scene_node_update_iterator, &data);

	pixman_region32_fini(&visible);
}

static void scene_node_cleanup_when_disabled(struct wyo_scene_node *node,
		bool xwayland_restack, struct wl_list *outputs) {
	if (node->type == WYO_SCENE_NODE_TREE) {
		struct wyo_scene_tree *scene_tree = wyo_scene_tree_from_node(node);
		struct wyo_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			if (!child->enabled) {
				continue;
			}

			scene_node_cleanup_when_disabled(child, xwayland_restack, outputs);
		}
		return;
	}

	pixman_region32_clear(&node->visible);
	update_node_update_outputs(node, outputs, NULL, NULL);

#if WLR_HAS_XWAYLAND
	if (xwayland_restack) {
		struct wyo_xwayland_surface *xwayland_surface =
			scene_node_try_get_managed_xwayland_surface(node);
		if (!xwayland_surface) {
			return;
		}

		wyo_xwayland_surface_restack(xwayland_surface, NULL, XCB_STACK_MODE_BELOW);
	}
#endif
}

/**
 * Updates the nodes visibility, xwayland restacking, send leave/enter events
 * and damages the screen. The damage region is used to not only damage the
 * screen, but to direct the update logic to only update certain parts of the
 * screen and not the whole thing. If a NULL damage is given, the damage is
 * assumed to be the previous nodes visibility.
 *
 * Currently, the only usage for an explicit damage is for update scenarios where
 * the scene node might be enabled/disabled. If the scene node is disabled, the
 * update logic will ignore the node. This is normally desirable as most update
 * scenarios like updating the color or whatever. However, it's not what we want
 * when disabling the node. Note that reparenting the node could lead to the node
 * being reparented to a disabled super tree.
 */
static void scene_node_update(struct wyo_scene_node *node,
		pixman_region32_t *damage) {
	struct wyo_scene *scene = scene_node_get_root(node);

	int x, y;
	if (!wyo_scene_node_coords(node, &x, &y)) {
		// We assume explicit damage on a disabled tree means the node was just
		// disabled.
		if (damage) {
			scene_node_cleanup_when_disabled(node, scene->restack_xwayland_surfaces, &scene->outputs);

			scene_update_region(scene, damage);
			scene_damage_outputs(scene, damage);
			pixman_region32_fini(damage);
		}

		return;
	}

	pixman_region32_t visible;
	if (!damage) {
		pixman_region32_init(&visible);
		scene_node_visibility(node, &visible);
		damage = &visible;
	}

	pixman_region32_t update_region;
	pixman_region32_init(&update_region);
	pixman_region32_copy(&update_region, damage);
	scene_node_bounds(node, x, y, &update_region);

	scene_update_region(scene, &update_region);
	pixman_region32_fini(&update_region);

	scene_node_visibility(node, damage);
	scene_damage_outputs(scene, damage);
	pixman_region32_fini(damage);
}

struct wyo_scene_rect *wyo_scene_rect_create(struct wyo_scene_tree *parent,
		int width, int height, const float color[static 4]) {
	assert(parent);
	assert(width >= 0 && height >= 0);

	struct wyo_scene_rect *scene_rect = calloc(1, sizeof(*scene_rect));
	if (scene_rect == NULL) {
		return NULL;
	}
	scene_node_init(&scene_rect->node, WYO_SCENE_NODE_RECT, parent);

	scene_rect->width = width;
	scene_rect->height = height;
	memcpy(scene_rect->color, color, sizeof(scene_rect->color));

	scene_node_update(&scene_rect->node, NULL);

	return scene_rect;
}

void wyo_scene_rect_set_size(struct wyo_scene_rect *rect, int width, int height) {
	if (rect->width == width && rect->height == height) {
		return;
	}

	assert(width >= 0 && height >= 0);

	rect->width = width;
	rect->height = height;
	scene_node_update(&rect->node, NULL);
}

void wyo_scene_rect_set_color(struct wyo_scene_rect *rect, const float color[static 4]) {
	if (memcmp(rect->color, color, sizeof(rect->color)) == 0) {
		return;
	}

	memcpy(rect->color, color, sizeof(rect->color));
	scene_node_update(&rect->node, NULL);
}

void wyo_scene_rect_set_corner_radius(struct wyo_scene_rect *rect, float radius) {
	if (radius < 0.0f) {
		radius = 0.0f;
	}
	if (rect->corner_radius == radius) {
		return;
	}
	rect->corner_radius = radius;
	scene_node_update(&rect->node, NULL);
}

void wyo_scene_rect_set_inner(struct wyo_scene_rect *rect, float inset, float inner_radius) {
	if (inset < 0.0f) {
		inset = 0.0f;
	}
	if (inner_radius < 0.0f) {
		inner_radius = 0.0f;
	}
	if (rect->inner_inset == inset && rect->inner_radius == inner_radius) {
		return;
	}
	rect->inner_inset = inset;
	rect->inner_radius = inner_radius;
	scene_node_update(&rect->node, NULL);
}

static void scene_buffer_handle_buffer_release(struct wl_listener *listener,
		void *data) {
	struct wyo_scene_buffer *scene_buffer =
		wl_container_of(listener, scene_buffer, buffer_release);

	scene_buffer->buffer = NULL;
	wl_list_remove(&scene_buffer->buffer_release.link);
	wl_list_init(&scene_buffer->buffer_release.link);
}

static void scene_buffer_set_buffer(struct wyo_scene_buffer *scene_buffer,
		struct wlr_buffer *buffer) {
	wl_list_remove(&scene_buffer->buffer_release.link);
	wl_list_init(&scene_buffer->buffer_release.link);
	if (scene_buffer->own_buffer) {
		wyo_buffer_unlock(scene_buffer->buffer);
	}
	scene_buffer->buffer = NULL;
	scene_buffer->own_buffer = false;
	scene_buffer->buffer_width = scene_buffer->buffer_height = 0;
	scene_buffer->buffer_is_opaque = false;

	if (!buffer) {
		return;
	}

	scene_buffer->own_buffer = true;
	scene_buffer->buffer = wyo_buffer_lock(buffer);
	scene_buffer->buffer_width = buffer->width;
	scene_buffer->buffer_height = buffer->height;
	scene_buffer->buffer_is_opaque = wyo_buffer_is_opaque(buffer);

	scene_buffer->buffer_release.notify = scene_buffer_handle_buffer_release;
	wl_signal_add(&buffer->events.release, &scene_buffer->buffer_release);
}

static void scene_buffer_handle_renderer_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_scene_buffer *scene_buffer = wl_container_of(listener, scene_buffer, renderer_destroy);
	scene_buffer_set_texture(scene_buffer, NULL);
}

static void scene_buffer_set_texture(struct wyo_scene_buffer *scene_buffer,
		struct wlr_texture *texture) {
	wl_list_remove(&scene_buffer->renderer_destroy.link);
	wyo_texture_destroy(scene_buffer->texture);
	scene_buffer->texture = texture;

	if (texture != NULL) {
		scene_buffer->renderer_destroy.notify = scene_buffer_handle_renderer_destroy;
		wl_signal_add(&texture->renderer->events.destroy, &scene_buffer->renderer_destroy);
	} else {
		wl_list_init(&scene_buffer->renderer_destroy.link);
	}
}

static void scene_buffer_set_wait_timeline(struct wyo_scene_buffer *scene_buffer,
		struct wlr_drm_syncobj_timeline *timeline, uint64_t point) {
	wyo_drm_syncobj_timeline_unref(scene_buffer->wait_timeline);
	if (timeline != NULL) {
		scene_buffer->wait_timeline = wyo_drm_syncobj_timeline_ref(timeline);
		scene_buffer->wait_point = point;
	} else {
		scene_buffer->wait_timeline = NULL;
		scene_buffer->wait_point = 0;
	}
}

struct wyo_scene_buffer *wyo_scene_buffer_create(struct wyo_scene_tree *parent,
		struct wlr_buffer *buffer) {
	struct wyo_scene_buffer *scene_buffer = calloc(1, sizeof(*scene_buffer));
	if (scene_buffer == NULL) {
		return NULL;
	}
	assert(parent);
	scene_node_init(&scene_buffer->node, WYO_SCENE_NODE_BUFFER, parent);

	wl_signal_init(&scene_buffer->events.outputs_update);
	wl_signal_init(&scene_buffer->events.output_enter);
	wl_signal_init(&scene_buffer->events.output_leave);
	wl_signal_init(&scene_buffer->events.output_sample);
	wl_signal_init(&scene_buffer->events.frame_done);

	pixman_region32_init(&scene_buffer->opaque_region);
	wl_list_init(&scene_buffer->buffer_release.link);
	wl_list_init(&scene_buffer->renderer_destroy.link);
	scene_buffer->opacity = 1;
	// Defaults matching the surface-commit path: the named primaries
	// and transfer-function enums have no zero value, and rendering a
	// buffer that never went through a surface commit must not hit
	// the converters with 0.
	scene_buffer->primaries = WLR_COLOR_NAMED_PRIMARIES_SRGB;
	scene_buffer->transfer_function = WLR_COLOR_TRANSFER_FUNCTION_GAMMA22;

	scene_buffer_set_buffer(scene_buffer, buffer);
	scene_node_update(&scene_buffer->node, NULL);

	return scene_buffer;
}

void wyo_scene_buffer_set_buffer_with_options(struct wyo_scene_buffer *scene_buffer,
		struct wlr_buffer *buffer, const struct wyo_scene_buffer_set_buffer_options *options) {
	const struct wyo_scene_buffer_set_buffer_options default_options = {0};
	if (options == NULL) {
		options = &default_options;
	}

	// specifying a region for a NULL buffer doesn't make sense. We need to know
	// about the buffer to scale the buffer local coordinates down to scene
	// coordinates.
	assert(buffer || !options->damage);

	bool mapped = buffer != NULL;
	bool prev_mapped = scene_buffer->buffer != NULL || scene_buffer->texture != NULL;

	if (!mapped && !prev_mapped) {
		// unmapping already unmapped buffer - noop
		return;
	}

	// if this node used to not be mapped or its previous displayed
	// buffer region will be different from what the new buffer would
	// produce we need to update the node.
	bool update = mapped != prev_mapped;
	if (buffer != NULL && scene_buffer->dst_width == 0 && scene_buffer->dst_height == 0) {
		update = update || scene_buffer->buffer_width != buffer->width ||
			scene_buffer->buffer_height != buffer->height;
	}

	// If this is a buffer change, check if it's a single pixel buffer.
	// Cache that so we can still apply rendering optimisations even when
	// the original buffer has been freed after texture upload.
	if (buffer != scene_buffer->buffer) {
		scene_buffer->is_single_pixel_buffer = false;
		struct wlr_client_buffer *client_buffer = NULL;
		if (buffer != NULL) {
			client_buffer = wyo_client_buffer_get(buffer);
		}
		if (client_buffer != NULL && client_buffer->source != NULL) {
			struct wlr_single_pixel_buffer_v1 *single_pixel_buffer =
				wyo_single_pixel_buffer_v1_try_from_buffer(client_buffer->source);
			if (single_pixel_buffer != NULL) {
				scene_buffer->is_single_pixel_buffer = true;
				scene_buffer->single_pixel_buffer_color[0] = single_pixel_buffer->r;
				scene_buffer->single_pixel_buffer_color[1] = single_pixel_buffer->g;
				scene_buffer->single_pixel_buffer_color[2] = single_pixel_buffer->b;
				scene_buffer->single_pixel_buffer_color[3] = single_pixel_buffer->a;
			}
		}
	}

	scene_buffer_set_buffer(scene_buffer, buffer);
	scene_buffer_set_texture(scene_buffer, NULL);
	scene_buffer_set_wait_timeline(scene_buffer,
		options->wait_timeline, options->wait_point);

	if (update) {
		scene_node_update(&scene_buffer->node, NULL);
		// updating the node will already damage the whole node for us. Return
		// early to not damage again
		return;
	}

	int lx, ly;
	if (!wyo_scene_node_coords(&scene_buffer->node, &lx, &ly)) {
		return;
	}

	pixman_region32_t fallback_damage;
	pixman_region32_init_rect(&fallback_damage, 0, 0, buffer->width, buffer->height);
	const pixman_region32_t *damage = options->damage;
	if (!damage) {
		damage = &fallback_damage;
	}

	struct wlr_fbox box = scene_buffer->src_box;
	if (wyo_fbox_empty(&box)) {
		box.x = 0;
		box.y = 0;
		box.width = buffer->width;
		box.height = buffer->height;
	}

	wyo_fbox_transform(&box, &box, scene_buffer->transform,
		buffer->width, buffer->height);

	float scale_x, scale_y;
	if (scene_buffer->dst_width || scene_buffer->dst_height) {
		scale_x = scene_buffer->dst_width / box.width;
		scale_y = scene_buffer->dst_height / box.height;
	} else {
		scale_x = buffer->width / box.width;
		scale_y = buffer->height / box.height;
	}

	pixman_region32_t trans_damage;
	pixman_region32_init(&trans_damage);
	wyo_region_transform(&trans_damage, damage,
		scene_buffer->transform, buffer->width, buffer->height);
	pixman_region32_intersect_rect(&trans_damage, &trans_damage,
		box.x, box.y, box.width, box.height);
	pixman_region32_translate(&trans_damage, -box.x, -box.y);

	struct wyo_scene *scene = scene_node_get_root(&scene_buffer->node);
	struct wyo_scene_output *scene_output;
	wl_list_for_each(scene_output, &scene->outputs, link) {
		float output_scale = scene_output->output->scale;
		float output_scale_x = output_scale * scale_x;
		float output_scale_y = output_scale * scale_y;
		pixman_region32_t output_damage;
		pixman_region32_init(&output_damage);
		wyo_region_scale_xy(&output_damage, &trans_damage,
			output_scale_x, output_scale_y);

		// One output pixel will match (buffer_scale_x)x(buffer_scale_y) buffer pixels.
		// If the buffer is upscaled on the given axis (output_scale_* > 1.0,
		// buffer_scale_* < 1.0), its contents will bleed into adjacent
		// (ceil(output_scale_* / 2)) output pixels because of linear filtering.
		// Additionally, if the buffer is downscaled (output_scale_* < 1.0,
		// buffer_scale_* > 1.0), and one output pixel matches a non-integer number of
		// buffer pixels, its contents will bleed into neighboring output pixels.
		// Handle both cases by computing buffer_scale_{x,y} and checking if they are
		// integer numbers; ceilf() is used to ensure that the distance is at least 1.
		float buffer_scale_x = 1.0f / output_scale_x;
		float buffer_scale_y = 1.0f / output_scale_y;
		int dist_x = floor(buffer_scale_x) != buffer_scale_x ?
			(int)ceilf(output_scale_x / 2.0f) : 0;
		int dist_y = floor(buffer_scale_y) != buffer_scale_y ?
			(int)ceilf(output_scale_y / 2.0f) : 0;
		// TODO: expand with per-axis distances
		wyo_region_expand(&output_damage, &output_damage,
			dist_x >= dist_y ? dist_x : dist_y);

		pixman_region32_t cull_region;
		pixman_region32_init(&cull_region);
		pixman_region32_copy(&cull_region, &scene_buffer->node.visible);
		scale_region(&cull_region, output_scale, true);
		pixman_region32_translate(&cull_region, -lx * output_scale, -ly * output_scale);
		pixman_region32_intersect(&output_damage, &output_damage, &cull_region);
		pixman_region32_fini(&cull_region);

		pixman_region32_translate(&output_damage,
			(int)round((lx - scene_output->x) * output_scale),
			(int)round((ly - scene_output->y) * output_scale));
		output_to_buffer_coords(&output_damage, scene_output->output);
		scene_output_damage(scene_output, &output_damage);
		pixman_region32_fini(&output_damage);
	}

	pixman_region32_fini(&trans_damage);
	pixman_region32_fini(&fallback_damage);
}

void wyo_scene_buffer_set_buffer_with_damage(struct wyo_scene_buffer *scene_buffer,
		struct wlr_buffer *buffer, const pixman_region32_t *damage) {
	const struct wyo_scene_buffer_set_buffer_options options = {
		.damage = damage,
	};
	wyo_scene_buffer_set_buffer_with_options(scene_buffer, buffer, &options);
}

void wyo_scene_buffer_set_buffer(struct wyo_scene_buffer *scene_buffer,
		struct wlr_buffer *buffer)  {
	wyo_scene_buffer_set_buffer_with_options(scene_buffer, buffer, NULL);
}

void wyo_scene_buffer_set_opaque_region(struct wyo_scene_buffer *scene_buffer,
		const pixman_region32_t *region) {
	if (pixman_region32_equal(&scene_buffer->opaque_region, region)) {
		return;
	}

	pixman_region32_copy(&scene_buffer->opaque_region, region);

	int x, y;
	if (!wyo_scene_node_coords(&scene_buffer->node, &x, &y)) {
		return;
	}

	pixman_region32_t update_region;
	pixman_region32_init(&update_region);
	scene_node_bounds(&scene_buffer->node, x, y, &update_region);
	scene_update_region(scene_node_get_root(&scene_buffer->node), &update_region);
	pixman_region32_fini(&update_region);
}

void wyo_scene_buffer_set_source_box(struct wyo_scene_buffer *scene_buffer,
		const struct wlr_fbox *box) {
	if (wyo_fbox_equal(&scene_buffer->src_box, box)) {
		return;
	}

	if (box != NULL) {
		assert(box->x >= 0 && box->y >= 0 && box->width >= 0 && box->height >= 0);
		scene_buffer->src_box = *box;
	} else {
		scene_buffer->src_box = (struct wlr_fbox){0};
	}

	scene_node_update(&scene_buffer->node, NULL);
}

void wyo_scene_buffer_set_dest_size(struct wyo_scene_buffer *scene_buffer,
		int width, int height) {
	if (scene_buffer->dst_width == width && scene_buffer->dst_height == height) {
		return;
	}

	assert(width >= 0 && height >= 0);
	scene_buffer->dst_width = width;
	scene_buffer->dst_height = height;
	scene_node_update(&scene_buffer->node, NULL);
}

void wyo_scene_buffer_set_transform(struct wyo_scene_buffer *scene_buffer,
		enum wl_output_transform transform) {
	if (scene_buffer->transform == transform) {
		return;
	}

	scene_buffer->transform = transform;
	scene_node_update(&scene_buffer->node, NULL);
}

void wyo_scene_buffer_send_frame_done(struct wyo_scene_buffer *scene_buffer,
		struct wyo_scene_frame_done_event *event) {
	if (!pixman_region32_empty(&scene_buffer->node.visible)) {
		wl_signal_emit_mutable(&scene_buffer->events.frame_done, event);
	}
}

void wyo_scene_buffer_set_opacity(struct wyo_scene_buffer *scene_buffer,
		float opacity) {
	if (scene_buffer->opacity == opacity) {
		return;
	}

	assert(opacity >= 0 && opacity <= 1);
	scene_buffer->opacity = opacity;
	scene_node_update(&scene_buffer->node, NULL);
}

void wyo_scene_buffer_set_corner_radius(struct wyo_scene_buffer *scene_buffer,
		float radius) {
	if (radius < 0.0f) {
		radius = 0.0f;
	}
	if (scene_buffer->corner_radius == radius) {
		return;
	}
	scene_buffer->corner_radius = radius;
	scene_node_update(&scene_buffer->node, NULL);
}

void wyo_scene_buffer_set_filter_mode(struct wyo_scene_buffer *scene_buffer,
		enum wlr_scale_filter_mode filter_mode) {
	if (scene_buffer->filter_mode == filter_mode) {
		return;
	}

	scene_buffer->filter_mode = filter_mode;
	scene_node_update(&scene_buffer->node, NULL);
}

void wyo_scene_buffer_set_transfer_function(struct wyo_scene_buffer *scene_buffer,
		enum wlr_color_transfer_function transfer_function) {
	if (scene_buffer->transfer_function == transfer_function) {
		return;
	}

	scene_buffer->transfer_function = transfer_function;
	scene_node_update(&scene_buffer->node, NULL);
}

void wyo_scene_buffer_set_primaries(struct wyo_scene_buffer *scene_buffer,
		enum wlr_color_named_primaries primaries) {
	if (scene_buffer->primaries == primaries) {
		return;
	}

	scene_buffer->primaries = primaries;
	scene_node_update(&scene_buffer->node, NULL);
}

void wyo_scene_buffer_set_color_encoding(struct wyo_scene_buffer *scene_buffer,
		enum wlr_color_encoding color_encoding) {
	if (scene_buffer->color_encoding == color_encoding) {
		return;
	}

	scene_buffer->color_encoding = color_encoding;
	scene_node_update(&scene_buffer->node, NULL);
}

void wyo_scene_buffer_set_color_range(struct wyo_scene_buffer *scene_buffer,
		enum wlr_color_range color_range) {
	if (scene_buffer->color_range == color_range) {
		return;
	}

	scene_buffer->color_range = color_range;
	scene_node_update(&scene_buffer->node, NULL);
}

static struct wlr_texture *scene_buffer_get_texture(
		struct wyo_scene_buffer *scene_buffer, struct wlr_renderer *renderer) {
	if (scene_buffer->buffer == NULL || scene_buffer->texture != NULL) {
		return scene_buffer->texture;
	}

	struct wlr_client_buffer *client_buffer =
		wyo_client_buffer_get(scene_buffer->buffer);
	if (client_buffer != NULL) {
		return client_buffer->texture;
	}

	struct wlr_texture *texture =
		wyo_texture_from_buffer(renderer, scene_buffer->buffer);
	if (texture != NULL && scene_buffer->own_buffer) {
		scene_buffer->own_buffer = false;
		wyo_buffer_unlock(scene_buffer->buffer);
	}
	scene_buffer_set_texture(scene_buffer, texture);
	return texture;
}

void scene_node_get_size(struct wyo_scene_node *node, int *width, int *height) {
	*width = 0;
	*height = 0;

	switch (node->type) {
	case WYO_SCENE_NODE_TREE:
		return;
	case WYO_SCENE_NODE_RECT:;
		struct wyo_scene_rect *scene_rect = wyo_scene_rect_from_node(node);
		*width = scene_rect->width;
		*height = scene_rect->height;
		break;
	case WYO_SCENE_NODE_BUFFER:;
		struct wyo_scene_buffer *scene_buffer = wyo_scene_buffer_from_node(node);
		if (scene_buffer->dst_width > 0 && scene_buffer->dst_height > 0) {
			*width = scene_buffer->dst_width;
			*height = scene_buffer->dst_height;
		} else {
			*width = scene_buffer->buffer_width;
			*height = scene_buffer->buffer_height;
			wyo_output_transform_coords(scene_buffer->transform, width, height);
		}
		break;
	}
}

void wyo_scene_node_set_enabled(struct wyo_scene_node *node, bool enabled) {
	if (node->enabled == enabled) {
		return;
	}

	int x, y;
	pixman_region32_t visible;
	pixman_region32_init(&visible);
	if (wyo_scene_node_coords(node, &x, &y)) {
		scene_node_visibility(node, &visible);
	}

	node->enabled = enabled;

	scene_node_update(node, &visible);
}

void wyo_scene_node_set_position(struct wyo_scene_node *node, int x, int y) {
	if (node->x == x && node->y == y) {
		return;
	}

	node->x = x;
	node->y = y;
	scene_node_update(node, NULL);
}

void wyo_scene_node_place_above(struct wyo_scene_node *node,
		struct wyo_scene_node *sibling) {
	assert(node != sibling);
	assert(node->parent == sibling->parent);

	if (node->link.prev == &sibling->link) {
		return;
	}

	wl_list_remove(&node->link);
	wl_list_insert(&sibling->link, &node->link);
	scene_node_update(node, NULL);
}

void wyo_scene_node_place_below(struct wyo_scene_node *node,
		struct wyo_scene_node *sibling) {
	assert(node != sibling);
	assert(node->parent == sibling->parent);

	if (node->link.next == &sibling->link) {
		return;
	}

	wl_list_remove(&node->link);
	wl_list_insert(sibling->link.prev, &node->link);
	scene_node_update(node, NULL);
}

void wyo_scene_node_raise_to_top(struct wyo_scene_node *node) {
	struct wyo_scene_node *current_top = wl_container_of(
		node->parent->children.prev, current_top, link);
	if (node == current_top) {
		return;
	}
	wyo_scene_node_place_above(node, current_top);
}

void wyo_scene_node_lower_to_bottom(struct wyo_scene_node *node) {
	struct wyo_scene_node *current_bottom = wl_container_of(
		node->parent->children.next, current_bottom, link);
	if (node == current_bottom) {
		return;
	}
	wyo_scene_node_place_below(node, current_bottom);
}

void wyo_scene_node_reparent(struct wyo_scene_node *node,
		struct wyo_scene_tree *new_parent) {
	assert(new_parent != NULL);

	if (node->parent == new_parent) {
		return;
	}

	/* Ensure that a node cannot become its own ancestor */
	for (struct wyo_scene_tree *ancestor = new_parent; ancestor != NULL;
			ancestor = ancestor->node.parent) {
		assert(&ancestor->node != node);
	}

	int x, y;
	pixman_region32_t visible;
	pixman_region32_init(&visible);
	if (wyo_scene_node_coords(node, &x, &y)) {
		scene_node_visibility(node, &visible);
	}

	wl_list_remove(&node->link);
	node->parent = new_parent;
	wl_list_insert(new_parent->children.prev, &node->link);
	scene_node_update(node, &visible);
}

bool wyo_scene_node_coords(struct wyo_scene_node *node,
		int *lx_ptr, int *ly_ptr) {
	assert(node);

	int lx = 0, ly = 0;
	bool enabled = true;
	while (true) {
		lx += node->x;
		ly += node->y;
		enabled = enabled && node->enabled;
		if (node->parent == NULL) {
			break;
		}

		node = &node->parent->node;
	}

	*lx_ptr = lx;
	*ly_ptr = ly;
	return enabled;
}

static void scene_node_for_each_scene_buffer(struct wyo_scene_node *node,
		int lx, int ly, wyo_scene_buffer_iterator_func_t user_iterator,
		void *user_data) {
	if (!node->enabled) {
		return;
	}

	lx += node->x;
	ly += node->y;

	if (node->type == WYO_SCENE_NODE_BUFFER) {
		struct wyo_scene_buffer *scene_buffer = wyo_scene_buffer_from_node(node);
		user_iterator(scene_buffer, lx, ly, user_data);
	} else if (node->type == WYO_SCENE_NODE_TREE) {
		struct wyo_scene_tree *scene_tree = wyo_scene_tree_from_node(node);
		struct wyo_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_node_for_each_scene_buffer(child, lx, ly, user_iterator, user_data);
		}
	}
}

void wyo_scene_node_for_each_buffer(struct wyo_scene_node *node,
		wyo_scene_buffer_iterator_func_t user_iterator, void *user_data) {
	scene_node_for_each_scene_buffer(node, 0, 0, user_iterator, user_data);
}

struct node_at_data {
	double lx, ly;
	double rx, ry;
	struct wyo_scene_node *node;
};

static bool scene_node_at_iterator(struct wyo_scene_node *node,
		int lx, int ly, void *data) {
	struct node_at_data *at_data = data;

	double rx = at_data->lx - lx;
	double ry = at_data->ly - ly;

	if (node->type == WYO_SCENE_NODE_BUFFER) {
		struct wyo_scene_buffer *scene_buffer = wyo_scene_buffer_from_node(node);

		if (scene_buffer->point_accepts_input &&
				!scene_buffer->point_accepts_input(scene_buffer, &rx, &ry)) {
			return false;
		}

		/* Rounded corners cut out pointer input in the corner arcs
		 * (same SDF as the render shader; logical-pixel units). */
		if (scene_buffer->corner_radius > 0.0f &&
				scene_buffer->dst_width > 0 && scene_buffer->dst_height > 0) {
			double r = scene_buffer->corner_radius;
			double w = scene_buffer->dst_width;
			double h = scene_buffer->dst_height;
			double max_r = (w < h ? w : h) * 0.5;
			if (r > max_r) {
				r = max_r;
			}
			double qx = fabs(rx - w * 0.5) - (w * 0.5 - r);
			double qy = fabs(ry - h * 0.5) - (h * 0.5 - r);
			double ax = qx > 0.0 ? qx : 0.0;
			double ay = qy > 0.0 ? qy : 0.0;
			double m = qx > qy ? qx : qy;
			double d = sqrt(ax * ax + ay * ay) + (m < 0.0 ? m : 0.0) - r;
			if (d > 0.0) {
				return false;
			}
		}
	}

	at_data->rx = rx;
	at_data->ry = ry;
	at_data->node = node;
	return true;
}

struct wyo_scene_node *wyo_scene_node_at(struct wyo_scene_node *node,
		double lx, double ly, double *nx, double *ny) {
	struct wlr_box box = {
		.x = floor(lx),
		.y = floor(ly),
		.width = 1,
		.height = 1
	};

	struct node_at_data data = {
		.lx = lx,
		.ly = ly
	};

	if (scene_nodes_in_box(node, &box, scene_node_at_iterator, &data)) {
		if (nx) {
			*nx = data.rx;
		}
		if (ny) {
			*ny = data.ry;
		}
		return data.node;
	}

	return NULL;
}

struct render_list_entry {
	struct wyo_scene_node *node;
	bool highlight_transparent_region;
	int x, y;
};

static void scene_entry_render(struct render_list_entry *entry, const struct render_data *data) {
	struct wyo_scene_node *node = entry->node;

	pixman_region32_t render_region;
	pixman_region32_init(&render_region);
	pixman_region32_copy(&render_region, &node->visible);
	pixman_region32_translate(&render_region, -data->logical.x, -data->logical.y);
	logical_to_buffer_coords(&render_region, data, true);
	pixman_region32_intersect(&render_region, &render_region, &data->damage);
	if (pixman_region32_empty(&render_region)) {
		pixman_region32_fini(&render_region);
		return;
	}

	int x = entry->x - data->logical.x;
	int y = entry->y - data->logical.y;

	struct wlr_box dst_box = {
		.x = x,
		.y = y,
	};
	scene_node_get_size(node, &dst_box.width, &dst_box.height);
	transform_output_box(&dst_box, data);

	pixman_region32_t opaque;
	pixman_region32_init(&opaque);
	scene_node_opaque_region(node, x, y, &opaque);
	logical_to_buffer_coords(&opaque, data, false);
	pixman_region32_subtract(&opaque, &render_region, &opaque);

	switch (node->type) {
	case WYO_SCENE_NODE_TREE:
		assert(false);
		break;
	case WYO_SCENE_NODE_RECT:;
		struct wyo_scene_rect *scene_rect = wyo_scene_rect_from_node(node);

		wyo_render_pass_add_rect(data->render_pass, &(struct wlr_render_rect_options){
			.box = dst_box,
			.color = {
				.r = scene_rect->color[0],
				.g = scene_rect->color[1],
				.b = scene_rect->color[2],
				.a = scene_rect->color[3],
			},
			.clip = &render_region,
			.corner_radius = scene_rect->corner_radius,
			.inner_inset = scene_rect->inner_inset,
			.inner_radius = scene_rect->inner_radius,
		});
		break;
	case WYO_SCENE_NODE_BUFFER:;
		struct wyo_scene_buffer *scene_buffer = wyo_scene_buffer_from_node(node);

		if (scene_buffer->is_single_pixel_buffer) {
			// Render the buffer as a rect, this is likely to be more efficient
			wyo_render_pass_add_rect(data->render_pass, &(struct wlr_render_rect_options){
				.box = dst_box,
				.color = {
					.r = (float)scene_buffer->single_pixel_buffer_color[0] / (float)UINT32_MAX,
					.g = (float)scene_buffer->single_pixel_buffer_color[1] / (float)UINT32_MAX,
					.b = (float)scene_buffer->single_pixel_buffer_color[2] / (float)UINT32_MAX,
					.a = (float)scene_buffer->single_pixel_buffer_color[3] /
						(float)UINT32_MAX * scene_buffer->opacity,
				},
				.clip = &render_region,
			});
			break;
		}

		struct wlr_texture *texture = scene_buffer_get_texture(scene_buffer,
			data->output->output->renderer);
		if (texture == NULL) {
			scene_output_damage(data->output, &render_region);
			break;
		}

		enum wl_output_transform transform =
			wyo_output_transform_invert(scene_buffer->transform);
		transform = wyo_output_transform_compose(transform, data->transform);

		struct wlr_color_primaries primaries;
		wyo_color_primaries_from_named(&primaries, scene_buffer->primaries);

		enum wlr_color_transfer_function ct_tf = scene_buffer->transfer_function;
		enum wlr_color_range ct_range = scene_buffer->color_range;
		enum wlr_color_encoding ct_encoding = scene_buffer->color_encoding;
#ifdef WYO_WS_DEBUG
		/* Test hook (debug builds only): force a color transform for all
		 * scene buffers, e.g. WYO_FORCE_CT=pq,bt2020,limited - used to
		 * verify the GLES2 input color transform via screencopy readback
		 * before wp_color_management_v1 is advertised. */
		{
			const char *force = getenv("WYO_FORCE_CT");
			if (force != NULL) {
				if (strstr(force, "pq") != NULL) ct_tf = WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ;
				else if (strstr(force, "linear") != NULL) ct_tf = WLR_COLOR_TRANSFER_FUNCTION_EXT_LINEAR;
				else if (strstr(force, "bt1886") != NULL) ct_tf = WLR_COLOR_TRANSFER_FUNCTION_BT1886;
				else if (strstr(force, "srgb") != NULL) ct_tf = WLR_COLOR_TRANSFER_FUNCTION_SRGB;
				else if (strstr(force, "gamma22") != NULL) ct_tf = WLR_COLOR_TRANSFER_FUNCTION_GAMMA22;
				if (strstr(force, "bt2020") != NULL) {
					wyo_color_primaries_from_named(&primaries, WLR_COLOR_NAMED_PRIMARIES_BT2020);
				} else if (strstr(force, "srgb") != NULL &&
						strstr(force, "pq") == NULL && strstr(force, "linear") == NULL) {
					wyo_color_primaries_from_named(&primaries, WLR_COLOR_NAMED_PRIMARIES_SRGB);
				}
				if (strstr(force, "enc709") != NULL) ct_encoding = WLR_COLOR_ENCODING_BT709;
				else if (strstr(force, "enc601") != NULL) ct_encoding = WLR_COLOR_ENCODING_BT601;
				else if (strstr(force, "enc2020cl") != NULL) ct_encoding = WLR_COLOR_ENCODING_BT2020_CL;
				else if (strstr(force, "enc2020") != NULL) ct_encoding = WLR_COLOR_ENCODING_BT2020;
				else if (strstr(force, "encfcc") != NULL) ct_encoding = WLR_COLOR_ENCODING_FCC;
				else if (strstr(force, "enc240") != NULL) ct_encoding = WLR_COLOR_ENCODING_SMPTE240;
				else if (strstr(force, "encictcp") != NULL) ct_encoding = WLR_COLOR_ENCODING_ICTCP;
				if (strstr(force, "limited") != NULL) ct_range = WLR_COLOR_RANGE_LIMITED;
				else if (strstr(force, "full") != NULL) ct_range = WLR_COLOR_RANGE_FULL;
			}
		}
#endif

		wyo_render_pass_add_texture(data->render_pass, &(struct wlr_render_texture_options) {
			.texture = texture,
			.src_box = scene_buffer->src_box,
			.dst_box = dst_box,
			.transform = transform,
			.clip = &render_region,
			.alpha = &scene_buffer->opacity,
			.filter_mode = scene_buffer->filter_mode,
			.transfer_function = ct_tf,
			.primaries = &primaries,
			.color_encoding = ct_encoding,
			.color_range = ct_range,
			.corner_radius = scene_buffer->corner_radius,
			.blend_mode = !data->output->scene->calculate_visibility ||
					!pixman_region32_empty(&opaque) ?
				WLR_RENDER_BLEND_MODE_PREMULTIPLIED : WLR_RENDER_BLEND_MODE_NONE,
			.wait_timeline = scene_buffer->wait_timeline,
			.wait_point = scene_buffer->wait_point,
		});

		struct wyo_scene_output_sample_event sample_event = {
			.output = data->output,
			.direct_scanout = false,
			.release_timeline = data->output->in_timeline,
			.release_point = data->output->in_point,
		};
		wl_signal_emit_mutable(&scene_buffer->events.output_sample, &sample_event);

		if (entry->highlight_transparent_region) {
			wyo_render_pass_add_rect(data->render_pass, &(struct wlr_render_rect_options){
				.box = dst_box,
				.color = { .r = 0, .g = 0.3, .b = 0, .a = 0.3 },
				.clip = &opaque,
			});
		}

		break;
	}

	pixman_region32_fini(&opaque);
	pixman_region32_fini(&render_region);
}

static void scene_handle_linux_dmabuf_v1_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_scene *scene =
		wl_container_of(listener, scene, linux_dmabuf_v1_destroy);
	wl_list_remove(&scene->linux_dmabuf_v1_destroy.link);
	wl_list_init(&scene->linux_dmabuf_v1_destroy.link);
	scene->linux_dmabuf_v1 = NULL;
}

void wyo_scene_set_linux_dmabuf_v1(struct wyo_scene *scene,
		struct wyo_linux_dmabuf_v1 *linux_dmabuf_v1) {
	assert(scene->linux_dmabuf_v1 == NULL);
	scene->linux_dmabuf_v1 = linux_dmabuf_v1;
	scene->linux_dmabuf_v1_destroy.notify = scene_handle_linux_dmabuf_v1_destroy;
	wl_signal_add(&linux_dmabuf_v1->events.destroy, &scene->linux_dmabuf_v1_destroy);
}
static void scene_output_handle_destroy(struct wlr_addon *addon) {
	struct wyo_scene_output *scene_output =
		wl_container_of(addon, scene_output, addon);
	wyo_scene_output_destroy(scene_output);
}

static const struct wlr_addon_interface output_addon_impl = {
	.name = "wyo_scene_output",
	.destroy = scene_output_handle_destroy,
};

static void scene_node_output_update(struct wyo_scene_node *node,
		struct wl_list *outputs, struct wyo_scene_output *ignore,
		struct wyo_scene_output *force) {
	if (node->type == WYO_SCENE_NODE_TREE) {
		struct wyo_scene_tree *scene_tree = wyo_scene_tree_from_node(node);
		struct wyo_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_node_output_update(child, outputs, ignore, force);
		}
		return;
	}

	update_node_update_outputs(node, outputs, ignore, force);
}

static void scene_output_update_geometry(struct wyo_scene_output *scene_output,
		bool force_update) {
	scene_output_damage_whole(scene_output);

	scene_node_output_update(&scene_output->scene->tree.node,
			&scene_output->scene->outputs, NULL, force_update ? scene_output : NULL);
}

static void scene_output_handle_commit(struct wl_listener *listener, void *data) {
	struct wyo_scene_output *scene_output = wl_container_of(listener,
		scene_output, output_commit);
	struct wyo_output_event_commit *event = data;
	const struct wyo_output_state *state = event->state;

	// if the output has been committed with a certain damage, we know that region
	// will be acknowledged by the backend so we don't need to keep track of it
	// anymore
	if (state->committed & WYO_OUTPUT_STATE_BUFFER) {
		if (state->committed & WYO_OUTPUT_STATE_DAMAGE) {
			pixman_region32_subtract(&scene_output->pending_commit_damage,
				&scene_output->pending_commit_damage, &state->damage);
		} else {
			pixman_region32_fini(&scene_output->pending_commit_damage);
			pixman_region32_init(&scene_output->pending_commit_damage);
		}
	}

	bool force_update = state->committed & (
		WYO_OUTPUT_STATE_TRANSFORM |
		WYO_OUTPUT_STATE_SCALE |
		WYO_OUTPUT_STATE_SUBPIXEL);

	if (force_update || state->committed & (WYO_OUTPUT_STATE_MODE |
			WYO_OUTPUT_STATE_ENABLED)) {
		scene_output_update_geometry(scene_output, force_update);
	}

	if (scene_output->scene->debug_damage_option == WYO_SCENE_DEBUG_DAMAGE_HIGHLIGHT &&
			!wl_list_empty(&scene_output->damage_highlight_regions)) {
		wyo_output_schedule_frame(scene_output->output);
	}
}

static void scene_output_handle_damage(struct wl_listener *listener, void *data) {
	struct wyo_scene_output *scene_output = wl_container_of(listener,
		scene_output, output_damage);
	struct wyo_output *output = scene_output->output;
	struct wyo_output_event_damage *event = data;

	int width, height;
	wyo_output_transformed_resolution(output, &width, &height);

	pixman_region32_t damage;
	pixman_region32_init(&damage);
	pixman_region32_copy(&damage, event->damage);
	wyo_region_transform(&damage, &damage,
		wyo_output_transform_invert(output->transform), width, height);
	scene_output_damage(scene_output, &damage);
	pixman_region32_fini(&damage);
}

static void scene_output_handle_needs_frame(struct wl_listener *listener, void *data) {
	struct wyo_scene_output *scene_output = wl_container_of(listener,
		scene_output, output_needs_frame);
	wyo_output_schedule_frame(scene_output->output);
}

struct wyo_scene_output *wyo_scene_output_create(struct wyo_scene *scene,
		struct wyo_output *output) {
	struct wyo_scene_output *scene_output = calloc(1, sizeof(*scene_output));
	if (scene_output == NULL) {
		return NULL;
	}

	scene_output->output = output;
	scene_output->scene = scene;
	wyo_addon_init(&scene_output->addon, &output->addons, scene, &output_addon_impl);

	wyo_damage_ring_init(&scene_output->damage_ring);
	pixman_region32_init(&scene_output->pending_commit_damage);
	wl_list_init(&scene_output->damage_highlight_regions);

	int prev_output_index = -1;
	struct wl_list *prev_output_link = &scene->outputs;

	struct wyo_scene_output *current_output;
	wl_list_for_each(current_output, &scene->outputs, link) {
		if (prev_output_index + 1 != current_output->index) {
			break;
		}

		prev_output_index = current_output->index;
		prev_output_link = &current_output->link;
	}

	int drm_fd = wyo_backend_get_drm_fd(output->backend);
	if (drm_fd >= 0 && output->backend->features.timeline &&
			output->renderer != NULL && output->renderer->features.timeline) {
		scene_output->in_timeline = wyo_drm_syncobj_timeline_create(drm_fd);
		scene_output->out_timeline = wyo_drm_syncobj_timeline_create(drm_fd);
		if (scene_output->in_timeline == NULL || scene_output->out_timeline == NULL) {
			wyo_drm_syncobj_timeline_unref(scene_output->in_timeline);
			wyo_drm_syncobj_timeline_unref(scene_output->out_timeline);
			return NULL;
		}
	}

	scene_output->index = prev_output_index + 1;
	assert(scene_output->index < 64);
	wl_list_insert(prev_output_link, &scene_output->link);

	wl_signal_init(&scene_output->events.destroy);

	scene_output->output_commit.notify = scene_output_handle_commit;
	wl_signal_add(&output->events.commit, &scene_output->output_commit);

	scene_output->output_damage.notify = scene_output_handle_damage;
	wl_signal_add(&output->events.damage, &scene_output->output_damage);

	scene_output->output_needs_frame.notify = scene_output_handle_needs_frame;
	wl_signal_add(&output->events.needs_frame, &scene_output->output_needs_frame);

	scene_output_update_geometry(scene_output, false);

	return scene_output;
}

static void highlight_region_destroy(struct highlight_region *damage) {
	wl_list_remove(&damage->link);
	pixman_region32_fini(&damage->region);
	free(damage);
}

void wyo_scene_output_destroy(struct wyo_scene_output *scene_output) {
	if (scene_output == NULL) {
		return;
	}

	wl_signal_emit_mutable(&scene_output->events.destroy, NULL);

	scene_node_output_update(&scene_output->scene->tree.node,
		&scene_output->scene->outputs, scene_output, NULL);

	assert(wl_list_empty(&scene_output->events.destroy.listener_list));

	struct highlight_region *damage, *tmp_damage;
	wl_list_for_each_safe(damage, tmp_damage, &scene_output->damage_highlight_regions, link) {
		highlight_region_destroy(damage);
	}

	wyo_addon_finish(&scene_output->addon);
	wyo_damage_ring_finish(&scene_output->damage_ring);
	pixman_region32_fini(&scene_output->pending_commit_damage);
	wl_list_remove(&scene_output->link);
	wl_list_remove(&scene_output->output_commit.link);
	wl_list_remove(&scene_output->output_damage.link);
	wl_list_remove(&scene_output->output_needs_frame.link);
	if (scene_output->in_timeline != NULL) {
		wyo_drm_syncobj_timeline_signal(scene_output->in_timeline, UINT64_MAX);
		wyo_drm_syncobj_timeline_unref(scene_output->in_timeline);
	}
	if (scene_output->out_timeline != NULL) {
		wyo_drm_syncobj_timeline_signal(scene_output->out_timeline, UINT64_MAX);
		wyo_drm_syncobj_timeline_unref(scene_output->out_timeline);
	}
	wl_array_release(&scene_output->render_list);
	free(scene_output);
}

struct wyo_scene_output *wyo_scene_get_scene_output(struct wyo_scene *scene,
		struct wyo_output *output) {
	struct wlr_addon *addon =
		wyo_addon_find(&output->addons, scene, &output_addon_impl);
	if (addon == NULL) {
		return NULL;
	}
	struct wyo_scene_output *scene_output =
		wl_container_of(addon, scene_output, addon);
	return scene_output;
}

void wyo_scene_output_set_position(struct wyo_scene_output *scene_output,
		int lx, int ly) {
	if (scene_output->x == lx && scene_output->y == ly) {
		return;
	}

	scene_output->x = lx;
	scene_output->y = ly;

	scene_output_update_geometry(scene_output, false);
}

static bool scene_node_invisible(struct wyo_scene_node *node) {
	if (node->type == WYO_SCENE_NODE_TREE) {
		return true;
	} else if (node->type == WYO_SCENE_NODE_RECT) {
		struct wyo_scene_rect *rect = wyo_scene_rect_from_node(node);

		return rect->color[3] == 0.f;
	} else if (node->type == WYO_SCENE_NODE_BUFFER) {
		struct wyo_scene_buffer *buffer = wyo_scene_buffer_from_node(node);

		return buffer->buffer == NULL && buffer->texture == NULL;
	}

	return false;
}

struct render_list_constructor_data {
	struct wlr_box box;
	struct wl_array *render_list;
	bool calculate_visibility;
	bool highlight_transparent_region;
	bool fractional_scale;
};

static bool scene_buffer_is_black_opaque(struct wyo_scene_buffer *scene_buffer) {
	return scene_buffer->is_single_pixel_buffer &&
		scene_buffer->single_pixel_buffer_color[0] == 0 &&
		scene_buffer->single_pixel_buffer_color[1] == 0 &&
		scene_buffer->single_pixel_buffer_color[2] == 0 &&
		scene_buffer->single_pixel_buffer_color[3] == UINT32_MAX &&
		scene_buffer->opacity == 1.0;
}

static bool construct_render_list_iterator(struct wyo_scene_node *node,
		int lx, int ly, void *_data) {
	struct render_list_constructor_data *data = _data;

	if (scene_node_invisible(node)) {
		return false;
	}

	// While rendering, the background should always be black. If we see a
	// black rect, we can ignore rendering everything under the rect, and
	// unless fractional scale is used even the rect itself (to avoid running
	// into issues regarding damage region expansion).
	if (node->type == WYO_SCENE_NODE_RECT && data->calculate_visibility &&
			(!data->fractional_scale || data->render_list->size == 0)) {
		struct wyo_scene_rect *rect = wyo_scene_rect_from_node(node);
		float *black = (float[4]){ 0.f, 0.f, 0.f, 1.f };

		if (memcmp(rect->color, black, sizeof(float) * 4) == 0) {
			return false;
		}
	}

	// Apply the same special-case to black opaque single-pixel buffers
	if (node->type == WYO_SCENE_NODE_BUFFER && data->calculate_visibility &&
			(!data->fractional_scale || data->render_list->size == 0)) {
		struct wyo_scene_buffer *scene_buffer = wyo_scene_buffer_from_node(node);

		if (scene_buffer_is_black_opaque(scene_buffer)) {
			return false;
		}
	}

	pixman_region32_t intersection;
	pixman_region32_init(&intersection);
	pixman_region32_intersect_rect(&intersection, &node->visible,
			data->box.x, data->box.y,
			data->box.width, data->box.height);
	if (pixman_region32_empty(&intersection)) {
		pixman_region32_fini(&intersection);
		return false;
	}

	pixman_region32_fini(&intersection);

	struct render_list_entry *entry = wl_array_add(data->render_list, sizeof(*entry));
	if (!entry) {
		return false;
	}

	*entry = (struct render_list_entry){
		.node = node,
		.x = lx,
		.y = ly,
		.highlight_transparent_region = data->highlight_transparent_region,
	};

	return false;
}

static void scene_buffer_send_dmabuf_feedback(const struct wyo_scene *scene,
		struct wyo_scene_buffer *scene_buffer,
		const struct wyo_linux_dmabuf_feedback_v1_init_options *options) {
	if (!scene->linux_dmabuf_v1) {
		return;
	}

	struct wyo_scene_surface *surface = wyo_scene_surface_try_from_buffer(scene_buffer);
	if (!surface) {
		return;
	}

	// compare to the previous options so that we don't send
	// duplicate feedback events.
	if (memcmp(options, &scene_buffer->prev_feedback_options, sizeof(*options)) == 0) {
		return;
	}

	scene_buffer->prev_feedback_options = *options;

	struct wyo_linux_dmabuf_feedback_v1 feedback = {0};
	if (!wyo_linux_dmabuf_feedback_v1_init_with_options(&feedback, options)) {
		return;
	}

	enum wl_output_transform preferred_buffer_transform = WL_OUTPUT_TRANSFORM_NORMAL;
	if (options->scanout_primary_output != NULL) {
		preferred_buffer_transform = options->scanout_primary_output->transform;
	}

	// TODO: also send wl_surface.preferred_buffer_transform when running with
	// pure software rendering
	wyo_surface_set_preferred_buffer_transform(surface->surface, preferred_buffer_transform);
	wyo_linux_dmabuf_v1_set_surface_feedback(scene->linux_dmabuf_v1,
		surface->surface, &feedback);

	wyo_linux_dmabuf_feedback_v1_finish(&feedback);
}

static bool color_management_is_scanout_allowed(const struct wyo_output_image_description *img_desc,
		const struct wyo_scene_buffer *buffer) {
	// Disallow scanout if the output has colorimetry information but buffer
	// doesn't; allow it only if the output also lacks it.
	if (buffer->transfer_function == 0 && buffer->primaries == 0) {
		return img_desc == NULL;
	}

	// If the output has colorimetry information, the buffer must match it for
	// direct scanout to be allowed.
	if (img_desc != NULL) {
		return img_desc->transfer_function == buffer->transfer_function &&
				img_desc->primaries == buffer->primaries;
	}
	// If the output doesn't have colorimetry image description set, we can only
	// scan out buffers with default colorimetry (gamma2.2 transfer and sRGB
	// primaries) used in wlroots.
	return buffer->transfer_function == WLR_COLOR_TRANSFER_FUNCTION_GAMMA22 &&
			buffer->primaries == WLR_COLOR_NAMED_PRIMARIES_SRGB;
}

enum scene_direct_scanout_result {
	// This scene node is not a candidate for scanout
	SCANOUT_INELIGIBLE,

	// This scene node is a candidate for scanout, but is currently
	// incompatible due to e.g. buffer mismatch, and if possible we'd like to
	// resolve this incompatibility.
	SCANOUT_CANDIDATE,

	// Scanout is successful.
	SCANOUT_SUCCESS,
};

static enum scene_direct_scanout_result scene_entry_try_direct_scanout(
		struct render_list_entry *entry, struct wyo_output_state *state,
		const struct render_data *data) {
	struct wyo_scene_output *scene_output = data->output;
	struct wyo_scene_node *node = entry->node;

	if (!scene_output->scene->direct_scanout) {
		return SCANOUT_INELIGIBLE;
	}

	if (node->type != WYO_SCENE_NODE_BUFFER) {
		return SCANOUT_INELIGIBLE;
	}

	if (state->committed & (WYO_OUTPUT_STATE_MODE |
			WYO_OUTPUT_STATE_ENABLED |
			WYO_OUTPUT_STATE_RENDER_FORMAT)) {
		// Legacy DRM will explode if we try to modeset with a direct scanout buffer
		return SCANOUT_INELIGIBLE;
	}

	if (!wyo_output_is_direct_scanout_allowed(scene_output->output)) {
		return SCANOUT_INELIGIBLE;
	}

	struct wyo_scene_buffer *buffer = wyo_scene_buffer_from_node(node);
	if (buffer->buffer == NULL) {
		return SCANOUT_INELIGIBLE;
	}

	// The native size of the buffer after any transform is applied
	int default_width = buffer->buffer->width;
	int default_height = buffer->buffer->height;
	wyo_output_transform_coords(buffer->transform, &default_width, &default_height);
	struct wlr_fbox default_box = {
		.width = default_width,
		.height = default_height,
	};

	if (buffer->transform != data->transform) {
		return SCANOUT_INELIGIBLE;
	}

	if (!color_management_is_scanout_allowed(NULL, buffer)) {
		return SCANOUT_INELIGIBLE;
	}

	// Rounded corners are applied in the render pass; direct scanout
	// would show square corners.
	if (buffer->corner_radius > 0.0f) {
		return SCANOUT_INELIGIBLE;
	}

	bool is_color_repr_none = buffer->color_encoding == WLR_COLOR_ENCODING_NONE &&
			buffer->color_range == WLR_COLOR_RANGE_NONE;
	bool is_color_repr_identity_full = buffer->color_encoding == WLR_COLOR_ENCODING_IDENTITY &&
			buffer->color_range == WLR_COLOR_RANGE_FULL;

	if (!(is_color_repr_none || is_color_repr_identity_full)) {
		return SCANOUT_INELIGIBLE;
	}

	// We want to ensure optimal buffer selection, but as direct-scanout can be enabled and disabled
	// on a frame-by-frame basis, we wait for a few frames to send the new format recommendations.
	// Maybe we should only send feedback in this case if tests fail.
	if (scene_output->dmabuf_feedback_debounce >= DMABUF_FEEDBACK_DEBOUNCE_FRAMES
			&& buffer->primary_output == scene_output) {
		struct wyo_linux_dmabuf_feedback_v1_init_options options = {
			.main_renderer = scene_output->output->renderer,
			.scanout_primary_output = scene_output->output,
		};

		scene_buffer_send_dmabuf_feedback(scene_output->scene, buffer, &options);
	}

	struct wyo_output_state pending;
	wyo_output_state_init(&pending);
	if (!wyo_output_state_copy(&pending, state)) {
		return SCANOUT_CANDIDATE;
	}

	if (!wyo_fbox_empty(&buffer->src_box) &&
			!wyo_fbox_equal(&buffer->src_box, &default_box)) {
		pending.buffer_src_box = buffer->src_box;
	}

	// Translate the position from scene coordinates to output coordinates
	pending.buffer_dst_box.x = entry->x - scene_output->x;
	pending.buffer_dst_box.y = entry->y - scene_output->y;

	scene_node_get_size(node, &pending.buffer_dst_box.width, &pending.buffer_dst_box.height);
	transform_output_box(&pending.buffer_dst_box, data);

	struct wlr_buffer *wlr_buffer = buffer->buffer;
	struct wlr_client_buffer *client_buffer = wyo_client_buffer_get(wlr_buffer);
	if (client_buffer != NULL && client_buffer->source != NULL && client_buffer->source->n_locks > 0) {
		wlr_buffer = client_buffer->source;
	}

	wyo_output_state_set_buffer(&pending, wlr_buffer);
	if (buffer->wait_timeline != NULL) {
		wyo_output_state_set_wait_timeline(&pending, buffer->wait_timeline, buffer->wait_point);
	}

	if (scene_output->out_timeline) {
		scene_output->out_point++;
		wyo_output_state_set_signal_timeline(&pending, scene_output->out_timeline, scene_output->out_point);
	}

	// Skip the atomic TEST ioctl when this exact buffer/dst/output
	// combination already failed: the kernel will reject it again
	// (e.g. amdgpu EINVAL for this buffer on this output). This runs
	// once per frame otherwise.
	if (scene_output->scanout_failed_buffer == wlr_buffer &&
			scene_output->scanout_failed_dst_x == pending.buffer_dst_box.x &&
			scene_output->scanout_failed_dst_y == pending.buffer_dst_box.y &&
			scene_output->scanout_failed_dst_w == pending.buffer_dst_box.width &&
			scene_output->scanout_failed_dst_h == pending.buffer_dst_box.height &&
			scene_output->scanout_failed_out_w == scene_output->output->width &&
			scene_output->scanout_failed_out_h == scene_output->output->height) {
		wyo_output_state_finish(&pending);
		return SCANOUT_CANDIDATE;
	}

	if (!wyo_output_test_state(scene_output->output, &pending)) {
		scene_output->scanout_failed_buffer = wlr_buffer;
		scene_output->scanout_failed_dst_x = pending.buffer_dst_box.x;
		scene_output->scanout_failed_dst_y = pending.buffer_dst_box.y;
		scene_output->scanout_failed_dst_w = pending.buffer_dst_box.width;
		scene_output->scanout_failed_dst_h = pending.buffer_dst_box.height;
		scene_output->scanout_failed_out_w = scene_output->output->width;
		scene_output->scanout_failed_out_h = scene_output->output->height;
		wyo_output_state_finish(&pending);
		return SCANOUT_CANDIDATE;
	}

	scene_output->scanout_failed_buffer = NULL;

	wyo_output_state_copy(state, &pending);
	wyo_output_state_finish(&pending);

	struct wyo_scene_output_sample_event sample_event = {
		.output = scene_output,
		.direct_scanout = true,
		.release_timeline = data->output->out_timeline,
		.release_point = data->output->out_point,
	};
	wl_signal_emit_mutable(&buffer->events.output_sample, &sample_event);
	return SCANOUT_SUCCESS;
}

bool wyo_scene_output_needs_frame(struct wyo_scene_output *scene_output) {
	return scene_output->output->needs_frame ||
		!pixman_region32_empty(&scene_output->pending_commit_damage);
}

bool wyo_scene_output_commit(struct wyo_scene_output *scene_output,
		const struct wyo_scene_output_state_options *options) {
	// The frame setup below memsets stack structs with rep stos; make
	// sure DF is clear (ABI requires it, but a driver/library leaving
	// DF=1 would turn those memsets into downwards writes, leaving
	// stale stack garbage in the output state). Log once if seen.
	{
		unsigned long flags;
		asm volatile("pushf; pop %0" : "=r"(flags));
		if (flags & 0x400) { // DF
			static bool warned;
			if (!warned) {
				warned = true;
				fprintf(stderr, "wyoWM: DF set at scene commit, clearing (driver ABI violation)\n");
			}
			asm volatile("cld" ::: "memory");
		}
	}
	if (!wyo_scene_output_needs_frame(scene_output)) {
		return true;
	}

	bool ok = false;
	struct wyo_output_state state;
	wyo_output_state_init(&state);
	if (!wyo_scene_output_build_state(scene_output, &state, options)) {
		goto out;
	}

	ok = wyo_output_commit_state(scene_output->output, &state);
	if (!ok) {
		goto out;
	}

out:
	wyo_output_state_finish(&state);
	return ok;
}

bool wyo_scene_output_build_state(struct wyo_scene_output *scene_output,
		struct wyo_output_state *state, const struct wyo_scene_output_state_options *options) {
	struct wyo_scene_output_state_options default_options = {0};
	if (!options) {
		options = &default_options;
	}
	struct wyo_scene_timer *timer = options->timer;
	struct timespec start_time;
	if (timer) {
		clock_gettime(CLOCK_MONOTONIC, &start_time);
		wyo_scene_timer_finish(timer);
		*timer = (struct wyo_scene_timer){0};
	}

	if ((state->committed & WYO_OUTPUT_STATE_ENABLED) && !state->enabled) {
		// if the state is being disabled, do nothing.
		return true;
	}

	struct wyo_output *output = scene_output->output;
	enum wyo_scene_debug_damage_option debug_damage =
		scene_output->scene->debug_damage_option;

	struct render_data render_data = {
		.transform = output->transform,
		.scale = output->scale,
		.logical = { .x = scene_output->x, .y = scene_output->y },
		.output = scene_output,
	};

	int resolution_width, resolution_height;
	wyo_output_pending_resolution(output, state,
		&resolution_width, &resolution_height);

	if (state->committed & WYO_OUTPUT_STATE_TRANSFORM) {
		if (render_data.transform != state->transform) {
			scene_output_damage_whole(scene_output);
		}

		render_data.transform = state->transform;
	}

	if (state->committed & WYO_OUTPUT_STATE_SCALE) {
		if (render_data.scale != state->scale) {
			scene_output_damage_whole(scene_output);
		}

		render_data.scale = state->scale;
	}

	render_data.trans_width = resolution_width;
	render_data.trans_height = resolution_height;
	wyo_output_transform_coords(render_data.transform,
		&render_data.trans_width, &render_data.trans_height);

	render_data.logical.width = render_data.trans_width / render_data.scale;
	render_data.logical.height = render_data.trans_height / render_data.scale;

	struct render_list_constructor_data list_con = {
		.box = render_data.logical,
		.render_list = &scene_output->render_list,
		.calculate_visibility = scene_output->scene->calculate_visibility,
		.highlight_transparent_region = scene_output->scene->highlight_transparent_region,
		.fractional_scale = floor(render_data.scale) != render_data.scale,
	};

	list_con.render_list->size = 0;
	scene_nodes_in_box(&scene_output->scene->tree.node, &list_con.box,
		construct_render_list_iterator, &list_con);
	wyo_array_realloc(list_con.render_list, list_con.render_list->size);

	struct render_list_entry *list_data = list_con.render_list->data;
	int list_len = list_con.render_list->size / sizeof(*list_data);

	if (debug_damage == WYO_SCENE_DEBUG_DAMAGE_RERENDER) {
		scene_output_damage_whole(scene_output);
	}

	struct timespec now;
	if (debug_damage == WYO_SCENE_DEBUG_DAMAGE_HIGHLIGHT) {
		struct wl_list *regions = &scene_output->damage_highlight_regions;
		clock_gettime(CLOCK_MONOTONIC, &now);

		// add the current frame's damage if there is damage
		if (!pixman_region32_empty(&scene_output->damage_ring.current)) {
			struct highlight_region *current_damage = calloc(1, sizeof(*current_damage));
			if (current_damage) {
				pixman_region32_init(&current_damage->region);
				pixman_region32_copy(&current_damage->region,
					&scene_output->damage_ring.current);
				current_damage->when = now;
				wl_list_insert(regions, &current_damage->link);
			}
		}

		pixman_region32_t acc_damage;
		pixman_region32_init(&acc_damage);
		struct highlight_region *damage, *tmp_damage;
		wl_list_for_each_safe(damage, tmp_damage, regions, link) {
			// remove overlapping damage regions
			pixman_region32_subtract(&damage->region, &damage->region, &acc_damage);
			pixman_region32_union(&acc_damage, &acc_damage, &damage->region);

			// if this damage is too old or has nothing in it, get rid of it
			struct timespec time_diff;
			wyo_timespec_sub(&time_diff, &now, &damage->when);
			if (wyo_timespec_to_msec(&time_diff) >= HIGHLIGHT_DAMAGE_FADEOUT_TIME ||
					pixman_region32_empty(&damage->region)) {
				highlight_region_destroy(damage);
			}
		}

		scene_output_damage(scene_output, &acc_damage);
		pixman_region32_fini(&acc_damage);
	}

	wyo_output_state_set_damage(state, &scene_output->pending_commit_damage);

	// We only want to try direct scanout if:
	// - There is only one entry in the render list
	// - There are no color transforms that need to be applied
	// - Damage highlight debugging is not enabled
	enum scene_direct_scanout_result scanout_result = SCANOUT_INELIGIBLE;
	if (list_len == 1
			&& debug_damage != WYO_SCENE_DEBUG_DAMAGE_HIGHLIGHT) {
		scanout_result = scene_entry_try_direct_scanout(&list_data[0], state, &render_data);
	}

	if (scanout_result == SCANOUT_INELIGIBLE) {
		if (scene_output->dmabuf_feedback_debounce > 0) {
			// We cannot scan out, so count down towards sending composition dmabuf feedback
			scene_output->dmabuf_feedback_debounce--;
		}
	} else if (scene_output->dmabuf_feedback_debounce < DMABUF_FEEDBACK_DEBOUNCE_FRAMES) {
		// We either want to scan out or successfully scanned out, so count up towards sending
		// scanout dmabuf feedback
		scene_output->dmabuf_feedback_debounce++;
	}

	bool scanout = scanout_result == SCANOUT_SUCCESS;
	if (scene_output->prev_scanout != scanout) {
		scene_output->prev_scanout = scanout;
		fprintf(stderr, "Direct scan-out %s",
			scanout ? "enabled" : "disabled");
	}

	if (scanout) {
		if (timer) {
			struct timespec end_time, duration;
			clock_gettime(CLOCK_MONOTONIC, &end_time);
			wyo_timespec_sub(&duration, &end_time, &start_time);
			timer->pre_render_duration = wyo_timespec_to_nsec(&duration);
		}
		return true;
	}

	struct wlr_swapchain *swapchain = options->swapchain;
	if (!swapchain) {
		if (!wyo_output_configure_primary_swapchain(output, state, &scene_output->swapchain)) {
			return false;
		}

		swapchain = scene_output->swapchain;
	}

	struct wlr_buffer *buffer = wyo_swapchain_acquire(swapchain);
	if (buffer == NULL) {
		return false;
	}

	assert(buffer->width == resolution_width && buffer->height == resolution_height);

	if (timer) {
		timer->render_timer = wlr_render_timer_create(output->renderer);

		struct timespec end_time, duration;
		clock_gettime(CLOCK_MONOTONIC, &end_time);
		wyo_timespec_sub(&duration, &end_time, &start_time);
		timer->pre_render_duration = wyo_timespec_to_nsec(&duration);
	}

	scene_output->in_point++;
	struct wlr_render_pass *render_pass = wyo_renderer_begin_buffer_pass(output->renderer, buffer,
			&(struct wlr_buffer_pass_options){
		.timer = timer ? timer->render_timer : NULL,
		.signal_timeline = scene_output->in_timeline,
		.signal_point = scene_output->in_point,
	});
	if (render_pass == NULL) {
		wyo_buffer_unlock(buffer);
		return false;
	}

	render_data.render_pass = render_pass;

	pixman_region32_init(&render_data.damage);
	wyo_damage_ring_rotate_buffer(&scene_output->damage_ring, buffer,
		&render_data.damage);

	pixman_region32_t background;
	pixman_region32_init(&background);
	pixman_region32_copy(&background, &render_data.damage);

	// Cull areas of the background that are occluded by opaque regions of
	// scene nodes above. Those scene nodes will just render atop having us
	// never see the background.
	if (scene_output->scene->calculate_visibility) {
		for (int i = list_len - 1; i >= 0; i--) {
			struct render_list_entry *entry = &list_data[i];

			// We must only cull opaque regions that are visible by the node.
			// The node's visibility will have the knowledge of a black rect
			// that may have been omitted from the render list via the black
			// rect optimization. In order to ensure we don't cull background
			// rendering in that black rect region, consider the node's visibility.
			pixman_region32_t opaque;
			pixman_region32_init(&opaque);
			scene_node_opaque_region(entry->node, entry->x, entry->y, &opaque);
			pixman_region32_intersect(&opaque, &opaque, &entry->node->visible);

			pixman_region32_translate(&opaque, -scene_output->x, -scene_output->y);
			logical_to_buffer_coords(&opaque, &render_data, false);
			pixman_region32_subtract(&background, &background, &opaque);
			pixman_region32_fini(&opaque);
		}

		if (floor(render_data.scale) != render_data.scale) {
			wyo_region_expand(&background, &background, 1);

			// reintersect with the damage because we never want to render
			// outside of the damage region
			pixman_region32_intersect(&background, &background, &render_data.damage);
		}
	}

	wyo_render_pass_add_rect(render_pass, &(struct wlr_render_rect_options){
		.box = { .width = buffer->width, .height = buffer->height },
		.color = { .r = 0, .g = 0, .b = 0, .a = 1 },
		.clip = &background,
	});
	pixman_region32_fini(&background);

	for (int i = list_len - 1; i >= 0; i--) {
		struct render_list_entry *entry = &list_data[i];
		scene_entry_render(entry, &render_data);

		if (entry->node->type == WYO_SCENE_NODE_BUFFER) {
			struct wyo_scene_buffer *buffer = wyo_scene_buffer_from_node(entry->node);

			// Direct scanout counts up to DMABUF_FEEDBACK_DEBOUNCE_FRAMES before sending new dmabuf
			// feedback, and on composition we wait until it hits zero again. If we knew that an
			// entry could never be a scanout candidate, we could send feedback to it
			// unconditionally without debounce, but for now it is all or nothing
			if (scene_output->dmabuf_feedback_debounce == 0 && buffer->primary_output == scene_output) {
				struct wyo_linux_dmabuf_feedback_v1_init_options options = {
					.main_renderer = output->renderer,
					.scanout_primary_output = NULL,
				};

				scene_buffer_send_dmabuf_feedback(scene_output->scene, buffer, &options);
			}
		}
	}

	if (debug_damage == WYO_SCENE_DEBUG_DAMAGE_HIGHLIGHT) {
		struct highlight_region *damage;
		wl_list_for_each(damage, &scene_output->damage_highlight_regions, link) {
			struct timespec time_diff;
			wyo_timespec_sub(&time_diff, &now, &damage->when);
			int64_t time_diff_ms = wyo_timespec_to_msec(&time_diff);
			float alpha = 1.0 - (double)time_diff_ms / HIGHLIGHT_DAMAGE_FADEOUT_TIME;

			wyo_render_pass_add_rect(render_pass, &(struct wlr_render_rect_options){
				.box = { .width = buffer->width, .height = buffer->height },
				.color = { .r = alpha * 0.5, .g = 0, .b = 0, .a = alpha * 0.5 },
				.clip = &damage->region,
			});
		}
	}

	wyo_output_add_software_cursors_to_render_pass(output, render_pass, &render_data.damage);
	pixman_region32_fini(&render_data.damage);

	if (!wyo_render_pass_submit(render_pass)) {
		wyo_buffer_unlock(buffer);

		// if we failed to render the buffer, it will have undefined contents
		// Trash the damage ring
		wyo_damage_ring_add_whole(&scene_output->damage_ring);
		return false;
	}

	wyo_output_state_set_buffer(state, buffer);
	wyo_buffer_unlock(buffer);

	if (scene_output->in_timeline != NULL) {
		wyo_output_state_set_wait_timeline(state, scene_output->in_timeline,
			scene_output->in_point);
		scene_output->out_point++;
		wyo_output_state_set_signal_timeline(state, scene_output->out_timeline,
			scene_output->out_point);
	}

	return true;
}

int64_t wyo_scene_timer_get_duration_ns(struct wyo_scene_timer *timer) {
	int64_t pre_render = timer->pre_render_duration;
	if (!timer->render_timer) {
		return pre_render;
	}
	int64_t render = wlr_render_timer_get_duration_ns(timer->render_timer);
	return render != -1 ? pre_render + render : -1;
}

void wyo_scene_timer_finish(struct wyo_scene_timer *timer) {
	if (timer->render_timer) {
		wlr_render_timer_destroy(timer->render_timer);
	}
}

static void scene_node_send_frame_done(struct wyo_scene_node *node,
		struct wyo_scene_output *scene_output, struct timespec *now) {
	if (!node->enabled) {
		return;
	}

	if (node->type == WYO_SCENE_NODE_BUFFER) {
		struct wyo_scene_buffer *scene_buffer =
			wyo_scene_buffer_from_node(node);
		struct wyo_scene_frame_done_event event = {
			.output = scene_output,
			.when = *now,
		};
		wyo_scene_buffer_send_frame_done(scene_buffer, &event);
	} else if (node->type == WYO_SCENE_NODE_TREE) {
		struct wyo_scene_tree *scene_tree = wyo_scene_tree_from_node(node);
		struct wyo_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_node_send_frame_done(child, scene_output, now);
		}
	}
}

void wyo_scene_output_send_frame_done(struct wyo_scene_output *scene_output,
		struct timespec *now) {
	scene_node_send_frame_done(&scene_output->scene->tree.node,
		scene_output, now);
}

static void scene_output_for_each_scene_buffer(const struct wlr_box *output_box,
		struct wyo_scene_node *node, int lx, int ly,
		wyo_scene_buffer_iterator_func_t user_iterator, void *user_data) {
	if (!node->enabled) {
		return;
	}

	lx += node->x;
	ly += node->y;

	if (node->type == WYO_SCENE_NODE_BUFFER) {
		struct wlr_box node_box = { .x = lx, .y = ly };
		scene_node_get_size(node, &node_box.width, &node_box.height);

		struct wlr_box intersection;
		if (wyo_box_intersection(&intersection, output_box, &node_box)) {
			struct wyo_scene_buffer *scene_buffer =
				wyo_scene_buffer_from_node(node);
			user_iterator(scene_buffer, lx, ly, user_data);
		}
	} else if (node->type == WYO_SCENE_NODE_TREE) {
		struct wyo_scene_tree *scene_tree = wyo_scene_tree_from_node(node);
		struct wyo_scene_node *child;
		wl_list_for_each(child, &scene_tree->children, link) {
			scene_output_for_each_scene_buffer(output_box, child, lx, ly,
				user_iterator, user_data);
		}
	}
}

void wyo_scene_output_for_each_buffer(struct wyo_scene_output *scene_output,
		wyo_scene_buffer_iterator_func_t iterator, void *user_data) {
	struct wlr_box box = { .x = scene_output->x, .y = scene_output->y };
	wyo_output_effective_resolution(scene_output->output,
		&box.width, &box.height);
	scene_output_for_each_scene_buffer(&box, &scene_output->scene->tree.node, 0, 0,
		iterator, user_data);
}

static double get_surface_preferred_buffer_scale(struct wyo_surface *surface) {
	double scale = 1;
	struct wyo_surface_output *surface_output;
	wl_list_for_each(surface_output, &surface->current_outputs, link) {
		if (surface_output->output->scale > scale) {
			scale = surface_output->output->scale;
		}
	}
	return scale;
}

// Output used for frame pacing (surface frame callbacks, presentation
// time feedback, etc), may be NULL
static struct wyo_output *get_surface_frame_pacing_output(struct wyo_surface *surface) {
	struct wyo_output *frame_pacing_output = NULL;
	struct wyo_surface_output *surface_output;
	wl_list_for_each(surface_output, &surface->current_outputs, link) {
		if (frame_pacing_output == NULL ||
				surface_output->output->refresh > frame_pacing_output->refresh) {
			frame_pacing_output = surface_output->output;
		}
	}
	return frame_pacing_output;
}

static void handle_scene_buffer_outputs_update(
		struct wl_listener *listener, void *data) {
	struct wyo_scene_surface *surface =
		wl_container_of(listener, surface, outputs_update);
	struct wyo_scene_outputs_update_event *event = data;
	struct wyo_scene *scene = scene_node_get_root(&surface->buffer->node);

	// If the surface is no longer visible on any output in the scene, keep the
	// last sent preferred configuration to avoid unnecessary redraws
	bool suspend = event->size == 0;

	// To avoid sending redundant leave/enter events when a surface is hidden and then shown
	// without moving to a different output the following policy is implemented:
	//
	// 1. When a surface transitions from being visible on >0 outputs to being visible on 0 outputs
	//    don't send any leave events.
	//
	// 2. When a surface transitions from being visible on 0 outputs to being visible on >0 outputs
	//    send leave events for all entered outputs on which the surface is no longer visible as
	//    well as enter events for any outputs not already entered.
	struct wyo_surface_output *entered_output, *tmp;
	wl_list_for_each_safe(entered_output, tmp, &surface->surface->current_outputs, link) {
		bool active = false;
		for (size_t i = 0; i < event->size; i++) {
			if (entered_output->output == event->active[i]->output) {
				active = true;
				break;
			}
		}

		struct wyo_scene_output *scene_output;
		wl_list_for_each(scene_output, &scene->outputs, link) {
			if (scene_output->output == entered_output->output) {
				if (!suspend && !active) {
					wyo_surface_send_leave(surface->surface, entered_output->output);
				}
				break;
			}
		}
	}

	// No reason to update the preferred configuration if we aren't sending leave/enter events.
	if (suspend) {
		return;
	}

	for (size_t i = 0; i < event->size; i++) {
		// This function internally checks if an enter event was already sent for the output
		// to avoid sending redundant events.
		wyo_surface_send_enter(surface->surface, event->active[i]->output);
	}

	double scale = get_surface_preferred_buffer_scale(surface->surface);
	wyo_fractional_scale_v1_notify_scale(surface->surface, scale);
	wyo_surface_set_preferred_buffer_scale(surface->surface, ceil(scale));

}

static void handle_scene_buffer_output_sample(
		struct wl_listener *listener, void *data) {
	struct wyo_scene_surface *surface =
		wl_container_of(listener, surface, output_sample);
	const struct wyo_scene_output_sample_event *event = data;
	struct wyo_output *output = event->output->output;
	if (get_surface_frame_pacing_output(surface->surface) != output) {
		return;
	}

	if (event->direct_scanout) {
		wyo_presentation_surface_scanned_out_on_output(surface->surface, output);
	} else {
		wyo_presentation_surface_textured_on_output(surface->surface, output);
	}

	struct wlr_linux_drm_syncobj_surface_v1_state *syncobj_surface_state =
		wyo_linux_drm_syncobj_v1_get_surface_state((struct wyo_surface *)surface->surface);
	if (syncobj_surface_state != NULL && event->release_timeline != NULL) {
		wyo_linux_drm_syncobj_v1_state_add_release_point(syncobj_surface_state,
			event->release_timeline, event->release_point, output->event_loop);
	}
}

static void handle_scene_buffer_frame_done(
		struct wl_listener *listener, void *data) {
	struct wyo_scene_surface *surface =
		wl_container_of(listener, surface, frame_done);
	struct wyo_scene_frame_done_event *event = data;
	if (get_surface_frame_pacing_output(surface->surface) != event->output->output) {
		return;
	}

	wyo_surface_send_frame_done(surface->surface, &event->when);
}

void wyo_scene_surface_send_frame_done(struct wyo_scene_surface *scene_surface,
		const struct timespec *when) {
	if (!pixman_region32_empty(&scene_surface->buffer->node.visible)) {
		wyo_surface_send_frame_done(scene_surface->surface, when);
	}
}

static void scene_surface_handle_surface_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_scene_surface *surface =
		wl_container_of(listener, surface, surface_destroy);

	wyo_scene_node_destroy(&surface->buffer->node);
}

static int min(int a, int b) {
	return a < b ? a : b;
}

static void surface_reconfigure(struct wyo_scene_surface *scene_surface) {
	struct wyo_scene_buffer *scene_buffer = scene_surface->buffer;
	struct wyo_surface *surface = scene_surface->surface;
	struct wyo_surface_state *state = &surface->current;

	struct wlr_fbox src_box;
	wyo_surface_get_buffer_source_box(surface, &src_box);

	pixman_region32_t opaque;
	pixman_region32_init(&opaque);
	pixman_region32_copy(&opaque, &surface->opaque_region);

	int width = state->width;
	int height = state->height;

	if (!wyo_box_empty(&scene_surface->clip)) {
		struct wlr_box *clip = &scene_surface->clip;

		int buffer_width = state->buffer_width;
		int buffer_height = state->buffer_height;
		width = min(clip->width, width - clip->x);
		height = min(clip->height, height - clip->y);

		wyo_fbox_transform(&src_box, &src_box, state->transform,
			buffer_width, buffer_height);
		wyo_output_transform_coords(state->transform, &buffer_width, &buffer_height);

		src_box.x += (double)(clip->x * src_box.width) / state->width;
		src_box.y += (double)(clip->y * src_box.height) / state->height;
		src_box.width *= (double)width / state->width;
		src_box.height *= (double)height / state->height;

		wyo_fbox_transform(&src_box, &src_box, wyo_output_transform_invert(state->transform),
			buffer_width, buffer_height);

		pixman_region32_translate(&opaque, -clip->x, -clip->y);
		pixman_region32_intersect_rect(&opaque, &opaque, 0, 0, width, height);
	}

	if (width <= 0 || height <= 0) {
		wyo_scene_buffer_set_buffer(scene_buffer, NULL);
		pixman_region32_fini(&opaque);
		return;
	}

	float opacity = 1.0;
	const struct wlr_alpha_modifier_surface_v1_state *alpha_modifier_state =
		wyo_alpha_modifier_v1_get_surface_state((struct wyo_surface *)surface);
	if (alpha_modifier_state != NULL) {
		opacity = (float)alpha_modifier_state->multiplier;
	}

	enum wlr_color_transfer_function tf = WLR_COLOR_TRANSFER_FUNCTION_GAMMA22;
	enum wlr_color_named_primaries primaries = WLR_COLOR_NAMED_PRIMARIES_SRGB;
	const struct wlr_image_description_v1_data *img_desc =
		wyo_surface_get_image_description_v1_data((struct wyo_surface *)surface);
	if (img_desc != NULL) {
		tf = wyo_color_manager_v1_transfer_function_to_wlr(img_desc->tf_named);
		primaries = wyo_color_manager_v1_primaries_to_wlr(img_desc->primaries_named);
	}

	enum wlr_color_encoding color_encoding = WLR_COLOR_ENCODING_NONE;
	enum wlr_color_range color_range = WLR_COLOR_RANGE_NONE;
	const struct wlr_color_representation_v1_surface_state *color_repr =
		wyo_color_representation_v1_get_surface_state((struct wyo_surface *)surface);
	if (color_repr != NULL) {
		if (color_repr->coefficients != 0) {
			color_encoding = wyo_color_representation_v1_color_encoding_to_wlr(color_repr->coefficients);
		}
		if (color_repr->range != 0) {
			color_range = wyo_color_representation_v1_color_range_to_wlr(color_repr->range);
		}
	}

	wyo_scene_buffer_set_opaque_region(scene_buffer, &opaque);
	wyo_scene_buffer_set_source_box(scene_buffer, &src_box);
	wyo_scene_buffer_set_dest_size(scene_buffer, width, height);
	wyo_scene_buffer_set_transform(scene_buffer, state->transform);
	wyo_scene_buffer_set_opacity(scene_buffer, opacity);
	wyo_scene_buffer_set_transfer_function(scene_buffer, tf);
	wyo_scene_buffer_set_primaries(scene_buffer, primaries);
	wyo_scene_buffer_set_color_encoding(scene_buffer, color_encoding);
	wyo_scene_buffer_set_color_range(scene_buffer, color_range);

	if (surface->buffer) {
		// If we've cached the buffer's single-pixel buffer color
		// then any in-place updates to the texture wouldn't be
		// reflected in rendering. So only allow in-place texture
		// updates if it's not a single pixel buffer.  Note that we
		// can't use the cached scene_buffer->is_single_pixel_buffer
		// because that's only set later on.
		struct wlr_linux_drm_syncobj_surface_v1_state *syncobj_surface_state =
			wyo_linux_drm_syncobj_v1_get_surface_state((struct wyo_surface *)surface);

		struct wyo_scene_buffer_set_buffer_options options = {
			.damage = &surface->buffer_damage,
		};
		if (syncobj_surface_state != NULL) {
			options.wait_timeline = syncobj_surface_state->acquire_timeline;
			options.wait_point = syncobj_surface_state->acquire_point;
		}
		wyo_scene_buffer_set_buffer_with_options(scene_buffer,
			&surface->buffer->base, &options);
	} else {
		wyo_scene_buffer_set_buffer(scene_buffer, NULL);
	}

	pixman_region32_fini(&opaque);
}

static void handle_scene_surface_surface_commit(
		struct wl_listener *listener, void *data) {
	struct wyo_scene_surface *surface =
		wl_container_of(listener, surface, surface_commit);
	struct wyo_scene_buffer *scene_buffer = surface->buffer;

	surface_reconfigure(surface);

	// If the surface has requested a frame done event, honour that. The
	// frame_callback_list will be populated in this case. We should only
	// schedule the frame however if the node is enabled and there is an
	// output intersecting, otherwise the frame done events would never reach
	// the surface anyway.
	int lx, ly;
	bool enabled = wyo_scene_node_coords(&scene_buffer->node, &lx, &ly);
	struct wyo_output *output = get_surface_frame_pacing_output(surface->surface);
	if (!wl_list_empty(&surface->surface->current.frame_callback_list) && output && enabled) {
		wyo_output_schedule_frame(output);
	}
}

static bool scene_buffer_point_accepts_input(struct wyo_scene_buffer *scene_buffer,
		double *sx, double *sy) {
	struct wyo_scene_surface *scene_surface =
		wyo_scene_surface_try_from_buffer(scene_buffer);

	*sx += scene_surface->clip.x;
	*sy += scene_surface->clip.y;

	return wyo_surface_point_accepts_input(scene_surface->surface, *sx, *sy);
}

static void surface_addon_destroy(struct wlr_addon *addon) {
	struct wyo_scene_surface *surface = wl_container_of(addon, surface, addon);

	wyo_addon_finish(&surface->addon);

	wl_list_remove(&surface->outputs_update.link);
	wl_list_remove(&surface->output_sample.link);
	wl_list_remove(&surface->frame_done.link);
	wl_list_remove(&surface->surface_destroy.link);
	wl_list_remove(&surface->surface_commit.link);

	free(surface);
}

static const struct wlr_addon_interface surface_addon_impl = {
	.name = "wyo_scene_surface",
	.destroy = surface_addon_destroy,
};

struct wyo_scene_surface *wyo_scene_surface_try_from_buffer(
		struct wyo_scene_buffer *scene_buffer) {
	struct wlr_addon *addon = wyo_addon_find(&scene_buffer->node.addons,
		scene_buffer, &surface_addon_impl);
	if (!addon) {
		return NULL;
	}

	struct wyo_scene_surface *surface = wl_container_of(addon, surface, addon);
	return surface;
}

struct wyo_scene_surface *wyo_scene_surface_create(struct wyo_scene_tree *parent,
		struct wyo_surface *wyo_surface) {
	struct wyo_scene_surface *surface = calloc(1, sizeof(*surface));
	if (surface == NULL) {
		return NULL;
	}

	struct wyo_scene_buffer *scene_buffer = wyo_scene_buffer_create(parent, NULL);
	if (!scene_buffer) {
		free(surface);
		return NULL;
	}

	surface->buffer = scene_buffer;
	surface->surface = wyo_surface;
	scene_buffer->point_accepts_input = scene_buffer_point_accepts_input;

	surface->outputs_update.notify = handle_scene_buffer_outputs_update;
	wl_signal_add(&scene_buffer->events.outputs_update, &surface->outputs_update);

	surface->output_sample.notify = handle_scene_buffer_output_sample;
	wl_signal_add(&scene_buffer->events.output_sample, &surface->output_sample);

	surface->frame_done.notify = handle_scene_buffer_frame_done;
	wl_signal_add(&scene_buffer->events.frame_done, &surface->frame_done);

	surface->surface_destroy.notify = scene_surface_handle_surface_destroy;
	wl_signal_add(&wyo_surface->events.destroy, &surface->surface_destroy);

	surface->surface_commit.notify = handle_scene_surface_surface_commit;
	wl_signal_add(&wyo_surface->events.commit, &surface->surface_commit);

	wyo_addon_init(&surface->addon, &scene_buffer->node.addons,
		scene_buffer, &surface_addon_impl);

	surface_reconfigure(surface);

	return surface;
}

void scene_surface_set_clip(struct wyo_scene_surface *surface, struct wlr_box *clip) {
	if (wyo_box_equal(clip, &surface->clip)) {
		return;
	}

	if (clip) {
		surface->clip = *clip;
	} else {
		surface->clip = (struct wlr_box){0};
	}

	surface_reconfigure(surface);
}

struct wyo_scene_subsurface_tree {
	struct wyo_scene_tree *tree;
	struct wyo_surface *surface;
	struct wyo_scene_surface *scene_surface;

	struct wl_listener surface_destroy;
	struct wl_listener surface_commit;
	struct wl_listener surface_map;
	struct wl_listener surface_unmap;
	struct wl_listener surface_new_subsurface;

	struct wyo_scene_subsurface_tree *parent; // NULL for the top-level surface

	struct wlr_addon scene_addon;

	struct wlr_box clip;

	// Only valid if the surface is a sub-surface

	struct wlr_addon surface_addon;

	struct wl_listener subsurface_destroy;
};

static void subsurface_tree_addon_destroy(struct wlr_addon *addon) {
	struct wyo_scene_subsurface_tree *subsurface_tree =
		wl_container_of(addon, subsurface_tree, scene_addon);
	// tree and scene_surface will be cleaned up by scene_node_finish
	if (subsurface_tree->parent) {
		wyo_addon_finish(&subsurface_tree->surface_addon);
		wl_list_remove(&subsurface_tree->subsurface_destroy.link);
	}
	wyo_addon_finish(&subsurface_tree->scene_addon);
	wl_list_remove(&subsurface_tree->surface_destroy.link);
	wl_list_remove(&subsurface_tree->surface_commit.link);
	wl_list_remove(&subsurface_tree->surface_map.link);
	wl_list_remove(&subsurface_tree->surface_unmap.link);
	wl_list_remove(&subsurface_tree->surface_new_subsurface.link);
	free(subsurface_tree);
}

static const struct wlr_addon_interface subsurface_tree_surface_addon_impl;

static struct wyo_scene_subsurface_tree *subsurface_tree_from_subsurface(
		struct wyo_scene_subsurface_tree *parent,
		struct wyo_subsurface *subsurface) {
	struct wlr_addon *addon = wyo_addon_find(&subsurface->surface->addons,
		parent, &subsurface_tree_surface_addon_impl);
	assert(addon != NULL);
	struct wyo_scene_subsurface_tree *subsurface_tree =
		wl_container_of(addon, subsurface_tree, surface_addon);
	return subsurface_tree;
}

static bool subsurface_tree_reconfigure_clip(
		struct wyo_scene_subsurface_tree *subsurface_tree) {
	if (subsurface_tree->parent) {
		subsurface_tree->clip = (struct wlr_box){
			.x = subsurface_tree->parent->clip.x - subsurface_tree->tree->node.x,
			.y = subsurface_tree->parent->clip.y - subsurface_tree->tree->node.y,
			.width = subsurface_tree->parent->clip.width,
			.height = subsurface_tree->parent->clip.height,
		};
	}

	if (wyo_box_empty(&subsurface_tree->clip)) {
		scene_surface_set_clip(subsurface_tree->scene_surface, NULL);
		wyo_scene_node_set_enabled(&subsurface_tree->scene_surface->buffer->node, true);
		wyo_scene_node_set_position(&subsurface_tree->scene_surface->buffer->node, 0, 0);

		return false;
	} else {
		struct wlr_box clip = subsurface_tree->clip;
		struct wlr_box surface_box = {
			.width = subsurface_tree->surface->current.width,
			.height = subsurface_tree->surface->current.height,
		};

		bool intersects = wyo_box_intersection(&clip, &clip, &surface_box);
		wyo_scene_node_set_enabled(&subsurface_tree->scene_surface->buffer->node, intersects);

		if (intersects) {
			wyo_scene_node_set_position(&subsurface_tree->scene_surface->buffer->node, clip.x, clip.y);
			scene_surface_set_clip(subsurface_tree->scene_surface, &clip);
		}

		return true;
	}
}

static void subsurface_tree_reconfigure(
		struct wyo_scene_subsurface_tree *subsurface_tree) {
	bool has_clip = subsurface_tree_reconfigure_clip(subsurface_tree);

	struct wyo_surface *surface = subsurface_tree->surface;

	struct wyo_scene_node *prev = NULL;
	struct wyo_subsurface *subsurface;
	wl_list_for_each(subsurface, &surface->current.subsurfaces_below,
			current.link) {
		struct wyo_scene_subsurface_tree *child =
			subsurface_tree_from_subsurface(subsurface_tree, subsurface);
		if (prev != NULL) {
			wyo_scene_node_place_above(&child->tree->node, prev);
		}
		prev = &child->tree->node;

		wyo_scene_node_set_position(&child->tree->node,
			subsurface->current.x, subsurface->current.y);

		if (has_clip) {
			subsurface_tree_reconfigure_clip(child);
		}
	}

	if (prev != NULL) {
		wyo_scene_node_place_above(&subsurface_tree->scene_surface->buffer->node, prev);
	}
	prev = &subsurface_tree->scene_surface->buffer->node;

	wl_list_for_each(subsurface, &surface->current.subsurfaces_above,
			current.link) {
		struct wyo_scene_subsurface_tree *child =
			subsurface_tree_from_subsurface(subsurface_tree, subsurface);
		wyo_scene_node_place_above(&child->tree->node, prev);
		prev = &child->tree->node;

		wyo_scene_node_set_position(&child->tree->node,
			subsurface->current.x, subsurface->current.y);

		if (has_clip) {
			subsurface_tree_reconfigure_clip(child);
		}
	}
}

static void subsurface_tree_handle_surface_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_scene_subsurface_tree *subsurface_tree =
		wl_container_of(listener, subsurface_tree, surface_destroy);
	wyo_scene_node_destroy(&subsurface_tree->tree->node);
}

static void subsurface_tree_handle_surface_commit(struct wl_listener *listener,
		void *data) {
	struct wyo_scene_subsurface_tree *subsurface_tree =
		wl_container_of(listener, subsurface_tree, surface_commit);

	// TODO: only do this on subsurface order or position change
	subsurface_tree_reconfigure(subsurface_tree);
}

static void subsurface_tree_handle_subsurface_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_scene_subsurface_tree *subsurface_tree =
		wl_container_of(listener, subsurface_tree, subsurface_destroy);
	wyo_scene_node_destroy(&subsurface_tree->tree->node);
}

static void subsurface_tree_handle_surface_map(struct wl_listener *listener,
		void *data) {
	struct wyo_scene_subsurface_tree *subsurface_tree =
		wl_container_of(listener, subsurface_tree, surface_map);

	wyo_scene_node_set_enabled(&subsurface_tree->tree->node, true);
}

static void subsurface_tree_handle_surface_unmap(struct wl_listener *listener,
		void *data) {
	struct wyo_scene_subsurface_tree *subsurface_tree =
		wl_container_of(listener, subsurface_tree, surface_unmap);

	wyo_scene_node_set_enabled(&subsurface_tree->tree->node, false);
}

static void subsurface_tree_surface_addon_destroy(struct wlr_addon *addon) {
	struct wyo_scene_subsurface_tree *subsurface_tree =
		wl_container_of(addon, subsurface_tree, surface_addon);
	wyo_scene_node_destroy(&subsurface_tree->tree->node);
}

static const struct wlr_addon_interface subsurface_tree_surface_addon_impl = {
	.name = "wyo_scene_subsurface_tree",
	.destroy = subsurface_tree_surface_addon_destroy,
};

static struct wyo_scene_subsurface_tree *scene_surface_tree_create(
	struct wyo_scene_tree *parent, struct wyo_surface *surface);

static bool subsurface_tree_create_subsurface(
		struct wyo_scene_subsurface_tree *parent,
		struct wyo_subsurface *subsurface) {
	struct wyo_scene_subsurface_tree *child = scene_surface_tree_create(
		parent->tree, subsurface->surface);
	if (child == NULL) {
		return false;
	}

	child->parent = parent;

	wyo_addon_init(&child->surface_addon, &subsurface->surface->addons,
		parent, &subsurface_tree_surface_addon_impl);

	child->subsurface_destroy.notify = subsurface_tree_handle_subsurface_destroy;
	wl_signal_add(&subsurface->events.destroy, &child->subsurface_destroy);

	return true;
}

static void subsurface_tree_handle_surface_new_subsurface(
		struct wl_listener *listener, void *data) {
	struct wyo_scene_subsurface_tree *subsurface_tree =
		wl_container_of(listener, subsurface_tree, surface_new_subsurface);
	struct wyo_subsurface *subsurface = data;
	if (!subsurface_tree_create_subsurface(subsurface_tree, subsurface)) {
		wl_resource_post_no_memory(subsurface->resource);
	}
}

static const struct wlr_addon_interface subsurface_tree_addon_impl = {
	.name = "wyo_scene_subsurface_tree",
	.destroy = subsurface_tree_addon_destroy,
};

static struct wyo_scene_subsurface_tree *scene_surface_tree_create(
		struct wyo_scene_tree *parent, struct wyo_surface *surface) {
	struct wyo_scene_subsurface_tree *subsurface_tree =
		calloc(1, sizeof(*subsurface_tree));
	if (subsurface_tree == NULL) {
		return NULL;
	}

	subsurface_tree->tree = wyo_scene_tree_create(parent);
	if (subsurface_tree->tree == NULL) {
		goto error_surface_tree;
	}

	subsurface_tree->scene_surface =
		wyo_scene_surface_create(subsurface_tree->tree, surface);
	if (subsurface_tree->scene_surface == NULL) {
		goto error_scene_surface;
	}

	subsurface_tree->surface = surface;

	struct wyo_subsurface *subsurface;
	wl_list_for_each(subsurface, &surface->current.subsurfaces_below,
			current.link) {
		if (!subsurface_tree_create_subsurface(subsurface_tree, subsurface)) {
			goto error_scene_surface;
		}
	}
	wl_list_for_each(subsurface, &surface->current.subsurfaces_above,
			current.link) {
		if (!subsurface_tree_create_subsurface(subsurface_tree, subsurface)) {
			goto error_scene_surface;
		}
	}

	subsurface_tree_reconfigure(subsurface_tree);

	wyo_addon_init(&subsurface_tree->scene_addon, &subsurface_tree->tree->node.addons,
		NULL, &subsurface_tree_addon_impl);

	subsurface_tree->surface_destroy.notify = subsurface_tree_handle_surface_destroy;
	wl_signal_add(&surface->events.destroy, &subsurface_tree->surface_destroy);

	subsurface_tree->surface_commit.notify = subsurface_tree_handle_surface_commit;
	wl_signal_add(&surface->events.commit, &subsurface_tree->surface_commit);

	subsurface_tree->surface_map.notify = subsurface_tree_handle_surface_map;
	wl_signal_add(&surface->events.map, &subsurface_tree->surface_map);

	subsurface_tree->surface_unmap.notify = subsurface_tree_handle_surface_unmap;
	wl_signal_add(&surface->events.unmap, &subsurface_tree->surface_unmap);

	subsurface_tree->surface_new_subsurface.notify =
		subsurface_tree_handle_surface_new_subsurface;
	wl_signal_add(&surface->events.new_subsurface,
		&subsurface_tree->surface_new_subsurface);

	wyo_scene_node_set_enabled(&subsurface_tree->tree->node, surface->mapped);

	return subsurface_tree;

error_scene_surface:
	wyo_scene_node_destroy(&subsurface_tree->tree->node);
error_surface_tree:
	free(subsurface_tree);
	return NULL;
}

struct wyo_scene_tree *wyo_scene_subsurface_tree_create(
		struct wyo_scene_tree *parent, struct wyo_surface *surface) {
	struct wyo_scene_subsurface_tree *subsurface_tree =
		scene_surface_tree_create(parent, surface);
	if (subsurface_tree == NULL) {
		return NULL;
	}
	return subsurface_tree->tree;
}

static struct wyo_scene_subsurface_tree *get_subsurface_tree_from_node(
		struct wyo_scene_node *node) {
	struct wlr_addon *addon = wyo_addon_find(&node->addons, NULL, &subsurface_tree_addon_impl);
	if (!addon) {
		return NULL;
	}

	struct wyo_scene_subsurface_tree *tree =
		wl_container_of(addon, tree, scene_addon);
	return tree;
}

static bool subsurface_tree_set_clip(struct wyo_scene_node *node,
		const struct wlr_box *clip) {
	if (node->type != WYO_SCENE_NODE_TREE) {
		return false;
	}

	bool discovered_subsurface_tree = false;
	struct wyo_scene_subsurface_tree *tree = get_subsurface_tree_from_node(node);
	if (tree) {
		if (tree->parent == NULL) {
			if (wyo_box_equal(&tree->clip, clip)) {
				return true;
			}

			if (clip) {
				tree->clip = *clip;
			} else {
				tree->clip = (struct wlr_box){0};
			}
		}

		discovered_subsurface_tree = true;
		subsurface_tree_reconfigure_clip(tree);
	}

	struct wyo_scene_tree *scene_tree = wyo_scene_tree_from_node(node);
	struct wyo_scene_node *child;
	wl_list_for_each(child, &scene_tree->children, link) {
		discovered_subsurface_tree |= subsurface_tree_set_clip(child, clip);
	}

	return discovered_subsurface_tree;
}

void wyo_scene_subsurface_tree_set_clip(struct wyo_scene_node *node,
		const struct wlr_box *clip) {
#ifndef NDEBUG
	bool found =
#endif
		subsurface_tree_set_clip(node, clip);

	assert(found);
}

struct wyo_scene_xdg_surface {
	struct wyo_scene_tree *tree;
	struct wyo_xdg_surface *xdg_surface;
	struct wyo_scene_tree *surface_tree;

	struct wl_listener tree_destroy;
	struct wl_listener xdg_surface_destroy;
	struct wl_listener xdg_surface_commit;
};

static void scene_xdg_surface_handle_tree_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_scene_xdg_surface *scene_xdg_surface =
		wl_container_of(listener, scene_xdg_surface, tree_destroy);
	// tree and surface_node will be cleaned up by scene_node_finish
	wl_list_remove(&scene_xdg_surface->tree_destroy.link);
	wl_list_remove(&scene_xdg_surface->xdg_surface_destroy.link);
	wl_list_remove(&scene_xdg_surface->xdg_surface_commit.link);
	free(scene_xdg_surface);
}

static void scene_xdg_surface_handle_xdg_surface_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_scene_xdg_surface *scene_xdg_surface =
		wl_container_of(listener, scene_xdg_surface, xdg_surface_destroy);
	wyo_scene_node_destroy(&scene_xdg_surface->tree->node);
}

static void scene_xdg_surface_update_position(
		struct wyo_scene_xdg_surface *scene_xdg_surface) {
	struct wyo_xdg_surface *xdg_surface = scene_xdg_surface->xdg_surface;

	wyo_scene_node_set_position(&scene_xdg_surface->surface_tree->node,
		-xdg_surface->geometry.x, -xdg_surface->geometry.y);

	if (xdg_surface->role == WYO_XDG_SURFACE_ROLE_POPUP) {
		struct wyo_xdg_popup *popup = xdg_surface->popup;
		if (popup != NULL) {
			wyo_scene_node_set_position(&scene_xdg_surface->tree->node,
				popup->current.geometry.x, popup->current.geometry.y);
		}
	}
}

static void scene_xdg_surface_handle_xdg_surface_commit(struct wl_listener *listener,
		void *data) {
	struct wyo_scene_xdg_surface *scene_xdg_surface =
		wl_container_of(listener, scene_xdg_surface, xdg_surface_commit);
	scene_xdg_surface_update_position(scene_xdg_surface);
}

struct wyo_scene_tree *wyo_scene_xdg_surface_create(
		struct wyo_scene_tree *parent, struct wyo_xdg_surface *xdg_surface) {
	struct wyo_scene_xdg_surface *scene_xdg_surface =
		calloc(1, sizeof(*scene_xdg_surface));
	if (scene_xdg_surface == NULL) {
		return NULL;
	}

	scene_xdg_surface->xdg_surface = xdg_surface;

	scene_xdg_surface->tree = wyo_scene_tree_create(parent);
	if (scene_xdg_surface->tree == NULL) {
		free(scene_xdg_surface);
		return NULL;
	}

	scene_xdg_surface->surface_tree = wyo_scene_subsurface_tree_create(
		scene_xdg_surface->tree, xdg_surface->surface);
	if (scene_xdg_surface->surface_tree == NULL) {
		wyo_scene_node_destroy(&scene_xdg_surface->tree->node);
		free(scene_xdg_surface);
		return NULL;
	}

	scene_xdg_surface->tree_destroy.notify =
		scene_xdg_surface_handle_tree_destroy;
	wl_signal_add(&scene_xdg_surface->tree->node.events.destroy,
		&scene_xdg_surface->tree_destroy);

	scene_xdg_surface->xdg_surface_destroy.notify =
		scene_xdg_surface_handle_xdg_surface_destroy;
	wl_signal_add(&xdg_surface->events.destroy, &scene_xdg_surface->xdg_surface_destroy);

	scene_xdg_surface->xdg_surface_commit.notify =
		scene_xdg_surface_handle_xdg_surface_commit;
	wl_signal_add(&xdg_surface->surface->events.commit,
		&scene_xdg_surface->xdg_surface_commit);

	scene_xdg_surface_update_position(scene_xdg_surface);

	return scene_xdg_surface->tree;
}

static void scene_layer_surface_handle_tree_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_scene_layer_surface_v1 *scene_layer_surface =
		wl_container_of(listener, scene_layer_surface, tree_destroy);
	// tree and surface_node will be cleaned up by scene_node_finish
	wl_list_remove(&scene_layer_surface->tree_destroy.link);
	wl_list_remove(&scene_layer_surface->layer_surface_destroy.link);
	free(scene_layer_surface);
}

static void scene_layer_surface_handle_layer_surface_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_scene_layer_surface_v1 *scene_layer_surface =
		wl_container_of(listener, scene_layer_surface, layer_surface_destroy);
	wyo_scene_node_destroy(&scene_layer_surface->tree->node);
}

static void layer_surface_exclusive_zone(
		struct WyoLayerSurfaceState *state,
		enum wlr_edges edge,
		struct wlr_box *usable_area) {
	switch (edge) {
	case WLR_EDGE_NONE:
		return;
	case WLR_EDGE_TOP:
		usable_area->y += state->exclusive_zone + state->margin.top;
		usable_area->height -= state->exclusive_zone + state->margin.top;
		break;
	case WLR_EDGE_BOTTOM:
		usable_area->height -= state->exclusive_zone + state->margin.bottom;
		break;
	case WLR_EDGE_LEFT:
		usable_area->x += state->exclusive_zone + state->margin.left;
		usable_area->width -= state->exclusive_zone + state->margin.left;
		break;
	case WLR_EDGE_RIGHT:
		usable_area->width -= state->exclusive_zone + state->margin.right;
		break;
	}

	if (usable_area->width < 0) {
		usable_area->width = 0;
	}
	if (usable_area->height < 0) {
		usable_area->height = 0;
	}
}

void wyo_scene_layer_surface_v1_configure(
		struct wyo_scene_layer_surface_v1 *scene_layer_surface,
		const struct wlr_box *full_area, struct wlr_box *usable_area) {
	struct WyoLayerSurface *layer_surface =
		scene_layer_surface->layer_surface;
	struct WyoLayerSurfaceState *state = &layer_surface->current;

	// If the exclusive zone is set to -1, the layer surface will use the
	// full area of the output, otherwise it is constrained to the
	// remaining usable area.
	struct wlr_box bounds;
	if (state->exclusive_zone == -1) {
		bounds = *full_area;
	} else {
		bounds = *usable_area;
	}

	struct wlr_box box = {
		.width = state->desired_width,
		.height = state->desired_height,
	};

	// Horizontal positioning
	if (box.width == 0) {
		box.x = bounds.x + state->margin.left;
		box.width = bounds.width -
			(state->margin.left + state->margin.right);
	} else if (state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT &&
			state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT) {
		box.x = bounds.x + bounds.width/2 -box.width/2;
	} else if (state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) {
		box.x = bounds.x + state->margin.left;
	} else if (state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT) {
		box.x = bounds.x + bounds.width - box.width - state->margin.right;
	} else {
		box.x = bounds.x + bounds.width/2 - box.width/2;
	}

	// Vertical positioning
	if (box.height == 0) {
		box.y = bounds.y + state->margin.top;
		box.height = bounds.height -
			(state->margin.top + state->margin.bottom);
	} else if (state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP &&
			state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) {
		box.y = bounds.y + bounds.height/2 - box.height/2;
	} else if (state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) {
		box.y = bounds.y + state->margin.top;
	} else if (state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM) {
		box.y = bounds.y + bounds.height - box.height - state->margin.bottom;
	} else {
		box.y = bounds.y + bounds.height/2 - box.height/2;
	}

	wyo_scene_node_set_position(&scene_layer_surface->tree->node, box.x, box.y);
	wyo_layer_surface_configure(layer_surface, box.width, box.height);

	if (layer_surface->surface->mapped && state->exclusive_zone > 0) {
		enum wlr_edges edge = wyo_layer_surface_get_exclusive_edge(layer_surface);
		layer_surface_exclusive_zone(state, edge, usable_area);
	}
}

struct wyo_scene_layer_surface_v1 *wyo_scene_layer_surface_v1_create(
		struct wyo_scene_tree *parent,
		struct WyoLayerSurface *layer_surface) {
	struct wyo_scene_layer_surface_v1 *scene_layer_surface =
		calloc(1, sizeof(*scene_layer_surface));
	if (scene_layer_surface == NULL) {
		return NULL;
	}

	scene_layer_surface->layer_surface = layer_surface;

	scene_layer_surface->tree = wyo_scene_tree_create(parent);
	if (scene_layer_surface->tree == NULL) {
		free(scene_layer_surface);
		return NULL;
	}

	struct wyo_scene_tree *surface_tree = wyo_scene_subsurface_tree_create(
		scene_layer_surface->tree, layer_surface->surface);
	if (surface_tree == NULL) {
		wyo_scene_node_destroy(&scene_layer_surface->tree->node);
		free(scene_layer_surface);
		return NULL;
	}

	scene_layer_surface->tree_destroy.notify =
		scene_layer_surface_handle_tree_destroy;
	wl_signal_add(&scene_layer_surface->tree->node.events.destroy,
		&scene_layer_surface->tree_destroy);

	scene_layer_surface->layer_surface_destroy.notify =
		scene_layer_surface_handle_layer_surface_destroy;
	wl_signal_add(&layer_surface->events.destroy,
		&scene_layer_surface->layer_surface_destroy);

	return scene_layer_surface;
}

struct wyo_scene_output_layout {
	struct wyo_output_layout *layout;
	struct wyo_scene *scene;

	struct wl_list outputs; // wyo_scene_output_layout_output.link

	struct wl_listener layout_change;
	struct wl_listener layout_destroy;
	struct wl_listener scene_destroy;
};

struct wyo_scene_output_layout_output {
	struct wyo_output_layout_output *layout_output;
	struct wyo_scene_output *scene_output;

	struct wl_list link; // wyo_scene_output_layout.outputs

	struct wl_listener layout_output_destroy;
	struct wl_listener scene_output_destroy;
};

static void scene_output_layout_output_destroy(
		struct wyo_scene_output_layout_output *solo) {
	wl_list_remove(&solo->layout_output_destroy.link);
	wl_list_remove(&solo->scene_output_destroy.link);
	wl_list_remove(&solo->link);
	free(solo);
}

static void scene_output_layout_output_handle_layout_output_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_scene_output_layout_output *solo =
		wl_container_of(listener, solo, layout_output_destroy);
	scene_output_layout_output_destroy(solo);
}

static void scene_output_layout_output_handle_scene_output_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_scene_output_layout_output *solo =
		wl_container_of(listener, solo, scene_output_destroy);
	scene_output_layout_output_destroy(solo);
}

static void scene_output_layout_destroy(struct wyo_scene_output_layout *sol) {
	struct wyo_scene_output_layout_output *solo, *tmp;
	wl_list_for_each_safe(solo, tmp, &sol->outputs, link) {
		scene_output_layout_output_destroy(solo);
	}
	wl_list_remove(&sol->layout_change.link);
	wl_list_remove(&sol->layout_destroy.link);
	wl_list_remove(&sol->scene_destroy.link);
	free(sol);
}

static void scene_output_layout_handle_layout_change(
		struct wl_listener *listener, void *data) {
	struct wyo_scene_output_layout *sol =
		wl_container_of(listener, sol, layout_change);

	struct wyo_scene_output_layout_output *solo;
	wl_list_for_each(solo, &sol->outputs, link) {
		wyo_scene_output_set_position(solo->scene_output,
			solo->layout_output->x, solo->layout_output->y);
	}
}

void wyo_scene_output_layout_add_output(struct wyo_scene_output_layout *sol,
		struct wyo_output_layout_output *lo, struct wyo_scene_output *so) {
	assert(lo->output == so->output);

	struct wyo_scene_output_layout_output *solo;
	wl_list_for_each(solo, &sol->outputs, link) {
		if (solo->scene_output == so) {
			return;
		}
	}

	solo = calloc(1, sizeof(*solo));
	if (solo == NULL) {
		return;
	}

	solo->scene_output = so;
	solo->layout_output = lo;

	solo->layout_output_destroy.notify =
		scene_output_layout_output_handle_layout_output_destroy;
	wl_signal_add(&lo->events.destroy, &solo->layout_output_destroy);

	solo->scene_output_destroy.notify =
		scene_output_layout_output_handle_scene_output_destroy;
	wl_signal_add(&solo->scene_output->events.destroy,
		&solo->scene_output_destroy);

	wl_list_insert(&sol->outputs, &solo->link);

	wyo_scene_output_set_position(solo->scene_output, lo->x, lo->y);
}

static void scene_output_layout_handle_layout_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_scene_output_layout *sol =
		wl_container_of(listener, sol, layout_destroy);
	scene_output_layout_destroy(sol);
}

static void scene_output_layout_handle_scene_destroy(
		struct wl_listener *listener, void *data) {
	struct wyo_scene_output_layout *sol =
		wl_container_of(listener, sol, scene_destroy);
	scene_output_layout_destroy(sol);
}

struct wyo_scene_output_layout *wyo_scene_attach_output_layout(struct wyo_scene *scene,
		struct wyo_output_layout *output_layout) {
	struct wyo_scene_output_layout *sol = calloc(1, sizeof(*sol));
	if (sol == NULL) {
		return NULL;
	}

	sol->scene = scene;
	sol->layout = output_layout;

	wl_list_init(&sol->outputs);

	sol->layout_destroy.notify = scene_output_layout_handle_layout_destroy;
	wl_signal_add(&output_layout->events.destroy, &sol->layout_destroy);

	sol->layout_change.notify = scene_output_layout_handle_layout_change;
	wl_signal_add(&output_layout->events.change, &sol->layout_change);

	sol->scene_destroy.notify = scene_output_layout_handle_scene_destroy;
	wl_signal_add(&scene->tree.node.events.destroy, &sol->scene_destroy);

	return sol;
}

#pragma GCC diagnostic pop

/*
 * Presentation time, ported in-tree from wlroots 0.20.2 (MIT).
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#define PRESENTATION_VERSION 2

struct wyo_presentation_surface_state {
	struct wyo_presentation_feedback *feedback;
};

struct wyo_presentation_surface {
	struct wyo_presentation_surface_state current, pending;

	struct wlr_addon addon; // wyo_surface.addons
	struct wyo_surface_synced synced;
};

static void feedback_handle_resource_destroy(struct wl_resource *resource) {
	wl_list_remove(wl_resource_get_link(resource));
}

static void feedback_resource_send_presented(
		struct wl_resource *feedback_resource,
		const struct wyo_presentation_event *event) {
	struct wl_client *client = wl_resource_get_client(feedback_resource);
	struct wl_resource *output_resource;
	wl_resource_for_each(output_resource, &event->output->resources) {
		if (wl_resource_get_client(output_resource) == client) {
			wp_presentation_feedback_send_sync_output(feedback_resource,
				output_resource);
		}
	}

	uint32_t tv_sec_hi = event->tv_sec >> 32;
	uint32_t tv_sec_lo = event->tv_sec & 0xFFFFFFFF;
	uint32_t seq_hi = event->seq >> 32;
	uint32_t seq_lo = event->seq & 0xFFFFFFFF;
	wp_presentation_feedback_send_presented(feedback_resource,
		tv_sec_hi, tv_sec_lo, event->tv_nsec, event->refresh,
		seq_hi, seq_lo, event->flags);

	wl_resource_destroy(feedback_resource);
}

static void feedback_resource_send_discarded(
		struct wl_resource *feedback_resource) {
	wp_presentation_feedback_send_discarded(feedback_resource);
	wl_resource_destroy(feedback_resource);
}

static const struct wlr_addon_interface presentation_surface_addon_impl;

static void presentation_surface_addon_destroy(struct wlr_addon *addon) {
	struct wyo_presentation_surface *p_surface =
		wl_container_of(addon, p_surface, addon);

	wyo_addon_finish(addon);
	wyo_surface_synced_finish(&p_surface->synced);

	free(p_surface);
}

static const struct wlr_addon_interface presentation_surface_addon_impl = {
	.name = "wyo_presentation_surface",
	.destroy = presentation_surface_addon_destroy,
};

static void surface_synced_finish_state(void *_state) {
	struct wyo_presentation_surface_state *state = _state;
	wyo_presentation_feedback_destroy(state->feedback);
}

static void surface_synced_move_state(void *_dst, void *_src) {
	struct wyo_presentation_surface_state *dst = _dst, *src = _src;
	surface_synced_finish_state(dst);
	dst->feedback = src->feedback;
	src->feedback = NULL;
}

static const struct wyo_surface_synced_impl surface_synced_impl = {
	.state_size = sizeof(struct wyo_presentation_surface_state),
	.finish_state = surface_synced_finish_state,
	.move_state = surface_synced_move_state,
};

static void presentation_handle_feedback(struct wl_client *client,
		struct wl_resource *presentation_resource,
		struct wl_resource *surface_resource, uint32_t id) {
	struct wyo_surface *surface = wyo_surface_from_resource(surface_resource);

	struct wlr_addon *addon =
		wyo_addon_find(&surface->addons, NULL, &presentation_surface_addon_impl);
	struct wyo_presentation_surface *p_surface = NULL;
	if (addon != NULL) {
		p_surface = wl_container_of(addon, p_surface, addon);
	} else {
		p_surface = calloc(1, sizeof(*p_surface));
		if (p_surface == NULL) {
			wl_client_post_no_memory(client);
			return;
		}
		wyo_addon_init(&p_surface->addon, &surface->addons,
			NULL, &presentation_surface_addon_impl);
		if (!wyo_surface_synced_init(&p_surface->synced, surface,
				&surface_synced_impl, &p_surface->pending, &p_surface->current)) {
			free(p_surface);
			wl_client_post_no_memory(client);
			return;
		}
	}

	struct wyo_presentation_feedback *feedback = p_surface->pending.feedback;
	if (feedback == NULL) {
		feedback = calloc(1, sizeof(*feedback));
		if (feedback == NULL) {
			wl_client_post_no_memory(client);
			return;
		}

		wl_list_init(&feedback->resources);
		p_surface->pending.feedback = feedback;
	}

	uint32_t version = wl_resource_get_version(presentation_resource);
	struct wl_resource *resource = wl_resource_create(client,
		&wp_presentation_feedback_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, NULL, feedback,
		feedback_handle_resource_destroy);

	wl_list_insert(&feedback->resources, wl_resource_get_link(resource));
}

static void presentation_handle_destroy(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wp_presentation_interface presentation_impl = {
	.feedback = presentation_handle_feedback,
	.destroy = presentation_handle_destroy,
};

static void presentation_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wl_resource *resource = wl_resource_create(client,
		&wp_presentation_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &presentation_impl, NULL, NULL);

	wp_presentation_send_clock_id(resource, CLOCK_MONOTONIC);
}

static void handle_display_destroy(struct wl_listener *listener, void *data) {
	struct wyo_presentation *presentation =
		wl_container_of(listener, presentation, display_destroy);
	wl_signal_emit_mutable(&presentation->events.destroy, presentation);

	assert(wl_list_empty(&presentation->events.destroy.listener_list));

	wl_list_remove(&presentation->display_destroy.link);
	wl_global_destroy(presentation->global);
	free(presentation);
}

struct wyo_presentation *wyo_presentation_create(struct wl_display *display,
		struct wlr_backend *backend, uint32_t version) {
	assert(version <= PRESENTATION_VERSION);

	struct wyo_presentation *presentation = calloc(1, sizeof(*presentation));
	if (presentation == NULL) {
		return NULL;
	}

	presentation->global = wl_global_create(display, &wp_presentation_interface,
		version, NULL, presentation_bind);
	if (presentation->global == NULL) {
		free(presentation);
		return NULL;
	}

	wl_signal_init(&presentation->events.destroy);

	presentation->display_destroy.notify = handle_display_destroy;
	wl_display_add_destroy_listener(display, &presentation->display_destroy);

	return presentation;
}

void wyo_presentation_feedback_send_presented(
		struct wyo_presentation_feedback *feedback,
		const struct wyo_presentation_event *event) {
	struct wl_resource *resource, *tmp;
	wl_resource_for_each_safe(resource, tmp, &feedback->resources) {
		feedback_resource_send_presented(resource, event);
	}
}

struct wyo_presentation_feedback *wyo_presentation_surface_sampled(
		struct wyo_surface *surface) {
	struct wlr_addon *addon =
		wyo_addon_find(&surface->addons, NULL, &presentation_surface_addon_impl);
	if (addon != NULL) {
		struct wyo_presentation_surface *p_surface =
			wl_container_of(addon, p_surface, addon);
		struct wyo_presentation_feedback *sampled =
			p_surface->current.feedback;
		p_surface->current.feedback = NULL;
		return sampled;
	}
	return NULL;
}

static void feedback_unset_output(struct wyo_presentation_feedback *feedback);

void wyo_presentation_feedback_destroy(
		struct wyo_presentation_feedback *feedback) {
	if (feedback == NULL) {
		return;
	}

	struct wl_resource *resource, *tmp;
	wl_resource_for_each_safe(resource, tmp, &feedback->resources) {
		feedback_resource_send_discarded(resource);
	}
	assert(wl_list_empty(&feedback->resources));

	feedback_unset_output(feedback);
	free(feedback);
}

void wyo_presentation_event_from_output(struct wyo_presentation_event *event,
		const struct wyo_output_event_present *output_event) {
	*event = (struct wyo_presentation_event){
		.output = output_event->output,
		.tv_sec = (uint64_t)output_event->when.tv_sec,
		.tv_nsec = (uint32_t)output_event->when.tv_nsec,
		.refresh = (uint32_t)output_event->refresh,
		.seq = (uint64_t)output_event->seq,
		.flags = output_event->flags,
	};
}

static void feedback_unset_output(struct wyo_presentation_feedback *feedback) {
	if (feedback->output == NULL) {
		return;
	}

	feedback->output = NULL;
	wl_list_remove(&feedback->output_commit.link);
	wl_list_remove(&feedback->output_present.link);
	wl_list_remove(&feedback->output_destroy.link);
}

static void feedback_handle_output_commit(struct wl_listener *listener,
		void *data) {
	struct wyo_presentation_feedback *feedback =
		wl_container_of(listener, feedback, output_commit);
	if (feedback->output_committed) {
		return;
	}
	feedback->output_committed = true;
	feedback->output_commit_seq = feedback->output->commit_seq;
}

static void feedback_handle_output_present(struct wl_listener *listener,
		void *data) {
	struct wyo_presentation_feedback *feedback =
		wl_container_of(listener, feedback, output_present);
	struct wyo_output_event_present *output_event = data;

	if (!feedback->output_committed ||
			output_event->commit_seq != feedback->output_commit_seq) {
		return;
	}

	if (output_event->presented) {
		struct wyo_presentation_event event = {0};
		wyo_presentation_event_from_output(&event, output_event);
		struct wl_resource *resource = wl_resource_from_link(feedback->resources.next);
		if (wl_resource_get_version(resource) == 1 &&
				event.output->adaptive_sync_status == WYO_OUTPUT_ADAPTIVE_SYNC_ENABLED) {
			event.refresh = 0;
		}
		if (!feedback->zero_copy) {
			event.flags &= ~WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY;
		}
		wyo_presentation_feedback_send_presented(feedback, &event);
	}
	wyo_presentation_feedback_destroy(feedback);
}

static void feedback_handle_output_destroy(struct wl_listener *listener,
		void *data) {
	struct wyo_presentation_feedback *feedback =
		wl_container_of(listener, feedback, output_destroy);
	wyo_presentation_feedback_destroy(feedback);
}

static void presentation_surface_queued_on_output(struct wyo_surface *surface,
		struct wyo_output *output, bool zero_copy) {
	struct wyo_presentation_feedback *feedback =
		wyo_presentation_surface_sampled(surface);
	if (feedback == NULL) {
		return;
	}

	assert(feedback->output == NULL);
	feedback->output = output;
	feedback->zero_copy = zero_copy;

	feedback->output_commit.notify = feedback_handle_output_commit;
	wl_signal_add(&output->events.commit, &feedback->output_commit);
	feedback->output_present.notify = feedback_handle_output_present;
	wl_signal_add(&output->events.present, &feedback->output_present);
	feedback->output_destroy.notify = feedback_handle_output_destroy;
	wl_signal_add(&output->events.destroy, &feedback->output_destroy);
}

void wyo_presentation_surface_textured_on_output(struct wyo_surface *surface,
		struct wyo_output *output) {
	return presentation_surface_queued_on_output(surface, output, false);
}

void wyo_presentation_surface_scanned_out_on_output(struct wyo_surface *surface,
		struct wyo_output *output) {
	return presentation_surface_queued_on_output(surface, output, true);
}

#pragma GCC diagnostic pop

/* Box/region/addon/damage-ring utilities, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

static int wyo_box_max(int a, int b) {
	return a > b ? a : b;
}

static int wyo_box_min(int a, int b) {
	return a < b ? a : b;
}

void wyo_box_closest_point(const struct wlr_box *box, double x, double y,
		double *dest_x, double *dest_y) {
	// if box is empty, then it contains no points, so no closest point either
	if (wyo_box_empty(box)) {
		*dest_x = NAN;
		*dest_y = NAN;
		return;
	}

	// Note: the width and height of the box are exclusive; that is,
	// for a 100x100 box at (0,0), the point (99.9,99.9) is inside it
	// while the point (100,100) is outside it.
	//
	// In order to be consistent with e.g. wyo_box_contains_point(),
	// this function returns a point inside the bottom and right edges
	// of the box by at least 1/256 of a unit (pixel). 1/256 is
	// small enough to avoid a "dead zone" with high-resolution mice
	// but large enough to avoid rounding to zero in wl_fixed_from_double().

	// find the closest x point
	if (x < box->x) {
		*dest_x = box->x;
	} else if (x > box->x + box->width - 1/256.0) {
		*dest_x = box->x + box->width - 1/256.0;
	} else {
		*dest_x = x;
	}

	// find closest y point
	if (y < box->y) {
		*dest_y = box->y;
	} else if (y > box->y + box->height - 1/256.0) {
		*dest_y = box->y + box->height - 1/256.0;
	} else {
		*dest_y = y;
	}
}

bool wyo_box_empty(const struct wlr_box *box) {
	return box == NULL || box->width <= 0 || box->height <= 0;
}

bool wyo_box_intersection(struct wlr_box *dest, const struct wlr_box *box_a,
		const struct wlr_box *box_b) {
	bool a_empty = wyo_box_empty(box_a);
	bool b_empty = wyo_box_empty(box_b);

	if (a_empty || b_empty) {
		*dest = (struct wlr_box){0};
		return false;
	}

	int x1 = wyo_box_max(box_a->x, box_b->x);
	int y1 = wyo_box_max(box_a->y, box_b->y);
	int x2 = wyo_box_min(box_a->x + box_a->width, box_b->x + box_b->width);
	int y2 = wyo_box_min(box_a->y + box_a->height, box_b->y + box_b->height);

	dest->x = x1;
	dest->y = y1;
	dest->width = x2 - x1;
	dest->height = y2 - y1;

	if (wyo_box_empty(dest)) {
		*dest = (struct wlr_box){0};
		return false;
	}

	return true;
}

bool wyo_box_contains_point(const struct wlr_box *box, double x, double y) {
	if (wyo_box_empty(box)) {
		return false;
	} else {
		return x >= box->x && x < box->x + box->width &&
			y >= box->y && y < box->y + box->height;
	}
}

bool wyo_box_contains_box(const struct wlr_box *bigger, const struct wlr_box *smaller) {
	if (wyo_box_empty(bigger) || wyo_box_empty(smaller)) {
		return false;
	}

	return smaller->x >= bigger->x &&
		smaller->x + smaller->width <= bigger->x + bigger->width &&
		smaller->y >= bigger->y &&
		smaller->y + smaller->height <= bigger->y + bigger->height;
}

void wyo_box_transform(struct wlr_box *dest, const struct wlr_box *box,
		enum wl_output_transform transform, int width, int height) {
	struct wlr_box src = {0};
	if (box != NULL) {
		src = *box;
	}

	if (transform % 2 == 0) {
		dest->width = src.width;
		dest->height = src.height;
	} else {
		dest->width = src.height;
		dest->height = src.width;
	}

	switch (transform) {
	case WL_OUTPUT_TRANSFORM_NORMAL:
		dest->x = src.x;
		dest->y = src.y;
		break;
	case WL_OUTPUT_TRANSFORM_90:
		dest->x = height - src.y - src.height;
		dest->y = src.x;
		break;
	case WL_OUTPUT_TRANSFORM_180:
		dest->x = width - src.x - src.width;
		dest->y = height - src.y - src.height;
		break;
	case WL_OUTPUT_TRANSFORM_270:
		dest->x = src.y;
		dest->y = width - src.x - src.width;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED:
		dest->x = width - src.x - src.width;
		dest->y = src.y;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED_90:
		dest->x = src.y;
		dest->y = src.x;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED_180:
		dest->x = src.x;
		dest->y = height - src.y - src.height;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED_270:
		dest->x = height - src.y - src.height;
		dest->y = width - src.x - src.width;
		break;
	}
}

bool wyo_fbox_empty(const struct wlr_fbox *box) {
	return box == NULL || box->width <= 0 || box->height <= 0;
}

void wyo_fbox_transform(struct wlr_fbox *dest, const struct wlr_fbox *box,
		enum wl_output_transform transform, double width, double height) {
	struct wlr_fbox src = {0};
	if (box != NULL) {
		src = *box;
	}

	if (transform % 2 == 0) {
		dest->width = src.width;
		dest->height = src.height;
	} else {
		dest->width = src.height;
		dest->height = src.width;
	}

	switch (transform) {
	case WL_OUTPUT_TRANSFORM_NORMAL:
		dest->x = src.x;
		dest->y = src.y;
		break;
	case WL_OUTPUT_TRANSFORM_90:
		dest->x = height - src.y - src.height;
		dest->y = src.x;
		break;
	case WL_OUTPUT_TRANSFORM_180:
		dest->x = width - src.x - src.width;
		dest->y = height - src.y - src.height;
		break;
	case WL_OUTPUT_TRANSFORM_270:
		dest->x = src.y;
		dest->y = width - src.x - src.width;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED:
		dest->x = width - src.x - src.width;
		dest->y = src.y;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED_90:
		dest->x = src.y;
		dest->y = src.x;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED_180:
		dest->x = src.x;
		dest->y = height - src.y - src.height;
		break;
	case WL_OUTPUT_TRANSFORM_FLIPPED_270:
		dest->x = height - src.y - src.height;
		dest->y = width - src.x - src.width;
		break;
	}
}

#ifdef WLR_USE_UNSTABLE

bool wyo_box_equal(const struct wlr_box *a, const struct wlr_box *b) {
	if (wyo_box_empty(a)) {
		a = NULL;
	}
	if (wyo_box_empty(b)) {
		b = NULL;
	}

	if (a == NULL || b == NULL) {
		return a == b;
	}

	return a->x == b->x && a->y == b->y &&
		a->width == b->width && a->height == b->height;
}

bool wyo_fbox_equal(const struct wlr_fbox *a, const struct wlr_fbox *b) {
	if (wyo_fbox_empty(a)) {
		a = NULL;
	}
	if (wyo_fbox_empty(b)) {
		b = NULL;
	}

	if (a == NULL || b == NULL) {
		return a == b;
	}

	return a->x == b->x && a->y == b->y &&
		a->width == b->width && a->height == b->height;
}

#endif

void wyo_region_scale(pixman_region32_t *dst, const pixman_region32_t *src,
		float scale) {
	wyo_region_scale_xy(dst, src, scale, scale);
}

/* Scratch rects for region transforms: stack for the common small
 * case (damage regions are usually 1-4 rects), heap otherwise. */
#define WYO_REGION_STACK_RECTS 16

static pixman_box32_t *region_scratch(int nrects, pixman_box32_t *stack_buf) {
	if (nrects <= WYO_REGION_STACK_RECTS) {
		return stack_buf;
	}
	return malloc((size_t)nrects * sizeof(pixman_box32_t));
}

static void region_scratch_free(pixman_box32_t *rects, pixman_box32_t *stack_buf) {
	if (rects != stack_buf) {
		free(rects);
	}
}

void wyo_region_scale_xy(pixman_region32_t *dst, const pixman_region32_t *src,
		float scale_x, float scale_y) {
	if (scale_x == 1.0 && scale_y == 1.0) {
		pixman_region32_copy(dst, src);
		return;
	}

	int nrects;
	const pixman_box32_t *src_rects = pixman_region32_rectangles(src, &nrects);

	pixman_box32_t stack_rects[WYO_REGION_STACK_RECTS];
	pixman_box32_t *dst_rects = region_scratch(nrects, stack_rects);
	if (dst_rects == NULL) {
		return;
	}

	for (int i = 0; i < nrects; ++i) {
		dst_rects[i].x1 = floor(src_rects[i].x1 * scale_x);
		dst_rects[i].x2 = ceil(src_rects[i].x2 * scale_x);
		dst_rects[i].y1 = floor(src_rects[i].y1 * scale_y);
		dst_rects[i].y2 = ceil(src_rects[i].y2 * scale_y);
	}

	pixman_region32_fini(dst);
	pixman_region32_init_rects(dst, dst_rects, nrects);
	region_scratch_free(dst_rects, stack_rects);
}

void wyo_region_transform(pixman_region32_t *dst, const pixman_region32_t *src,
		enum wl_output_transform transform, int width, int height) {
	if (transform == WL_OUTPUT_TRANSFORM_NORMAL) {
		pixman_region32_copy(dst, src);
		return;
	}

	int nrects;
	const pixman_box32_t *src_rects = pixman_region32_rectangles(src, &nrects);

	pixman_box32_t stack_rects[WYO_REGION_STACK_RECTS];
	pixman_box32_t *dst_rects = region_scratch(nrects, stack_rects);
	if (dst_rects == NULL) {
		return;
	}

	for (int i = 0; i < nrects; ++i) {
		switch (transform) {
		case WL_OUTPUT_TRANSFORM_NORMAL:
			dst_rects[i].x1 = src_rects[i].x1;
			dst_rects[i].y1 = src_rects[i].y1;
			dst_rects[i].x2 = src_rects[i].x2;
			dst_rects[i].y2 = src_rects[i].y2;
			break;
		case WL_OUTPUT_TRANSFORM_90:
			dst_rects[i].x1 = height - src_rects[i].y2;
			dst_rects[i].y1 = src_rects[i].x1;
			dst_rects[i].x2 = height - src_rects[i].y1;
			dst_rects[i].y2 = src_rects[i].x2;
			break;
		case WL_OUTPUT_TRANSFORM_180:
			dst_rects[i].x1 = width - src_rects[i].x2;
			dst_rects[i].y1 = height - src_rects[i].y2;
			dst_rects[i].x2 = width - src_rects[i].x1;
			dst_rects[i].y2 = height - src_rects[i].y1;
			break;
		case WL_OUTPUT_TRANSFORM_270:
			dst_rects[i].x1 = src_rects[i].y1;
			dst_rects[i].y1 = width - src_rects[i].x2;
			dst_rects[i].x2 = src_rects[i].y2;
			dst_rects[i].y2 = width - src_rects[i].x1;
			break;
		case WL_OUTPUT_TRANSFORM_FLIPPED:
			dst_rects[i].x1 = width - src_rects[i].x2;
			dst_rects[i].y1 = src_rects[i].y1;
			dst_rects[i].x2 = width - src_rects[i].x1;
			dst_rects[i].y2 = src_rects[i].y2;
			break;
		case WL_OUTPUT_TRANSFORM_FLIPPED_90:
			dst_rects[i].x1 = src_rects[i].y1;
			dst_rects[i].y1 = src_rects[i].x1;
			dst_rects[i].x2 = src_rects[i].y2;
			dst_rects[i].y2 = src_rects[i].x2;
			break;
		case WL_OUTPUT_TRANSFORM_FLIPPED_180:
			dst_rects[i].x1 = src_rects[i].x1;
			dst_rects[i].y1 = height - src_rects[i].y2;
			dst_rects[i].x2 = src_rects[i].x2;
			dst_rects[i].y2 = height - src_rects[i].y1;
			break;
		case WL_OUTPUT_TRANSFORM_FLIPPED_270:
			dst_rects[i].x1 = height - src_rects[i].y2;
			dst_rects[i].y1 = width - src_rects[i].x2;
			dst_rects[i].x2 = height - src_rects[i].y1;
			dst_rects[i].y2 = width - src_rects[i].x1;
			break;
		}
	}

	pixman_region32_fini(dst);
	pixman_region32_init_rects(dst, dst_rects, nrects);
	region_scratch_free(dst_rects, stack_rects);
}

void wyo_region_expand(pixman_region32_t *dst, const pixman_region32_t *src,
		int distance) {
	assert(distance >= 0);

	if (distance == 0) {
		pixman_region32_copy(dst, src);
		return;
	}

	int nrects;
	const pixman_box32_t *src_rects = pixman_region32_rectangles(src, &nrects);

	pixman_box32_t stack_rects[WYO_REGION_STACK_RECTS];
	pixman_box32_t *dst_rects = region_scratch(nrects, stack_rects);
	if (dst_rects == NULL) {
		return;
	}

	for (int i = 0; i < nrects; ++i) {
		dst_rects[i].x1 = src_rects[i].x1 - distance;
		dst_rects[i].x2 = src_rects[i].x2 + distance;
		dst_rects[i].y1 = src_rects[i].y1 - distance;
		dst_rects[i].y2 = src_rects[i].y2 + distance;
	}

	pixman_region32_fini(dst);
	pixman_region32_init_rects(dst, dst_rects, nrects);
	region_scratch_free(dst_rects, stack_rects);
}

void wyo_region_rotated_bounds(pixman_region32_t *dst, const pixman_region32_t *src,
		float rotation, int ox, int oy) {
	if (rotation == 0) {
		pixman_region32_copy(dst, src);
		return;
	}

	int nrects;
	const pixman_box32_t *src_rects = pixman_region32_rectangles(src, &nrects);

	pixman_box32_t stack_rects[WYO_REGION_STACK_RECTS];
	pixman_box32_t *dst_rects = region_scratch(nrects, stack_rects);
	if (dst_rects == NULL) {
		return;
	}

	for (int i = 0; i < nrects; ++i) {
		double x1 = src_rects[i].x1 - ox;
		double y1 = src_rects[i].y1 - oy;
		double x2 = src_rects[i].x2 - ox;
		double y2 = src_rects[i].y2 - oy;

		double rx1 = x1 * cos(rotation) - y1 * sin(rotation);
		double ry1 = x1 * sin(rotation) + y1 * cos(rotation);

		double rx2 = x2 * cos(rotation) - y1 * sin(rotation);
		double ry2 = x2 * sin(rotation) + y1 * cos(rotation);

		double rx3 = x2 * cos(rotation) - y2 * sin(rotation);
		double ry3 = x2 * sin(rotation) + y2 * cos(rotation);

		double rx4 = x1 * cos(rotation) - y2 * sin(rotation);
		double ry4 = x1 * sin(rotation) + y2 * cos(rotation);

		x1 = fmin(fmin(rx1, rx2), fmin(rx3, rx4));
		y1 = fmin(fmin(ry1, ry2), fmin(ry3, ry4));
		x2 = fmax(fmax(rx1, rx2), fmax(rx3, rx4));
		y2 = fmax(fmax(ry1, ry2), fmax(ry3, ry4));

		dst_rects[i].x1 = floor(ox + x1);
		dst_rects[i].x2 = ceil(ox + x2);
		dst_rects[i].y1 = floor(oy + y1);
		dst_rects[i].y2 = ceil(oy + y2);
	}

	pixman_region32_fini(dst);
	pixman_region32_init_rects(dst, dst_rects, nrects);
	region_scratch_free(dst_rects, stack_rects);
}

static void region_confine(const pixman_region32_t *region, double x1, double y1, double x2,
		double y2, double *x2_out, double *y2_out, pixman_box32_t box) {
	double x_clamped = fmax(fmin(x2, box.x2 - 1), box.x1);
	double y_clamped = fmax(fmin(y2, box.y2 - 1), box.y1);

	// If the target coordinates are above box.{x,y}2 - 1, but less than
	// box.{x,y}2, then they are still within the box.
	if (floor(x_clamped) == floor(x2) && floor(y_clamped) == floor(y2)) {
		*x2_out = x2;
		*y2_out = y2;
		return;
	}

	double dx = x2 - x1;
	double dy = y2 - y1;

	// We use fabs to avoid negative zeroes and thus avoid a bug
	// with negative infinity.
	double delta = fmin(fabs(x_clamped - x1) / fabs(dx), fabs(y_clamped - y1) / fabs(dy));

	// We clamp it again due to precision errors.
	double x = fmax(fmin(delta * dx + x1, box.x2 - 1), box.x1);
	double y = fmax(fmin(delta * dy + y1, box.y2 - 1), box.y1);

	// Go one unit past the boundary to find an adjacent box.
	int x_ext = floor(x) + (dx == 0 ? 0 : dx > 0 ? 1 : -1);
	int y_ext = floor(y) + (dy == 0 ? 0 : dy > 0 ? 1 : -1);

	if (pixman_region32_contains_point(region, x_ext, y_ext, &box)) {
		return region_confine(region, x, y, x2, y2, x2_out, y2_out, box);
	} else if (dx == 0 || dy == 0) {
		*x2_out = x;
		*y2_out = y;
	} else {
		bool bordering_x = x == box.x1 || x == box.x2 - 1;
		bool bordering_y = y == box.y1 || y == box.y2 - 1;

		if (bordering_x == bordering_y) {
			double x2_potential, y2_potential;
			double tmp1, tmp2;
			region_confine(region, x, y, x, y2, &tmp1, &y2_potential, box);
			region_confine(region, x, y, x2, y, &x2_potential, &tmp2, box);
			if (fabs(x2_potential - x) > fabs(y2_potential - y)) {
				*x2_out = x2_potential;
				*y2_out = y;
			} else {
				*x2_out = x;
				*y2_out = y2_potential;
			}
		} else if (bordering_x) {
			return region_confine(region, x, y, x, y2, x2_out, y2_out, box);
		} else if (bordering_y) {
			return region_confine(region, x, y, x2, y, x2_out, y2_out, box);
		}
	}
}

bool wyo_region_confine(const pixman_region32_t *region, double x1, double y1, double x2,
		double y2, double *x2_out, double *y2_out) {
	pixman_box32_t box;
	if (pixman_region32_contains_point(region, floor(x1), floor(y1), &box)) {
		region_confine(region, x1, y1, x2, y2, x2_out, y2_out, box);
		return true;
	} else {
		return false;
	}
}

void wyo_addon_set_init(struct wlr_addon_set *set) {
	*set = (struct wlr_addon_set){0};
	wl_list_init(&set->addons);
}

void wyo_addon_set_finish(struct wlr_addon_set *set) {
	while (!wl_list_empty(&set->addons)) {
		struct wl_list *link = set->addons.next;
		struct wlr_addon *addon = wl_container_of(link, addon, link);
		const struct wlr_addon_interface *impl = addon->impl;
		addon->impl->destroy(addon);
		if (set->addons.next == link) {
			fprintf(stderr, "Dangling addon: %s", impl->name);
			abort();
		}
	}
}

void wyo_addon_init(struct wlr_addon *addon, struct wlr_addon_set *set,
		const void *owner, const struct wlr_addon_interface *impl) {
	assert(impl);
	*addon = (struct wlr_addon){
		.impl = impl,
		.owner = owner,
	};
	struct wlr_addon *iter;
	wl_list_for_each(iter, &set->addons, link) {
		if (iter->owner == addon->owner && iter->impl == addon->impl) {
			assert(0 && "Can't have two addons of the same type with the same owner");
		}
	}
	wl_list_insert(&set->addons, &addon->link);
}

void wyo_addon_finish(struct wlr_addon *addon) {
	wl_list_remove(&addon->link);
}

struct wlr_addon *wyo_addon_find(struct wlr_addon_set *set, const void *owner,
		const struct wlr_addon_interface *impl) {
	struct wlr_addon *addon;
	wl_list_for_each(addon, &set->addons, link) {
		if (addon->owner == owner && addon->impl == impl) {
			return addon;
		}
	}
	return NULL;
}

#define WLR_DAMAGE_RING_MAX_RECTS 20

void wyo_damage_ring_init(struct wlr_damage_ring *ring) {
	*ring = (struct wlr_damage_ring){ 0 };
	pixman_region32_init(&ring->current);
	wl_list_init(&ring->buffers);
}

static void buffer_destroy(struct wlr_damage_ring_buffer *entry) {
	wl_list_remove(&entry->destroy.link);
	wl_list_remove(&entry->link);
	pixman_region32_fini(&entry->damage);
	free(entry);
}

void wyo_damage_ring_finish(struct wlr_damage_ring *ring) {
	pixman_region32_fini(&ring->current);
	struct wlr_damage_ring_buffer *entry, *tmp_entry;
	wl_list_for_each_safe(entry, tmp_entry, &ring->buffers, link) {
		buffer_destroy(entry);
	}
}

void wyo_damage_ring_add(struct wlr_damage_ring *ring,
		const pixman_region32_t *damage) {
	pixman_region32_union(&ring->current, &ring->current, damage);
}

void wyo_damage_ring_add_box(struct wlr_damage_ring *ring,
		const struct wlr_box *box) {
	pixman_region32_union_rect(&ring->current,
		&ring->current, box->x, box->y,
		box->width, box->height);
}

void wyo_damage_ring_add_whole(struct wlr_damage_ring *ring) {
	int width = 0;
	int height = 0;

	struct wlr_damage_ring_buffer *entry;
	wl_list_for_each(entry, &ring->buffers, link) {
		width = width < entry->buffer->width ? entry->buffer->width : width;
		height = height < entry->buffer->height ? entry->buffer->height : height;
	}

	pixman_region32_union_rect(&ring->current,
		&ring->current, 0, 0, width, height);
}

static void entry_squash_damage(struct wlr_damage_ring_buffer *entry) {
	pixman_region32_t *prev;
	if (entry->link.prev == &entry->ring->buffers) {
		// this entry is the first in the list
		prev = &entry->ring->current;
	} else {
		struct wlr_damage_ring_buffer *last =
			wl_container_of(entry->link.prev, last, link);
		prev = &last->damage;
	}

	pixman_region32_union(prev, prev, &entry->damage);
}

static void buffer_handle_destroy(struct wl_listener *listener, void *data) {
	struct wlr_damage_ring_buffer *entry = wl_container_of(listener, entry, destroy);
	entry_squash_damage(entry);
	buffer_destroy(entry);
}

void wyo_damage_ring_rotate_buffer(struct wlr_damage_ring *ring,
		struct wlr_buffer *buffer, pixman_region32_t *damage) {
	pixman_region32_copy(damage, &ring->current);

	struct wlr_damage_ring_buffer *entry;
	wl_list_for_each(entry, &ring->buffers, link) {
		if (entry->buffer != buffer) {
			pixman_region32_union(damage, damage, &entry->damage);
			continue;
		}

		pixman_region32_intersect_rect(damage, damage, 0, 0, buffer->width, buffer->height);

		// Check the number of rectangles
		int n_rects = pixman_region32_n_rects(damage);
		if (n_rects > WLR_DAMAGE_RING_MAX_RECTS) {
			pixman_box32_t *extents = pixman_region32_extents(damage);
			pixman_region32_union_rect(damage, damage,
				extents->x1, extents->y1,
				extents->x2 - extents->x1,
				extents->y2 - extents->y1);
		}

		// rotate
		entry_squash_damage(entry);
		pixman_region32_copy(&entry->damage, &ring->current);
		pixman_region32_clear(&ring->current);

		wl_list_remove(&entry->link);
		wl_list_insert(&ring->buffers, &entry->link);
		return;
	}

	pixman_region32_clear(damage);
	pixman_region32_union_rect(damage, damage,
		0, 0, buffer->width, buffer->height);

	entry = calloc(1, sizeof(*entry));
	if (!entry) {
		return;
	}

	pixman_region32_init(&entry->damage);
	pixman_region32_copy(&entry->damage, &ring->current);
	pixman_region32_clear(&ring->current);

	wl_list_insert(&ring->buffers, &entry->link);
	entry->buffer = buffer;
	entry->ring = ring;

	entry->destroy.notify = buffer_handle_destroy;
	wl_signal_add(&buffer->events.destroy, &entry->destroy);
}

#pragma GCC diagnostic pop

/* Pixel formats, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

static const struct wlr_pixel_format_info pixel_format_info[] = {
	{
		.drm_format = DRM_FORMAT_XRGB8888,
		.bytes_per_block = 4,
	},
	{
		.drm_format = DRM_FORMAT_ARGB8888,
		.opaque_substitute = DRM_FORMAT_XRGB8888,
		.bytes_per_block = 4,
	},
	{
		.drm_format = DRM_FORMAT_XBGR8888,
		.bytes_per_block = 4,
	},
	{
		.drm_format = DRM_FORMAT_ABGR8888,
		.opaque_substitute = DRM_FORMAT_XBGR8888,
		.bytes_per_block = 4,
	},
	{
		.drm_format = DRM_FORMAT_RGBX8888,
		.bytes_per_block = 4,
	},
	{
		.drm_format = DRM_FORMAT_RGBA8888,
		.opaque_substitute = DRM_FORMAT_RGBX8888,
		.bytes_per_block = 4,
	},
	{
		.drm_format = DRM_FORMAT_BGRX8888,
		.bytes_per_block = 4,
	},
	{
		.drm_format = DRM_FORMAT_BGRA8888,
		.opaque_substitute = DRM_FORMAT_BGRX8888,
		.bytes_per_block = 4,
	},
	{
		.drm_format = DRM_FORMAT_R8,
		.bytes_per_block = 1,
	},
	{
		.drm_format = DRM_FORMAT_R16F,
		.bytes_per_block = 2,
	},
	{
		.drm_format = DRM_FORMAT_R32F,
		.bytes_per_block = 4,
	},
	{
		.drm_format = DRM_FORMAT_GR88,
		.bytes_per_block = 2,
	},
	{
		.drm_format = DRM_FORMAT_GR1616F,
		.bytes_per_block = 4,
	},
	{
		.drm_format = DRM_FORMAT_GR3232F,
		.bytes_per_block = 8,
	},
	{
		.drm_format = DRM_FORMAT_RGB888,
		.bytes_per_block = 3,
	},
	{
		.drm_format = DRM_FORMAT_BGR888,
		.bytes_per_block = 3,
	},
	{
		.drm_format = DRM_FORMAT_BGR161616,
		.bytes_per_block = 6,
	},
	{
		.drm_format = DRM_FORMAT_BGR161616F,
		.bytes_per_block = 6,
	},
	{
		.drm_format = DRM_FORMAT_BGR323232F,
		.bytes_per_block = 12,
	},
	{
		.drm_format = DRM_FORMAT_RGBX4444,
		.bytes_per_block = 2,
	},
	{
		.drm_format = DRM_FORMAT_RGBA4444,
		.opaque_substitute = DRM_FORMAT_RGBX4444,
		.bytes_per_block = 2,
	},
	{
		.drm_format = DRM_FORMAT_BGRX4444,
		.bytes_per_block = 2,
	},
	{
		.drm_format = DRM_FORMAT_BGRA4444,
		.opaque_substitute = DRM_FORMAT_BGRX4444,
		.bytes_per_block = 2,
	},
	{
		.drm_format = DRM_FORMAT_RGBX5551,
		.bytes_per_block = 2,
	},
	{
		.drm_format = DRM_FORMAT_RGBA5551,
		.opaque_substitute = DRM_FORMAT_RGBX5551,
		.bytes_per_block = 2,
	},
	{
		.drm_format = DRM_FORMAT_BGRX5551,
		.bytes_per_block = 2,
	},
	{
		.drm_format = DRM_FORMAT_BGRA5551,
		.opaque_substitute = DRM_FORMAT_BGRX5551,
		.bytes_per_block = 2,
	},
	{
		.drm_format = DRM_FORMAT_XRGB1555,
		.bytes_per_block = 2,
	},
	{
		.drm_format = DRM_FORMAT_ARGB1555,
		.opaque_substitute = DRM_FORMAT_XRGB1555,
		.bytes_per_block = 2,
	},
	{
		.drm_format = DRM_FORMAT_RGB565,
		.bytes_per_block = 2,
	},
	{
		.drm_format = DRM_FORMAT_BGR565,
		.bytes_per_block = 2,
	},
	{
		.drm_format = DRM_FORMAT_XRGB2101010,
		.bytes_per_block = 4,
	},
	{
		.drm_format = DRM_FORMAT_ARGB2101010,
		.opaque_substitute = DRM_FORMAT_XRGB2101010,
		.bytes_per_block = 4,
	},
	{
		.drm_format = DRM_FORMAT_XBGR2101010,
		.bytes_per_block = 4,
	},
	{
		.drm_format = DRM_FORMAT_ABGR2101010,
		.opaque_substitute = DRM_FORMAT_XBGR2101010,
		.bytes_per_block = 4,
	},
	{
		.drm_format = DRM_FORMAT_XBGR16161616F,
		.bytes_per_block = 8,
	},
	{
		.drm_format = DRM_FORMAT_ABGR16161616F,
		.opaque_substitute = DRM_FORMAT_XBGR16161616F,
		.bytes_per_block = 8,
	},
	{
		.drm_format = DRM_FORMAT_ABGR32323232F,
		.bytes_per_block = 16,
	},
	{
		.drm_format = DRM_FORMAT_XBGR16161616,
		.bytes_per_block = 8,
	},
	{
		.drm_format = DRM_FORMAT_ABGR16161616,
		.opaque_substitute = DRM_FORMAT_XBGR16161616,
		.bytes_per_block = 8,
	},
	{
		.drm_format = DRM_FORMAT_YVYU,
		.bytes_per_block = 4,
		.block_width = 2,
		.block_height = 1,
	},
	{
		.drm_format = DRM_FORMAT_VYUY,
		.bytes_per_block = 4,
		.block_width = 2,
		.block_height = 1,
	},
};

static const uint32_t opaque_pixel_formats[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_XBGR8888,
	DRM_FORMAT_RGBX8888,
	DRM_FORMAT_BGRX8888,
	DRM_FORMAT_R8,
	DRM_FORMAT_GR88,
	DRM_FORMAT_RGB888,
	DRM_FORMAT_BGR888,
	DRM_FORMAT_RGBX4444,
	DRM_FORMAT_BGRX4444,
	DRM_FORMAT_RGBX5551,
	DRM_FORMAT_BGRX5551,
	DRM_FORMAT_XRGB1555,
	DRM_FORMAT_RGB565,
	DRM_FORMAT_BGR565,
	DRM_FORMAT_XRGB2101010,
	DRM_FORMAT_XBGR2101010,
	DRM_FORMAT_XBGR16161616F,
	DRM_FORMAT_XBGR16161616,
	DRM_FORMAT_YVYU,
	DRM_FORMAT_VYUY,
	DRM_FORMAT_NV12,
	DRM_FORMAT_P010,
};

static const size_t pixel_format_info_size =
	sizeof(pixel_format_info) / sizeof(pixel_format_info[0]);

static const size_t opaque_pixel_formats_size =
	sizeof(opaque_pixel_formats) / sizeof(opaque_pixel_formats[0]);

const struct wlr_pixel_format_info *drm_get_pixel_format_info(uint32_t fmt) {
	for (size_t i = 0; i < pixel_format_info_size; ++i) {
		if (pixel_format_info[i].drm_format == fmt) {
			return &pixel_format_info[i];
		}
	}

	return NULL;
}

uint32_t convert_wl_shm_format_to_drm(enum wl_shm_format fmt) {
	switch (fmt) {
	case WL_SHM_FORMAT_XRGB8888:
		return DRM_FORMAT_XRGB8888;
	case WL_SHM_FORMAT_ARGB8888:
		return DRM_FORMAT_ARGB8888;
	default:
		return (uint32_t)fmt;
	}
}

enum wl_shm_format convert_drm_format_to_wl_shm(uint32_t fmt) {
	switch (fmt) {
	case DRM_FORMAT_XRGB8888:
		return WL_SHM_FORMAT_XRGB8888;
	case DRM_FORMAT_ARGB8888:
		return WL_SHM_FORMAT_ARGB8888;
	default:
		return (enum wl_shm_format)fmt;
	}
}

uint32_t pixel_format_info_pixels_per_block(const struct wlr_pixel_format_info *info) {
	uint32_t pixels = info->block_width * info->block_height;
	return pixels > 0 ? pixels : 1;
}

static int32_t div_round_up(int32_t dividend, int32_t divisor) {
	int32_t quotient = dividend / divisor;
	if (dividend % divisor != 0) {
		quotient++;
	}
	return quotient;
}

int32_t pixel_format_info_min_stride(const struct wlr_pixel_format_info *fmt, int32_t width) {
	int32_t pixels_per_block = (int32_t)pixel_format_info_pixels_per_block(fmt);
	int32_t bytes_per_block = (int32_t)fmt->bytes_per_block;
	if (width > INT32_MAX / bytes_per_block) {
		fprintf(stderr, "Invalid width %d (overflow)", width);
		return 0;
	}
	return div_round_up(width * bytes_per_block, pixels_per_block);
}

bool pixel_format_info_check_stride(const struct wlr_pixel_format_info *fmt,
		int32_t stride, int32_t width) {
	int32_t bytes_per_block = (int32_t)fmt->bytes_per_block;
	if (stride % bytes_per_block != 0) {
		fprintf(stderr, "Invalid stride %d (incompatible with %d "
			"bytes-per-block)", stride, bytes_per_block);
		return false;
	}

	int32_t min_stride = pixel_format_info_min_stride(fmt, width);
	if (min_stride <= 0) {
		return false;
	} else if (stride < min_stride) {
		fprintf(stderr, "Invalid stride %d (too small for %d "
			"bytes-per-block and width %d)", stride, bytes_per_block, width);
		return false;
	}

	return true;
}

bool pixel_format_has_alpha(uint32_t fmt) {
	for (size_t i = 0; i < opaque_pixel_formats_size; i++) {
		if (fmt == opaque_pixel_formats[i]) {
			return false;
		}
	}
	return true;
}

bool pixel_format_is_ycbcr(uint32_t format) {
	switch (format) {
	case DRM_FORMAT_AYUV:
	case DRM_FORMAT_NV12:
	case DRM_FORMAT_NV15:
	case DRM_FORMAT_NV16:
	case DRM_FORMAT_NV20:
	case DRM_FORMAT_NV21:
	case DRM_FORMAT_NV24:
	case DRM_FORMAT_NV30:
	case DRM_FORMAT_NV42:
	case DRM_FORMAT_NV61:
	case DRM_FORMAT_P010:
	case DRM_FORMAT_P012:
	case DRM_FORMAT_P016:
	case DRM_FORMAT_P030:
	case DRM_FORMAT_P210:
	case DRM_FORMAT_Q401:
	case DRM_FORMAT_Q410:
	case DRM_FORMAT_S010:
	case DRM_FORMAT_S012:
	case DRM_FORMAT_S016:
	case DRM_FORMAT_S210:
	case DRM_FORMAT_S212:
	case DRM_FORMAT_S216:
	case DRM_FORMAT_S410:
	case DRM_FORMAT_S412:
	case DRM_FORMAT_S416:
	case DRM_FORMAT_UYVY:
	case DRM_FORMAT_VUY101010:
	case DRM_FORMAT_VUY888:
	case DRM_FORMAT_VYUY:
	case DRM_FORMAT_X0L0:
	case DRM_FORMAT_X0L2:
	case DRM_FORMAT_XVYU12_16161616:
	case DRM_FORMAT_XVYU16161616:
	case DRM_FORMAT_XVYU2101010:
	case DRM_FORMAT_XYUV8888:
	case DRM_FORMAT_Y0L0:
	case DRM_FORMAT_Y0L2:
	case DRM_FORMAT_Y210:
	case DRM_FORMAT_Y212:
	case DRM_FORMAT_Y216:
	case DRM_FORMAT_Y410:
	case DRM_FORMAT_Y412:
	case DRM_FORMAT_Y416:
	case DRM_FORMAT_YUV410:
	case DRM_FORMAT_YUV411:
	case DRM_FORMAT_YUV420:
	case DRM_FORMAT_YUV420_10BIT:
	case DRM_FORMAT_YUV420_8BIT:
	case DRM_FORMAT_YUV422:
	case DRM_FORMAT_YUV444:
	case DRM_FORMAT_YUYV:
	case DRM_FORMAT_YVU410:
	case DRM_FORMAT_YVU411:
	case DRM_FORMAT_YVU420:
	case DRM_FORMAT_YVU422:
	case DRM_FORMAT_YVU444:
	case DRM_FORMAT_YVYU:
		return true;
	}
	return false;
}

#pragma GCC diagnostic pop

/* Buffer core, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

/* Bridge to wlroots-private pixel-format helper (removed with the renderer port). */

void wyo_buffer_init(struct wlr_buffer *buffer,
		const struct wlr_buffer_impl *impl, int width, int height) {
	assert(impl->destroy);
	if (impl->begin_data_ptr_access || impl->end_data_ptr_access) {
		assert(impl->begin_data_ptr_access && impl->end_data_ptr_access);
	}

	*buffer = (struct wlr_buffer){
		.impl = impl,
		.width = width,
		.height = height,
	};

	wl_signal_init(&buffer->events.destroy);
	wl_signal_init(&buffer->events.release);

	wyo_addon_set_init(&buffer->addons);
}

void wyo_buffer_finish(struct wlr_buffer *buffer) {
	wl_signal_emit_mutable(&buffer->events.destroy, NULL);
	wyo_addon_set_finish(&buffer->addons);

	assert(wl_list_empty(&buffer->events.destroy.listener_list));
	assert(wl_list_empty(&buffer->events.release.listener_list));
}

static void buffer_consider_destroy(struct wlr_buffer *buffer) {
	if (!buffer->dropped || buffer->n_locks > 0) {
		return;
	}

	assert(!buffer->accessing_data_ptr);

	buffer->impl->destroy(buffer);
}

void wyo_buffer_drop(struct wlr_buffer *buffer) {
	if (buffer == NULL) {
		return;
	}

	assert(!buffer->dropped);
	buffer->dropped = true;
	buffer_consider_destroy(buffer);
}

struct wlr_buffer *wyo_buffer_lock(struct wlr_buffer *buffer) {
	buffer->n_locks++;
	return buffer;
}

void wyo_buffer_unlock(struct wlr_buffer *buffer) {
	if (buffer == NULL) {
		return;
	}

	assert(buffer->n_locks > 0);
	buffer->n_locks--;

	if (buffer->n_locks == 0) {
		wl_signal_emit_mutable(&buffer->events.release, NULL);
	}

	buffer_consider_destroy(buffer);
}

bool wyo_buffer_get_dmabuf(struct wlr_buffer *buffer,
		struct wlr_dmabuf_attributes *attribs) {
	if (!buffer->impl->get_dmabuf) {
		return false;
	}
	return buffer->impl->get_dmabuf(buffer, attribs);
}

bool wyo_buffer_begin_data_ptr_access(struct wlr_buffer *buffer, uint32_t flags,
		void **data, uint32_t *format, size_t *stride) {
	assert(!buffer->accessing_data_ptr);
	if (!buffer->impl->begin_data_ptr_access) {
		return false;
	}
	if (!buffer->impl->begin_data_ptr_access(buffer, flags, data, format, stride)) {
		return false;
	}
	buffer->accessing_data_ptr = true;
	return true;
}

void wyo_buffer_end_data_ptr_access(struct wlr_buffer *buffer) {
	assert(buffer->accessing_data_ptr);
	buffer->impl->end_data_ptr_access(buffer);
	buffer->accessing_data_ptr = false;
}

bool wyo_buffer_get_shm(struct wlr_buffer *buffer,
		struct wlr_shm_attributes *attribs) {
	if (!buffer->impl->get_shm) {
		return false;
	}
	return buffer->impl->get_shm(buffer, attribs);
}

bool wyo_buffer_is_opaque(struct wlr_buffer *buffer) {
	void *data;
	uint32_t format = buffer_get_drm_format(buffer);
	size_t stride;

	if (format != DRM_FORMAT_INVALID) {
		// pass
	} else if (wyo_buffer_begin_data_ptr_access(buffer,
			WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format, &stride)) {
		bool opaque = false;
		if (buffer->width == 1 && buffer->height == 1 && format == DRM_FORMAT_ARGB8888) {
			// Special case for single-pixel-buffer-v1
			const uint8_t *argb8888 = data; // little-endian byte order
			opaque = argb8888[3] == 0xFF;
		}
		wyo_buffer_end_data_ptr_access(buffer);
		if (opaque) {
			return true;
		}
	} else {
		return false;
	}

	return !pixel_format_has_alpha(format);
}

uint32_t buffer_get_drm_format(struct wlr_buffer *buffer) {
	uint32_t format = DRM_FORMAT_INVALID;
	struct wlr_dmabuf_attributes dmabuf;
	struct wlr_shm_attributes shm;
	if (wyo_buffer_get_dmabuf(buffer, &dmabuf)) {
		format = dmabuf.format;
	} else if (wyo_buffer_get_shm(buffer, &shm)) {
		format = shm.format;
	}
	return format;
}

static const struct wlr_buffer_impl client_buffer_impl;

struct wlr_client_buffer *wyo_client_buffer_get(struct wlr_buffer *wlr_buffer) {
	if (wlr_buffer->impl != &client_buffer_impl) {
		return NULL;
	}
	struct wlr_client_buffer *buffer = wl_container_of(wlr_buffer, buffer, base);
	return buffer;
}

static struct wlr_client_buffer *client_buffer_from_buffer(
		struct wlr_buffer *buffer) {
	struct wlr_client_buffer *client_buffer = wyo_client_buffer_get(buffer);
	assert(client_buffer != NULL);
	return client_buffer;
}

static void client_buffer_destroy(struct wlr_buffer *buffer) {
	struct wlr_client_buffer *client_buffer = client_buffer_from_buffer(buffer);

	wyo_buffer_finish(buffer);

	wl_list_remove(&client_buffer->source_destroy.link);
	wl_list_remove(&client_buffer->renderer_destroy.link);
	wyo_texture_destroy(client_buffer->texture);
	free(client_buffer);
}

static bool client_buffer_get_dmabuf(struct wlr_buffer *buffer,
		struct wlr_dmabuf_attributes *attribs) {
	struct wlr_client_buffer *client_buffer = client_buffer_from_buffer(buffer);

	if (client_buffer->source == NULL) {
		return false;
	}

	return wyo_buffer_get_dmabuf(client_buffer->source, attribs);
}

static bool client_buffer_get_shm(struct wlr_buffer *buffer,
		struct wlr_shm_attributes *attribs) {
	struct wlr_client_buffer *client_buffer = client_buffer_from_buffer(buffer);

	if (client_buffer->source == NULL) {
		return false;
	}

	return wyo_buffer_get_shm(client_buffer->source, attribs);
}

static bool client_buffer_begin_data_ptr_access(struct wlr_buffer *buffer, uint32_t flags,
		void **data, uint32_t *format, size_t *stride) {
	struct wlr_client_buffer *client_buffer = client_buffer_from_buffer(buffer);

	if (client_buffer->source == NULL) {
		return false;
	}

	return wyo_buffer_begin_data_ptr_access(client_buffer->source, flags, data, format, stride);
}

static void client_buffer_end_data_ptr_access(struct wlr_buffer *buffer) {
	struct wlr_client_buffer *client_buffer = client_buffer_from_buffer(buffer);

	if (client_buffer->source == NULL) {
		return;
	}

	wyo_buffer_end_data_ptr_access(client_buffer->source);
}

static const struct wlr_buffer_impl client_buffer_impl = {
	.destroy = client_buffer_destroy,
	.get_dmabuf = client_buffer_get_dmabuf,
	.get_shm = client_buffer_get_shm,
	.begin_data_ptr_access = client_buffer_begin_data_ptr_access,
	.end_data_ptr_access = client_buffer_end_data_ptr_access,
};

static void client_buffer_handle_source_destroy(struct wl_listener *listener,
		void *data) {
	struct wlr_client_buffer *client_buffer =
		wl_container_of(listener, client_buffer, source_destroy);
	wl_list_remove(&client_buffer->source_destroy.link);
	wl_list_init(&client_buffer->source_destroy.link);
	client_buffer->source = NULL;
}

static void client_buffer_handle_renderer_destroy(struct wl_listener *listener,
		void *data) {
	struct wlr_client_buffer *client_buffer =
		wl_container_of(listener, client_buffer, renderer_destroy);
	wl_list_remove(&client_buffer->renderer_destroy.link);
	wl_list_init(&client_buffer->renderer_destroy.link);
	client_buffer->texture = NULL;
}

struct wlr_client_buffer *wyo_client_buffer_create(struct wlr_buffer *buffer,
		struct wlr_renderer *renderer) {
	struct wlr_texture *texture = wyo_texture_from_buffer(renderer, buffer);
	if (texture == NULL) {
		fprintf(stderr, "Failed to create texture");
		return NULL;
	}

	struct wlr_client_buffer *client_buffer = calloc(1, sizeof(*client_buffer));
	if (client_buffer == NULL) {
		wyo_texture_destroy(texture);
		return NULL;
	}
	wyo_buffer_init(&client_buffer->base, &client_buffer_impl,
		texture->width, texture->height);
	client_buffer->source = buffer;
	client_buffer->texture = texture;

	wl_signal_add(&buffer->events.destroy, &client_buffer->source_destroy);
	client_buffer->source_destroy.notify = client_buffer_handle_source_destroy;

	wl_signal_add(&texture->renderer->events.destroy, &client_buffer->renderer_destroy);
	client_buffer->renderer_destroy.notify = client_buffer_handle_renderer_destroy;

	// Ensure the buffer will be released before being destroyed
	wyo_buffer_lock(&client_buffer->base);
	wyo_buffer_drop(&client_buffer->base);

	return client_buffer;
}

bool wyo_client_buffer_apply_damage(struct wlr_client_buffer *client_buffer,
		struct wlr_buffer *next, const pixman_region32_t *damage) {
	if (client_buffer->base.n_locks - client_buffer->n_ignore_locks > 1) {
		// Someone else still has a reference to the buffer
		return false;
	}
	if (client_buffer->texture == NULL) {
		return false;
	}

	return wyo_texture_update_from_buffer(client_buffer->texture, next, damage);
}

static const struct wlr_buffer_impl dmabuf_buffer_impl;

static struct wlr_dmabuf_buffer *dmabuf_buffer_from_buffer(
		struct wlr_buffer *wlr_buffer) {
	assert(wlr_buffer->impl == &dmabuf_buffer_impl);
	struct wlr_dmabuf_buffer *buffer = wl_container_of(wlr_buffer, buffer, base);
	return buffer;
}

static void dmabuf_buffer_destroy(struct wlr_buffer *wlr_buffer) {
	struct wlr_dmabuf_buffer *buffer = dmabuf_buffer_from_buffer(wlr_buffer);
	wyo_buffer_finish(wlr_buffer);
	if (buffer->saved) {
		wyo_dmabuf_attributes_finish(&buffer->dmabuf);
	}
	free(buffer);
}

static bool dmabuf_buffer_get_dmabuf(struct wlr_buffer *wlr_buffer,
		struct wlr_dmabuf_attributes *dmabuf) {
	struct wlr_dmabuf_buffer *buffer = dmabuf_buffer_from_buffer(wlr_buffer);
	if (buffer->dmabuf.n_planes == 0) {
		return false;
	}
	*dmabuf = buffer->dmabuf;
	return true;
}

static const struct wlr_buffer_impl dmabuf_buffer_impl = {
	.destroy = dmabuf_buffer_destroy,
	.get_dmabuf = dmabuf_buffer_get_dmabuf,
};

struct wlr_dmabuf_buffer *dmabuf_buffer_create(
		struct wlr_dmabuf_attributes *dmabuf) {
	struct wlr_dmabuf_buffer *buffer = calloc(1, sizeof(*buffer));
	if (buffer == NULL) {
		return NULL;
	}
	wyo_buffer_init(&buffer->base, &dmabuf_buffer_impl,
		dmabuf->width, dmabuf->height);

	buffer->dmabuf = *dmabuf;

	return buffer;
}

bool dmabuf_buffer_drop(struct wlr_dmabuf_buffer *buffer) {
	bool ok = true;

	if (buffer->base.n_locks > 0) {
		struct wlr_dmabuf_attributes saved_dmabuf = {0};
		if (!wyo_dmabuf_attributes_copy(&saved_dmabuf, &buffer->dmabuf)) {
			fprintf(stderr, "Failed to save DMA-BUF");
			ok = false;
			buffer->dmabuf = (struct wlr_dmabuf_attributes){0};
		} else {
			buffer->dmabuf = saved_dmabuf;
			buffer->saved = true;
		}
	}

	wyo_buffer_drop(&buffer->base);
	return ok;
}

static const struct wlr_buffer_impl readonly_data_buffer_impl;

static struct wlr_readonly_data_buffer *readonly_data_buffer_from_buffer(
		struct wlr_buffer *wlr_buffer) {
	assert(wlr_buffer->impl == &readonly_data_buffer_impl);
	struct wlr_readonly_data_buffer *buffer = wl_container_of(wlr_buffer, buffer, base);
	return buffer;
}

static void readonly_data_buffer_destroy(struct wlr_buffer *wlr_buffer) {
	struct wlr_readonly_data_buffer *buffer =
		readonly_data_buffer_from_buffer(wlr_buffer);
	wyo_buffer_finish(wlr_buffer);
	free(buffer->saved_data);
	free(buffer);
}

static bool readonly_data_buffer_begin_data_ptr_access(struct wlr_buffer *wlr_buffer,
		uint32_t flags, void **data, uint32_t *format, size_t *stride) {
	struct wlr_readonly_data_buffer *buffer =
		readonly_data_buffer_from_buffer(wlr_buffer);
	if (buffer->data == NULL) {
		return false;
	}
	if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE) {
		return false;
	}
	*data = (void *)buffer->data;
	*format = buffer->format;
	*stride = buffer->stride;
	return true;
}

static void readonly_data_buffer_end_data_ptr_access(struct wlr_buffer *wlr_buffer) {
	// This space is intentionally left blank
}

static const struct wlr_buffer_impl readonly_data_buffer_impl = {
	.destroy = readonly_data_buffer_destroy,
	.begin_data_ptr_access = readonly_data_buffer_begin_data_ptr_access,
	.end_data_ptr_access = readonly_data_buffer_end_data_ptr_access,
};

struct wlr_readonly_data_buffer *readonly_data_buffer_create(uint32_t format,
		size_t stride, uint32_t width, uint32_t height, const void *data) {
	struct wlr_readonly_data_buffer *buffer = calloc(1, sizeof(*buffer));
	if (buffer == NULL) {
		return NULL;
	}
	wyo_buffer_init(&buffer->base, &readonly_data_buffer_impl, width, height);

	buffer->data = data;
	buffer->format = format;
	buffer->stride = stride;

	return buffer;
}

bool readonly_data_buffer_drop(struct wlr_readonly_data_buffer *buffer) {
	bool ok = true;

	if (buffer->base.n_locks > 0) {
		size_t size = buffer->stride * buffer->base.height;
		buffer->saved_data = malloc(size);
		if (buffer->saved_data == NULL) {
			fprintf(stderr, "Allocation failed");
			ok = false;
			buffer->data = NULL;
			// We can't destroy the buffer, or we risk use-after-free in the
			// consumers. We can't allow accesses to buffer->data anymore, so
			// set it to NULL and make subsequent begin_data_ptr_access()
			// calls fail.
		} else {
			memcpy(buffer->saved_data, buffer->data, size);
			buffer->data = buffer->saved_data;
		}
	}

	wyo_buffer_drop(&buffer->base);
	return ok;
}


/* struct wlr_buffer_resource_interface */
static struct wl_array buffer_resource_interfaces = {0};

void wyo_buffer_register_resource_interface(
		const struct wlr_buffer_resource_interface *iface) {
	assert(iface);
	assert(iface->is_instance);
	assert(iface->from_resource);

	const struct wlr_buffer_resource_interface **iface_ptr;
	wl_array_for_each(iface_ptr, &buffer_resource_interfaces) {
		if (*iface_ptr == iface) {
			fprintf(stderr, "wlr_resource_buffer_interface %s has already"
					"been registered", iface->name);
			return;
		}
	}

	iface_ptr = wl_array_add(&buffer_resource_interfaces, sizeof(iface));
	*iface_ptr = iface;
}

static const struct wlr_buffer_resource_interface *get_buffer_resource_iface(
		struct wl_resource *resource) {
	struct wlr_buffer_resource_interface **iface_ptr;
	wl_array_for_each(iface_ptr, &buffer_resource_interfaces) {
		if ((*iface_ptr)->is_instance(resource)) {
			return *iface_ptr;
		}
	}

	return NULL;
}

struct wlr_buffer *wyo_buffer_try_from_resource(struct wl_resource *resource) {
	if (strcmp(wl_resource_get_class(resource), wl_buffer_interface.name) != 0) {
		return NULL;
	}

	const struct wlr_buffer_resource_interface *iface =
			get_buffer_resource_iface(resource);
	if (!iface) {
		fprintf(stderr, "Unknown buffer type");
		return NULL;
	}

	struct wlr_buffer *buffer = iface->from_resource(resource);
	if (!buffer) {
		fprintf(stderr, "Failed to create %s buffer", iface->name);
		return NULL;
	}

	return wyo_buffer_lock(buffer);
}

#define SINGLE_PIXEL_MANAGER_VERSION 1

static void destroy_resource(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wl_buffer_interface wl_buffer_impl = {
	.destroy = destroy_resource,
};

static const struct wlr_buffer_impl buffer_impl;

static bool buffer_resource_is_instance(struct wl_resource *resource) {
	return wl_resource_instance_of(resource, &wl_buffer_interface,
		&wl_buffer_impl);
}

static struct wlr_single_pixel_buffer_v1 *single_pixel_buffer_v1_from_resource(
		struct wl_resource *resource) {
	assert(buffer_resource_is_instance(resource));
	return wl_resource_get_user_data(resource);
}

static struct wlr_buffer *buffer_from_resource(
		struct wl_resource *resource) {
	return &single_pixel_buffer_v1_from_resource(resource)->base;
}

static const struct wlr_buffer_resource_interface buffer_resource_interface = {
	.name = "single_pixel_buffer_v1",
	.is_instance = buffer_resource_is_instance,
	.from_resource = buffer_from_resource,
};

static void buffer_resource_destroy(struct wlr_buffer *wlr_buffer) {
	struct wlr_single_pixel_buffer_v1 *buffer =
		wl_container_of(wlr_buffer, buffer, base);
	wl_list_remove(&buffer->release.link);

	wyo_buffer_finish(wlr_buffer);

	if (buffer->resource != NULL) {
		wl_resource_set_user_data(buffer->resource, NULL);
	}
	free(buffer);
}

static bool buffer_begin_data_ptr_access(struct wlr_buffer *wlr_buffer,
		uint32_t flags, void **data, uint32_t *format, size_t *stride) {
	struct wlr_single_pixel_buffer_v1 *buffer =
		wl_container_of(wlr_buffer, buffer, base);
	if (flags & ~WLR_BUFFER_DATA_PTR_ACCESS_READ) {
		return false; // the buffer is read-only
	}
	*data = &buffer->argb8888;
	*format = DRM_FORMAT_ARGB8888;
	*stride = sizeof(buffer->argb8888);
	return true;
}

static void buffer_end_data_ptr_access(struct wlr_buffer *wlr_buffer) {
	// This space is intentionally left blank
}

static const struct wlr_buffer_impl buffer_impl = {
	.destroy = buffer_resource_destroy,
	.begin_data_ptr_access = buffer_begin_data_ptr_access,
	.end_data_ptr_access = buffer_end_data_ptr_access,
};

static void buffer_handle_resource_destroy(struct wl_resource *resource) {
	struct wlr_single_pixel_buffer_v1 *buffer = single_pixel_buffer_v1_from_resource(resource);
	buffer->resource = NULL;
	wyo_buffer_drop(&buffer->base);
}

static void buffer_handle_release(struct wl_listener *listener, void *data) {
	struct wlr_single_pixel_buffer_v1 *buffer = wl_container_of(listener, buffer, release);
	if (buffer->resource != NULL) {
		wl_buffer_send_release(buffer->resource);
	}
}

static void manager_handle_create_u32_rgba_buffer(struct wl_client *client,
		struct wl_resource *resource, uint32_t id, uint32_t r, uint32_t g,
		uint32_t b, uint32_t a) {
	struct wlr_single_pixel_buffer_v1 *buffer = calloc(1, sizeof(*buffer));
	if (buffer == NULL) {
		wl_client_post_no_memory(client);
		return;
	}

	buffer->resource = wl_resource_create(client, &wl_buffer_interface, 1, id);
	if (buffer->resource == NULL) {
		wl_client_post_no_memory(client);
		free(buffer);
		return;
	}

	wyo_buffer_init(&buffer->base, &buffer_impl, 1, 1);
	wl_resource_set_implementation(buffer->resource,
		&wl_buffer_impl, buffer, buffer_handle_resource_destroy);

	buffer->r = r;
	buffer->g = g;
	buffer->b = b;
	buffer->a = a;

	double f = (double)0xFF / 0xFFFFFFFF;
	buffer->argb8888[0] = (uint8_t)((double)buffer->b * f);
	buffer->argb8888[1] = (uint8_t)((double)buffer->g * f);
	buffer->argb8888[2] = (uint8_t)((double)buffer->r * f);
	buffer->argb8888[3] = (uint8_t)((double)buffer->a * f);

	buffer->release.notify = buffer_handle_release;
	wl_signal_add(&buffer->base.events.release, &buffer->release);
}

static const struct wp_single_pixel_buffer_manager_v1_interface manager_impl = {
	.destroy = destroy_resource,
	.create_u32_rgba_buffer = manager_handle_create_u32_rgba_buffer,
};

static void manager_bind(struct wl_client *client, void *data,
		uint32_t version, uint32_t id) {
	struct wl_resource *resource = wl_resource_create(client,
		&wp_single_pixel_buffer_manager_v1_interface, version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &manager_impl, NULL, NULL);
}

static void handle_display_destroy_sp(struct wl_listener *listener, void *data) {
	struct wlr_single_pixel_buffer_manager_v1 *manager =
		wl_container_of(listener, manager, display_destroy);
	wl_global_destroy(manager->global);
	free(manager);
}

struct wlr_single_pixel_buffer_manager_v1 *wlr_single_pixel_buffer_manager_v1_create(
		struct wl_display *display) {
	struct wlr_single_pixel_buffer_manager_v1 *manager = calloc(1, sizeof(*manager));
	if (manager == NULL) {
		return NULL;
	}

	manager->global = wl_global_create(display,
		&wp_single_pixel_buffer_manager_v1_interface,
		SINGLE_PIXEL_MANAGER_VERSION,
		NULL, manager_bind);
	if (manager->global == NULL) {
		free(manager);
		return NULL;
	}

	manager->display_destroy.notify = handle_display_destroy_sp;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	wyo_buffer_register_resource_interface(&buffer_resource_interface);

	return manager;
}

struct wlr_single_pixel_buffer_v1 *wyo_single_pixel_buffer_v1_try_from_buffer(
		struct wlr_buffer *buffer) {

	if (buffer->impl != &buffer_impl) {
		return NULL;
	}

	return wl_container_of(buffer,
		(struct wlr_single_pixel_buffer_v1 *)NULL, base);
}

#pragma GCC diagnostic pop

/* Matrix utilities, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

void wyo_matrix_identity(float mat[static 9]) {
	static const float identity[9] = {
		1.0f, 0.0f, 0.0f,
		0.0f, 1.0f, 0.0f,
		0.0f, 0.0f, 1.0f,
	};
	memcpy(mat, identity, sizeof(identity));
}

void wyo_matrix_multiply(float mat[static 9], const float a[static 9],
		const float b[static 9]) {
	float product[9];

	product[0] = a[0]*b[0] + a[1]*b[3] + a[2]*b[6];
	product[1] = a[0]*b[1] + a[1]*b[4] + a[2]*b[7];
	product[2] = a[0]*b[2] + a[1]*b[5] + a[2]*b[8];

	product[3] = a[3]*b[0] + a[4]*b[3] + a[5]*b[6];
	product[4] = a[3]*b[1] + a[4]*b[4] + a[5]*b[7];
	product[5] = a[3]*b[2] + a[4]*b[5] + a[5]*b[8];

	product[6] = a[6]*b[0] + a[7]*b[3] + a[8]*b[6];
	product[7] = a[6]*b[1] + a[7]*b[4] + a[8]*b[7];
	product[8] = a[6]*b[2] + a[7]*b[5] + a[8]*b[8];

	memcpy(mat, product, sizeof(product));
}

void wyo_matrix_translate(float mat[static 9], float x, float y) {
	float translate[9] = {
		1.0f, 0.0f, x,
		0.0f, 1.0f, y,
		0.0f, 0.0f, 1.0f,
	};
	wyo_matrix_multiply(mat, mat, translate);
}

void wyo_matrix_scale(float mat[static 9], float x, float y) {
	float scale[9] = {
		x,    0.0f, 0.0f,
		0.0f, y,    0.0f,
		0.0f, 0.0f, 1.0f,
	};
	wyo_matrix_multiply(mat, mat, scale);
}

static const float transforms[][9] = {
	[WL_OUTPUT_TRANSFORM_NORMAL] = {
		1.0f, 0.0f, 0.0f,
		0.0f, 1.0f, 0.0f,
		0.0f, 0.0f, 1.0f,
	},
	[WL_OUTPUT_TRANSFORM_90] = {
		0.0f, 1.0f, 0.0f,
		-1.0f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f,
	},
	[WL_OUTPUT_TRANSFORM_180] = {
		-1.0f, 0.0f, 0.0f,
		0.0f, -1.0f, 0.0f,
		0.0f, 0.0f, 1.0f,
	},
	[WL_OUTPUT_TRANSFORM_270] = {
		0.0f, -1.0f, 0.0f,
		1.0f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f,
	},
	[WL_OUTPUT_TRANSFORM_FLIPPED] = {
		-1.0f, 0.0f, 0.0f,
		0.0f, 1.0f, 0.0f,
		0.0f, 0.0f, 1.0f,
	},
	[WL_OUTPUT_TRANSFORM_FLIPPED_90] = {
		0.0f, 1.0f, 0.0f,
		1.0f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f,
	},
	[WL_OUTPUT_TRANSFORM_FLIPPED_180] = {
		1.0f, 0.0f, 0.0f,
		0.0f, -1.0f, 0.0f,
		0.0f, 0.0f, 1.0f,
	},
	[WL_OUTPUT_TRANSFORM_FLIPPED_270] = {
		0.0f, -1.0f, 0.0f,
		-1.0f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f,
	},
};

void wyo_matrix_transform(float mat[static 9],
		enum wl_output_transform transform) {
	wyo_matrix_multiply(mat, mat, transforms[transform]);
}

void matrix_projection(float mat[static 9], int width, int height,
		enum wl_output_transform transform) {
	memset(mat, 0, sizeof(*mat) * 9);

	const float *t = transforms[transform];
	float x = 2.0f / width;
	float y = 2.0f / height;

	// Rotation + reflection
	mat[0] = x * t[0];
	mat[1] = x * t[1];
	mat[3] = y * -t[3];
	mat[4] = y * -t[4];

	// Translation
	mat[2] = -copysign(1.0f, mat[0] + mat[1]);
	mat[5] = -copysign(1.0f, mat[3] + mat[4]);

	// Identity
	mat[8] = 1.0f;
}

void matrix_invert(float out[static 9], float m[static 9]) {
	float a = m[0], b = m[1], c = m[2], d = m[3], e = m[4], f = m[5], g = m[6], h = m[7], i = m[8];

	// See: https://en.wikipedia.org/wiki/Determinant
	float det = a*e*i + b*f*g + c*d*h - c*e*g - b*d*i - a*f*h;
	assert(det != 0);
	float inv_det = 1 / det;

	// See: https://en.wikipedia.org/wiki/Invertible_matrix#Inversion_of_3_%C3%97_3_matrices
	float result[] = {
		inv_det * (e*i - f*h),
		inv_det * -(b*i - c*h),
		inv_det * (b*f - c*e),
		inv_det * -(d*i - f*g),
		inv_det * (a*i - c*g),
		inv_det * -(a*f - c*d),
		inv_det * (d*h - e*g),
		inv_det * -(a*h - b*g),
		inv_det * (a*e - b*d),
	};
	memcpy(out, result, sizeof(result));
}

#pragma GCC diagnostic pop

/* Renderer core, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

bool wyo_env_parse_bool_common(const char *option) {
	const char *env = getenv(option);
	if (env) {
		fprintf(stderr, "Loading %s option: %s", option, env);
	}

	if (!env || strcmp(env, "0") == 0) {
		return false;
	} else if (strcmp(env, "1") == 0) {
		return true;
	}

	fprintf(stderr, "Unknown %s option: %s", option, env);
	return false;
}

size_t wyo_env_parse_switch_common(const char *option, const char **switches) {
	const char *env = getenv(option);
	if (env) {
		fprintf(stderr, "Loading %s option: %s", option, env);
	} else {
		return 0;
	}

	for (ssize_t i = 0; switches[i]; i++) {
		if (strcmp(env, switches[i]) == 0) {
			return i;
		}
	}

	fprintf(stderr, "Unknown %s option: %s", option, env);
	return 0;
}

void wyo_drm_format_finish(struct wlr_drm_format *format) {
	if (!format) {
		return;
	}

	free(format->modifiers);
}

void wyo_drm_format_set_finish(struct wlr_drm_format_set *set) {
	for (size_t i = 0; i < set->len; ++i) {
		wyo_drm_format_finish(&set->formats[i]);
	}
	free(set->formats);

	set->len = 0;
	set->capacity = 0;
	set->formats = NULL;
}

static struct wlr_drm_format *format_set_get(const struct wlr_drm_format_set *set,
		uint32_t format) {
	for (size_t i = 0; i < set->len; ++i) {
		if (set->formats[i].format == format) {
			return &set->formats[i];
		}
	}

	return NULL;
}

const struct wlr_drm_format *wyo_drm_format_set_get(
		const struct wlr_drm_format_set *set, uint32_t format) {
	return format_set_get(set, format);
}

bool wyo_drm_format_set_has(const struct wlr_drm_format_set *set,
		uint32_t format, uint64_t modifier) {
	const struct wlr_drm_format *fmt = wyo_drm_format_set_get(set, format);
	if (!fmt) {
		return false;
	}
	return wyo_drm_format_has(fmt, modifier);
}

bool wyo_drm_format_set_add(struct wlr_drm_format_set *set, uint32_t format,
		uint64_t modifier) {
	assert(format != DRM_FORMAT_INVALID);

	struct wlr_drm_format *existing = format_set_get(set, format);
	if (existing) {
		return wyo_drm_format_add(existing, modifier);
	}

	struct wlr_drm_format fmt;
	wyo_drm_format_init(&fmt, format);
	if (!wyo_drm_format_add(&fmt, modifier)) {
		wyo_drm_format_finish(&fmt);
		return false;
	}

	if (set->len == set->capacity) {
		size_t capacity = set->capacity ? set->capacity * 2 : 4;

		struct wlr_drm_format *fmts = realloc(set->formats, sizeof(*fmts) * capacity);
		if (!fmts) {
			fprintf(stderr, "Allocation failed");
			wyo_drm_format_finish(&fmt);
			return false;
		}

		set->capacity = capacity;
		set->formats = fmts;
	}

	set->formats[set->len++] = fmt;
	return true;
}

bool wyo_drm_format_set_remove(struct wlr_drm_format_set *set, uint32_t format,
		uint64_t modifier) {
	struct wlr_drm_format *fmt = format_set_get(set, format);
	if (fmt == NULL) {
		return false;
	}

	for (size_t idx = 0; idx < fmt->len; idx++) {
		if (fmt->modifiers[idx] == modifier) {
			memmove(&fmt->modifiers[idx], &fmt->modifiers[idx+1], (fmt->len - idx - 1) * sizeof(fmt->modifiers[0]));
			fmt->len--;
			return true;
		}
	}
	return false;
}

void wyo_drm_format_init(struct wlr_drm_format *fmt, uint32_t format) {
	*fmt = (struct wlr_drm_format){
		.format = format,
	};
}

bool wyo_drm_format_has(const struct wlr_drm_format *fmt, uint64_t modifier) {
	for (size_t i = 0; i < fmt->len; ++i) {
		if (fmt->modifiers[i] == modifier) {
			return true;
		}
	}
	return false;
}

bool wyo_drm_format_add(struct wlr_drm_format *fmt, uint64_t modifier) {
	if (wyo_drm_format_has(fmt, modifier)) {
		return true;
	}

	if (fmt->len == fmt->capacity) {
		size_t capacity = fmt->capacity ? fmt->capacity * 2 : 4;

		uint64_t *new_modifiers = realloc(fmt->modifiers, sizeof(*fmt->modifiers) * capacity);
		if (!new_modifiers) {
			fprintf(stderr, "Allocation failed");
			return false;
		}

		fmt->capacity = capacity;
		fmt->modifiers = new_modifiers;
	}

	fmt->modifiers[fmt->len++] = modifier;
	return true;
}

bool wyo_drm_format_copy(struct wlr_drm_format *dst, const struct wlr_drm_format *src) {
	assert(src->len <= src->capacity);

	uint64_t *modifiers = malloc(sizeof(*modifiers) * src->len);
	if (!modifiers) {
		return false;
	}

	memcpy(modifiers, src->modifiers, sizeof(*modifiers) * src->len);

	wyo_drm_format_finish(dst);
	dst->capacity = src->len;
	dst->len = src->len;
	dst->format = src->format;
	dst->modifiers = modifiers;
	return true;
}

bool wyo_drm_format_set_copy(struct wlr_drm_format_set *dst, const struct wlr_drm_format_set *src) {
	struct wlr_drm_format *formats = malloc(src->len * sizeof(formats[0]));
	if (formats == NULL) {
		return false;
	}

	struct wlr_drm_format_set out = {
		.len = 0,
		.capacity = src->len,
		.formats = formats,
	};

	size_t i;
	for (i = 0; i < src->len; i++) {
		out.formats[out.len] = (struct wlr_drm_format){0};
		if (!wyo_drm_format_copy(&out.formats[out.len], &src->formats[i])) {
			wyo_drm_format_set_finish(&out);
			return false;
		}

		out.len++;
	}

	*dst = out;

	return true;
}

bool wyo_drm_format_intersect(struct wlr_drm_format *dst,
		const struct wlr_drm_format *a, const struct wlr_drm_format *b) {
	assert(a->format == b->format);

	size_t capacity = a->len < b->len ? a->len : b->len;
	uint64_t *modifiers = malloc(sizeof(*modifiers) * capacity);
	if (!modifiers) {
		return false;
	}

	struct wlr_drm_format fmt = {
		.capacity = capacity,
		.len = 0,
		.modifiers = modifiers,
		.format = a->format,
	};

	for (size_t i = 0; i < a->len; i++) {
		for (size_t j = 0; j < b->len; j++) {
			if (a->modifiers[i] == b->modifiers[j]) {
				assert(fmt.len < fmt.capacity);
				fmt.modifiers[fmt.len++] = a->modifiers[i];
				break;
			}
		}
	}

	wyo_drm_format_finish(dst);
	*dst = fmt;
	return true;
}

bool wyo_drm_format_set_intersect(struct wlr_drm_format_set *dst,
		const struct wlr_drm_format_set *a, const struct wlr_drm_format_set *b) {
	struct wlr_drm_format_set out = {0};
	out.capacity = a->len < b->len ? a->len : b->len;
	out.formats = malloc(sizeof(*out.formats) * out.capacity);
	if (out.formats == NULL) {
		fprintf(stderr, "Allocation failed");
		return false;
	}

	for (size_t i = 0; i < a->len; i++) {
		for (size_t j = 0; j < b->len; j++) {
			if (a->formats[i].format == b->formats[j].format) {
				// When the two formats have no common modifier, keep
				// intersecting the rest of the formats: they may be compatible
				// with each other
				out.formats[out.len] = (struct wlr_drm_format){0};
				if (!wyo_drm_format_intersect(&out.formats[out.len],
						&a->formats[i], &b->formats[j])) {
					wyo_drm_format_set_finish(&out);
					return false;
				}

				if (out.formats[out.len].len == 0) {
					wyo_drm_format_finish(&out.formats[out.len]);
				} else {
					out.len++;
				}

				break;
			}
		}
	}

	if (out.len == 0) {
		wyo_drm_format_set_finish(&out);
		return false;
	}

	wyo_drm_format_set_finish(dst);
	*dst = out;
	return true;
}

static bool drm_format_set_extend(struct wlr_drm_format_set *dst,
		const struct wlr_drm_format_set *src) {
	for (size_t i = 0; i < src->len; i++) {
		struct wlr_drm_format *format = &src->formats[i];
		for (size_t j = 0; j < format->len; j++) {
			if (!wyo_drm_format_set_add(dst, format->format, format->modifiers[j])) {
				fprintf(stderr, "Adding format/modifier to set failed");
				return false;
			}
		}
	}

	return true;
}

bool wyo_drm_format_set_union(struct wlr_drm_format_set *dst,
		const struct wlr_drm_format_set *a, const struct wlr_drm_format_set *b) {
	struct wlr_drm_format_set out = {0};
	out.capacity = a->len + b->len;
	out.formats = malloc(sizeof(*out.formats) * out.capacity);
	if (out.formats == NULL) {
		fprintf(stderr, "Allocation failed");
		return false;
	}

	// Add both a and b sets into out
	if (!drm_format_set_extend(&out, a) ||
		!drm_format_set_extend(&out, b)) {
		wyo_drm_format_set_finish(&out);
		return false;
	}

	wyo_drm_format_set_finish(dst);
	*dst = out;

	return true;
}

// See H.273 ColourPrimaries

static const struct wlr_color_primaries COLOR_PRIMARIES_SRGB = { // code point 1
	.red = { 0.640, 0.330 },
	.green = { 0.300, 0.600 },
	.blue = { 0.150, 0.060 },
	.white = { 0.3127, 0.3290 },
};

static const struct wlr_color_primaries COLOR_PRIMARIES_BT2020 = { // code point 9
	.red = { 0.708, 0.292 },
	.green = { 0.170, 0.797 },
	.blue = { 0.131, 0.046 },
	.white = { 0.3127, 0.3290 },
};

void wyo_color_transform_init(struct wlr_color_transform *tr, enum wlr_color_transform_type type) {
	*tr = (struct wlr_color_transform){
		.type = type,
		.ref_count = 1,
	};
	wyo_addon_set_init(&tr->addons);
}

struct wlr_color_transform *wyo_color_transform_init_linear_to_inverse_eotf(
		enum wlr_color_transfer_function tf) {
	struct wlr_color_transform_inverse_eotf *tx = calloc(1, sizeof(*tx));
	if (!tx) {
		return NULL;
	}
	wyo_color_transform_init(&tx->base, COLOR_TRANSFORM_INVERSE_EOTF);
	tx->tf = tf;
	return &tx->base;
}

struct wlr_color_transform *wyo_color_transform_init_lut_3x1d(size_t dim,
		const uint16_t *r, const uint16_t *g, const uint16_t *b) {
	uint16_t *lut_3x1d = malloc(3 * dim * sizeof(lut_3x1d[0]));
	if (lut_3x1d == NULL) {
		return NULL;
	}

	memcpy(&lut_3x1d[0 * dim], r, dim * sizeof(lut_3x1d[0]));
	memcpy(&lut_3x1d[1 * dim], g, dim * sizeof(lut_3x1d[0]));
	memcpy(&lut_3x1d[2 * dim], b, dim * sizeof(lut_3x1d[0]));

	struct wlr_color_transform_lut_3x1d *tx = calloc(1, sizeof(*tx));
	if (!tx) {
		free(lut_3x1d);
		return NULL;
	}
	wyo_color_transform_init(&tx->base, COLOR_TRANSFORM_LUT_3X1D);
	tx->lut_3x1d = lut_3x1d;
	tx->dim = dim;
	return &tx->base;
}

struct wlr_color_transform *wyo_color_transform_init_matrix(const float matrix[static 9]) {
	struct wlr_color_transform_matrix *tx = calloc(1, sizeof(*tx));
	if (!tx) {
		return NULL;
	}
	wyo_color_transform_init(&tx->base, COLOR_TRANSFORM_MATRIX);
	memcpy(tx->matrix, matrix, sizeof(tx->matrix));
	return &tx->base;
}

struct wlr_color_transform *wyo_color_transform_init_pipeline(
		struct wlr_color_transform **transforms, size_t len) {
	assert(len > 0);

	struct wlr_color_transform **copy = calloc(len, sizeof(copy[0]));
	if (copy == NULL) {
		return NULL;
	}

	struct wlr_color_transform_pipeline *tx = calloc(1, sizeof(*tx));
	if (!tx) {
		free(copy);
		return NULL;
	}
	wyo_color_transform_init(&tx->base, COLOR_TRANSFORM_PIPELINE);

	for (size_t i = 0; i < len; i++) {
		assert(transforms[i] != NULL);
		copy[i] = wyo_color_transform_ref(transforms[i]);
	}

	tx->transforms = copy;
	tx->len = len;

	return &tx->base;
}

static void color_transform_destroy(struct wlr_color_transform *tr) {
	switch (tr->type) {
	case COLOR_TRANSFORM_INVERSE_EOTF:
	case COLOR_TRANSFORM_MATRIX:
		break;
	case COLOR_TRANSFORM_LCMS2:
		color_transform_lcms2_finish(color_transform_lcms2_from_base(tr));
		break;
	case COLOR_TRANSFORM_LUT_3X1D:;
		struct wlr_color_transform_lut_3x1d *lut_3x1d = color_transform_lut_3x1d_from_base(tr);
		free(lut_3x1d->lut_3x1d);
		break;
	case COLOR_TRANSFORM_PIPELINE:;
		struct wlr_color_transform_pipeline *pipeline =
			wl_container_of(tr, pipeline, base);
		for (size_t i = 0; i < pipeline->len; i++) {
			wyo_color_transform_unref(pipeline->transforms[i]);
		}
		free(pipeline->transforms);
		break;
	}
	wyo_addon_set_finish(&tr->addons);
	free(tr);
}

struct wlr_color_transform *wyo_color_transform_ref(struct wlr_color_transform *tr) {
	tr->ref_count += 1;
	return tr;
}

void wyo_color_transform_unref(struct wlr_color_transform *tr) {
	if (!tr) {
		return;
	}
	assert(tr->ref_count > 0);
	tr->ref_count -= 1;
	if (tr->ref_count == 0) {
		color_transform_destroy(tr);
	}
}

struct wlr_color_transform_inverse_eotf *wlr_color_transform_inverse_eotf_from_base(
		struct wlr_color_transform *tr) {
	assert(tr->type == COLOR_TRANSFORM_INVERSE_EOTF);
	struct wlr_color_transform_inverse_eotf *inverse_eotf = wl_container_of(tr, inverse_eotf, base);
	return inverse_eotf;
}

struct wlr_color_transform_lut_3x1d *color_transform_lut_3x1d_from_base(
		struct wlr_color_transform *tr) {
	assert(tr->type == COLOR_TRANSFORM_LUT_3X1D);
	struct wlr_color_transform_lut_3x1d *lut_3x1d = wl_container_of(tr, lut_3x1d, base);
	return lut_3x1d;
}

static float srgb_eval_inverse_eotf(float x) {
	// See https://www.w3.org/Graphics/Color/srgb
	if (x <= 0.0031308) {
		return 12.92 * x;
	} else {
		return 1.055 * powf(x, 1.0 / 2.4) - 0.055;
	}
}

static float st2084_pq_eval_inverse_eotf(float x) {
	// H.273 TransferCharacteristics code point 16
	float c1 = 0.8359375;
	float c2 = 18.8515625;
	float c3 = 18.6875;
	float m = 78.84375;
	float n = 0.1593017578125;
	if (x < 0) {
		x = 0;
	}
	if (x > 1) {
		x = 1;
	}
	float pow_n = powf(x, n);
	return powf((c1 + c2 * pow_n) / (1 + c3 * pow_n), m);
}

static float bt1886_eval_inverse_eotf(float x) {
	float lb = powf(0.0001, 1.0 / 2.4);
	float lw = powf(1.0, 1.0 / 2.4);
	float a  = powf(lw - lb, 2.4);
	float b  = lb / (lw - lb);
	return powf(x / a, 1.0 / 2.4) - b;
}

static float transfer_function_eval_inverse_eotf(
		enum wlr_color_transfer_function tf, float x) {
	switch (tf) {
	case WLR_COLOR_TRANSFER_FUNCTION_SRGB:
		return srgb_eval_inverse_eotf(x);
	case WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ:
		return st2084_pq_eval_inverse_eotf(x);
	case WLR_COLOR_TRANSFER_FUNCTION_EXT_LINEAR:
		return x;
	case WLR_COLOR_TRANSFER_FUNCTION_GAMMA22:
		return powf(x, 1.0 / 2.2);
	case WLR_COLOR_TRANSFER_FUNCTION_BT1886:
		return bt1886_eval_inverse_eotf(x);
	}
	abort(); // unreachable
}

static void color_transform_inverse_eotf_eval(
		struct wlr_color_transform_inverse_eotf *tr,
		float out[static 3], const float in[static 3]) {
	for (size_t i = 0; i < 3; i++) {
		out[i] = transfer_function_eval_inverse_eotf(tr->tf, in[i]);
	}
}

static float lut_1d_get(const uint16_t *lut, size_t len, size_t i) {
	if (i >= len) {
		i = len - 1;
	}
	return (float) lut[i] / UINT16_MAX;
}

static float lut_1d_eval(const uint16_t *lut, size_t len, float x) {
	double pos = x * (len - 1);
	double int_part;
	double frac_part = modf(pos, &int_part);
	size_t i = (size_t) int_part;
	double a = lut_1d_get(lut, len, i);
	double b = lut_1d_get(lut, len, i + 1);
	return a * (1 - frac_part) + b * frac_part;
}

static void color_transform_lut_3x1d_eval(struct wlr_color_transform_lut_3x1d *tr,
		float out[static 3], const float in[static 3]) {
	for (size_t i = 0; i < 3; i++) {
		out[i] = lut_1d_eval(&tr->lut_3x1d[tr->dim * i], tr->dim, in[i]);
	}
}

static void multiply_matrix_vector(float out[static 3], float m[static 9], const float v[static 3]);

void wyo_color_transform_eval(struct wlr_color_transform *tr,
		float out[static 3], const float in[static 3]) {
	switch (tr->type) {
	case COLOR_TRANSFORM_INVERSE_EOTF:
		color_transform_inverse_eotf_eval(wlr_color_transform_inverse_eotf_from_base(tr), out, in);
		break;
	case COLOR_TRANSFORM_LCMS2:
		color_transform_lcms2_eval(color_transform_lcms2_from_base(tr), out, in);
		break;
	case COLOR_TRANSFORM_LUT_3X1D:
		color_transform_lut_3x1d_eval(color_transform_lut_3x1d_from_base(tr), out, in);
		break;
	case COLOR_TRANSFORM_MATRIX:;
		struct wlr_color_transform_matrix *matrix = wl_container_of(tr, matrix, base);
		multiply_matrix_vector(out, matrix->matrix, in);
		break;
	case COLOR_TRANSFORM_PIPELINE:;
		struct wlr_color_transform_pipeline *pipeline =
			wl_container_of(tr, pipeline, base);
		float color[3];
		memcpy(color, in, sizeof(color));
		for (size_t i = 0; i < pipeline->len; i++) {
			wyo_color_transform_eval(pipeline->transforms[i], color, color);
		}
		memcpy(out, color, sizeof(color));
		break;
	}
}

static size_t color_transform_compose_collect(struct wlr_color_transform **out,
		size_t out_capacity, struct wlr_color_transform **transforms, size_t len) {
	size_t count = 0;
	for (size_t i = 0; i < len; i++) {
		struct wlr_color_transform *transform = transforms[i];
		if (transform == NULL) {
			continue;
		}

		if (transform->type == COLOR_TRANSFORM_PIPELINE) {
			struct wlr_color_transform_pipeline *pipeline = wl_container_of(transform,
				pipeline, base);
			count += color_transform_compose_collect(out, out_capacity,
				pipeline->transforms, pipeline->len);
		} else {
			if (out_capacity > 0) {
				*out = wyo_color_transform_ref(transform);
				out++;
				out_capacity--;
			}
			count++;
		}
	}
	return count;
}

bool color_transform_compose(struct wlr_color_transform **result,
		struct wlr_color_transform **transforms, size_t len) {
	// The normalized form has the following properties :
	// - No NULL transform in a pipeline
	// - No pipeline of length 1
	// - No nested pipelines
	bool status = false;

	size_t result_len = color_transform_compose_collect(NULL, 0, transforms, len);
	if (result_len == 0) {
		*result = NULL;
		return true;
	}

	struct wlr_color_transform **result_transforms = calloc(result_len,
		sizeof(result_transforms[0]));
	if (result_transforms == NULL) {
		return false;
	}
	color_transform_compose_collect(result_transforms, result_len, transforms, len);

	if (result_len == 1) {
		*result = wyo_color_transform_ref(result_transforms[0]);
	} else {
		*result = wyo_color_transform_init_pipeline(result_transforms, result_len);
		if (*result == NULL) {
			goto cleanup_transforms;
		}
	}
	status = true;

cleanup_transforms:
	for (size_t i = 0; i < result_len; i++) {
		wyo_color_transform_unref(result_transforms[i]);
	}
	free(result_transforms);
	return status;
}

void wyo_color_primaries_from_named(struct wlr_color_primaries *out,
		enum wlr_color_named_primaries named) {
	switch (named) {
	case WLR_COLOR_NAMED_PRIMARIES_SRGB:
		*out = COLOR_PRIMARIES_SRGB;
		return;
	case WLR_COLOR_NAMED_PRIMARIES_BT2020:
		*out = COLOR_PRIMARIES_BT2020;
		return;
	}
	// 0/unset or invalid: fall back to sRGB rather than aborting.
	*out = COLOR_PRIMARIES_SRGB;
}

static void multiply_matrix_vector(float out[static 3], float m[static 9], const float v[static 3]) {
	float result[3] = {
		m[0] * v[0] + m[1] * v[1] + m[2] * v[2],
		m[3] * v[0] + m[4] * v[1] + m[5] * v[2],
		m[6] * v[0] + m[7] * v[1] + m[8] * v[2],
	};
	memcpy(out, result, sizeof(result));
}

static void xy_to_xyz(float out[static 3], struct wlr_color_cie1931_xy src) {
	if (src.y == 0) {
		out[0] = out[1] = out[2] = 0;
		return;
	}

	out[0] = src.x / src.y;
	out[1] = 1;
	out[2] = (1 - src.x - src.y) / src.y;
}

void wyo_color_primaries_to_xyz(const struct wlr_color_primaries *primaries, float matrix[static 9]) {
	// See: http://www.brucelindbloom.com/index.html?Eqn_RGB_XYZ_Matrix.html

	float r[3], g[3], b[3], w[3];
	xy_to_xyz(r, primaries->red);
	xy_to_xyz(g, primaries->green);
	xy_to_xyz(b, primaries->blue);
	xy_to_xyz(w, primaries->white);

	float xyz_matrix[9] = {
		r[0], g[0], b[0],
		r[1], g[1], b[1],
		r[2], g[2], b[2],
	};
	matrix_invert(xyz_matrix, xyz_matrix);

	float S[3];
	multiply_matrix_vector(S, xyz_matrix, w);

	float result[] = {
		S[0] * r[0], S[1] * g[0], S[2] * b[0],
		S[0] * r[1], S[1] * g[1], S[2] * b[1],
		S[0] * r[2], S[1] * g[2], S[2] * b[2],
	};
	memcpy(matrix, result, sizeof(result));
}

void wyo_color_primaries_transform_absolute_colorimetric(
		const struct wlr_color_primaries *source,
		const struct wlr_color_primaries *destination, float matrix[static 9]) {
	float source_to_xyz[9];
	wyo_color_primaries_to_xyz(source, source_to_xyz);
	float destination_to_xyz[9];
	wyo_color_primaries_to_xyz(destination, destination_to_xyz);
	float xyz_to_destination[9];
	matrix_invert(xyz_to_destination, destination_to_xyz);
	wyo_matrix_multiply(matrix, xyz_to_destination, source_to_xyz);
}

void wyo_color_transfer_function_get_default_luminance(enum wlr_color_transfer_function tf,
		struct wlr_color_luminances *lum) {
	switch (tf) {
	case WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ:
		*lum = (struct wlr_color_luminances){
			.min = 0.005,
			.max = 10000,
			.reference = 203,
		};
		break;
	case WLR_COLOR_TRANSFER_FUNCTION_BT1886:
		*lum = (struct wlr_color_luminances){
			.min = 0.01,
			.max = 100,
			.reference = 100,
		};
		break;
	default:
		*lum = (struct wlr_color_luminances){
			.min = 0.2,
			.max = 80,
			.reference = 80,
		};
		break;
	}
}

struct wlr_color_transform_lcms2 {
	struct wlr_color_transform base;

	cmsContext ctx;
	cmsHTRANSFORM lcms;
};

static const cmsCIExyY srgb_whitepoint = { 0.3127, 0.3291, 1 };

static const cmsCIExyYTRIPLE srgb_primaries = {
	.Red = { 0.64, 0.33, 1 },
	.Green = { 0.3, 0.6, 1 },
	.Blue = { 0.15, 0.06, 1},
};

static void handle_lcms_error(cmsContext ctx, cmsUInt32Number code, const char *text) {
	fprintf(stderr, "[lcms] %s", text);
}

struct wlr_color_transform *wyo_color_transform_init_linear_to_icc(
		const void *data, size_t size) {
	struct wlr_color_transform_lcms2 *tx = NULL;

	cmsContext ctx = cmsCreateContext(NULL, NULL);
	if (ctx == NULL) {
		fprintf(stderr, "cmsCreateContext failed");
		return NULL;
	}

	cmsSetLogErrorHandlerTHR(ctx, handle_lcms_error);

	cmsHPROFILE icc_profile = cmsOpenProfileFromMemTHR(ctx, data, size);
	if (icc_profile == NULL) {
		fprintf(stderr, "cmsOpenProfileFromMemTHR failed");
		goto error_ctx;
	}

	if (cmsGetDeviceClass(icc_profile) != cmsSigDisplayClass) {
		fprintf(stderr, "ICC profile must have the Display device class");
		goto error_icc_profile;
	}

	cmsToneCurve *linear_tone_curve = cmsBuildGamma(ctx, 1);
	if (linear_tone_curve == NULL) {
		fprintf(stderr, "cmsBuildGamma failed");
		goto error_icc_profile;
	}

	cmsToneCurve *linear_tf[] = {
		linear_tone_curve,
		linear_tone_curve,
		linear_tone_curve,
	};
	cmsHPROFILE srgb_profile = cmsCreateRGBProfileTHR(ctx, &srgb_whitepoint,
		&srgb_primaries, linear_tf);
	cmsFreeToneCurve(linear_tone_curve);
	if (srgb_profile == NULL) {
		fprintf(stderr, "cmsCreateRGBProfileTHR failed");
		goto error_icc_profile;
	}

	cmsHTRANSFORM lcms_tr = cmsCreateTransformTHR(ctx,
		srgb_profile, TYPE_RGB_FLT, icc_profile, TYPE_RGB_FLT,
		INTENT_RELATIVE_COLORIMETRIC, 0);
	cmsCloseProfile(srgb_profile);
	cmsCloseProfile(icc_profile);
	if (lcms_tr == NULL) {
		fprintf(stderr, "cmsCreateTransformTHR failed");
		goto error_ctx;
	}

	tx = calloc(1, sizeof(*tx));
	if (!tx) {
		cmsDeleteTransform(lcms_tr);
		goto error_ctx;
	}
	wyo_color_transform_init(&tx->base, COLOR_TRANSFORM_LCMS2);

	tx->ctx = ctx;
	tx->lcms = lcms_tr;

	return &tx->base;

error_icc_profile:
	cmsCloseProfile(icc_profile);
error_ctx:
	cmsDeleteContext(ctx);
	return NULL;
}

void color_transform_lcms2_finish(struct wlr_color_transform_lcms2 *tr) {
	cmsDeleteTransform(tr->lcms);
	cmsDeleteContext(tr->ctx);
}

struct wlr_color_transform_lcms2 *color_transform_lcms2_from_base(
		struct wlr_color_transform *tr) {
	assert(tr->type == COLOR_TRANSFORM_LCMS2);
	struct wlr_color_transform_lcms2 *lcms2 = wl_container_of(tr, lcms2, base);
	return lcms2;
}

void color_transform_lcms2_eval(struct wlr_color_transform_lcms2 *tr,
		float out[static 3], const float in[static 3]) {
	cmsDoTransform(tr->lcms, in, out, 1);
}

#if HAVE_EVENTFD
#include <sys/eventfd.h>
#endif

static struct wlr_drm_syncobj_timeline *timeline_create(int drm_fd, uint32_t handle) {
	struct wlr_drm_syncobj_timeline *timeline = calloc(1, sizeof(*timeline));
	if (timeline == NULL) {
		return NULL;
	}

	timeline->drm_fd = drm_fd;
	timeline->n_refs = 1;
	timeline->handle = handle;

	wyo_addon_set_init(&timeline->addons);

	return timeline;
}

struct wlr_drm_syncobj_timeline *wyo_drm_syncobj_timeline_create(int drm_fd) {
	uint32_t handle = 0;
	if (drmSyncobjCreate(drm_fd, 0, &handle) != 0) {
		fprintf(stderr, "drmSyncobjCreate failed");
		return NULL;
	}

	struct wlr_drm_syncobj_timeline *timeline = timeline_create(drm_fd, handle);
	if (timeline == NULL) {
		drmSyncobjDestroy(drm_fd, handle);
	}

	return timeline;
}

struct wlr_drm_syncobj_timeline *wyo_drm_syncobj_timeline_import(int drm_fd,
		int drm_syncobj_fd) {
	uint32_t handle = 0;
	if (drmSyncobjFDToHandle(drm_fd, drm_syncobj_fd, &handle) != 0) {
		fprintf(stderr, "drmSyncobjFDToHandle failed");
		return NULL;
	}

	struct wlr_drm_syncobj_timeline *timeline = timeline_create(drm_fd, handle);
	if (timeline == NULL) {
		drmSyncobjDestroy(drm_fd, handle);
	}

	return timeline;
}

struct wlr_drm_syncobj_timeline *wyo_drm_syncobj_timeline_ref(struct wlr_drm_syncobj_timeline *timeline) {
	timeline->n_refs++;
	return timeline;
}

void wyo_drm_syncobj_timeline_unref(struct wlr_drm_syncobj_timeline *timeline) {
	if (timeline == NULL) {
		return;
	}

	assert(timeline->n_refs > 0);
	timeline->n_refs--;
	if (timeline->n_refs > 0) {
		return;
	}

	wyo_addon_set_finish(&timeline->addons);
	drmSyncobjDestroy(timeline->drm_fd, timeline->handle);
	free(timeline);
}

int wyo_drm_syncobj_timeline_export(struct wlr_drm_syncobj_timeline *timeline) {
	int drm_syncobj_fd = -1;
	if (drmSyncobjHandleToFD(timeline->drm_fd, timeline->handle, &drm_syncobj_fd) != 0) {
		fprintf(stderr, "drmSyncobjHandleToFD failed");
		return -1;
	}
	return drm_syncobj_fd;
}

bool wyo_drm_syncobj_timeline_transfer(struct wlr_drm_syncobj_timeline *dst,
		uint64_t dst_point, struct wlr_drm_syncobj_timeline *src, uint64_t src_point) {
	assert(dst->drm_fd == src->drm_fd);

	if (drmSyncobjTransfer(dst->drm_fd, dst->handle, dst_point,
			src->handle, src_point, 0) != 0) {
		fprintf(stderr, "drmSyncobjTransfer failed");
		return false;
	}

	return true;
}

int wyo_drm_syncobj_timeline_export_sync_file(struct wlr_drm_syncobj_timeline *timeline,
		uint64_t src_point) {
	int sync_file_fd = -1;

	uint32_t syncobj_handle;
	if (drmSyncobjCreate(timeline->drm_fd, 0, &syncobj_handle) != 0) {
		fprintf(stderr, "drmSyncobjCreate failed");
		return -1;
	}

	if (drmSyncobjTransfer(timeline->drm_fd, syncobj_handle, 0,
			timeline->handle, src_point, 0) != 0) {
		fprintf(stderr, "drmSyncobjTransfer failed");
		goto out;
	}

	if (drmSyncobjExportSyncFile(timeline->drm_fd,
			syncobj_handle, &sync_file_fd) != 0) {
		fprintf(stderr, "drmSyncobjExportSyncFile failed");
		goto out;
	}

out:
	drmSyncobjDestroy(timeline->drm_fd, syncobj_handle);
	return sync_file_fd;
}

bool wyo_drm_syncobj_timeline_import_sync_file(struct wlr_drm_syncobj_timeline *timeline,
		uint64_t dst_point, int sync_file_fd) {
	bool ok = false;

	uint32_t syncobj_handle;
	if (drmSyncobjCreate(timeline->drm_fd, 0, &syncobj_handle) != 0) {
		fprintf(stderr, "drmSyncobjCreate failed");
		return false;
	}

	if (drmSyncobjImportSyncFile(timeline->drm_fd, syncobj_handle,
			sync_file_fd) != 0) {
		fprintf(stderr, "drmSyncobjImportSyncFile failed");
		goto out;
	}

	if (drmSyncobjTransfer(timeline->drm_fd, timeline->handle, dst_point,
			syncobj_handle, 0, 0) != 0) {
		fprintf(stderr, "drmSyncobjTransfer failed");
		goto out;
	}

	ok = true;

out:
	drmSyncobjDestroy(timeline->drm_fd, syncobj_handle);
	return ok;
}

bool wyo_drm_syncobj_timeline_check(struct wlr_drm_syncobj_timeline *timeline,
		uint64_t point, uint32_t flags, bool *result) {
	int etime;
#if defined(__FreeBSD__)
	etime = ETIMEDOUT;
#else
	etime = ETIME;
#endif

	int ret = drmSyncobjTimelineWait(timeline->drm_fd, &timeline->handle, &point, 1, 0, flags, NULL);
	if (ret != 0 && ret != -etime) {
		fprintf(stderr, "drmSyncobjTimelineWait() failed");
		return false;
	}

	*result = ret == 0;
	return true;
}

bool wyo_drm_syncobj_timeline_signal(struct wlr_drm_syncobj_timeline *timeline, uint64_t point) {
	if (drmSyncobjTimelineSignal(timeline->drm_fd, &timeline->handle, &point, 1) != 0) {
		fprintf(stderr, "drmSyncobjTimelineSignal() failed");
		return false;
	}
	return true;
}

static int handle_eventfd_ready(int ev_fd, uint32_t mask, void *data) {
	struct wlr_drm_syncobj_timeline_waiter *waiter = data;

	if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
		fprintf(stderr, "Failed to wait for render timeline: eventfd error");
	}

	if (mask & WL_EVENT_READABLE) {
		uint64_t ev_fd_value;
		if (read(ev_fd, &ev_fd_value, sizeof(ev_fd_value)) <= 0) {
			fprintf(stderr, "Failed to wait for render timeline: read() failed");
		}
	}

	waiter->callback(waiter);
	return 0;
}

bool wyo_drm_syncobj_timeline_waiter_init(struct wlr_drm_syncobj_timeline_waiter *waiter,
		struct wlr_drm_syncobj_timeline *timeline, uint64_t point, uint32_t flags,
		struct wl_event_loop *loop, wlr_drm_syncobj_timeline_ready_callback callback) {
	assert(callback);

	int ev_fd;
#if HAVE_EVENTFD
	ev_fd = eventfd(0, EFD_CLOEXEC);
	if (ev_fd < 0) {
		fprintf(stderr, "eventfd() failed");
	}
#else
	ev_fd = -1;
	fprintf(stderr, "eventfd() is unavailable");
#endif
	if (ev_fd < 0) {
		return false;
	}

	struct drm_syncobj_eventfd syncobj_eventfd = {
		.handle = timeline->handle,
		.flags = flags,
		.point = point,
		.fd = ev_fd,
	};
	if (drmIoctl(timeline->drm_fd, DRM_IOCTL_SYNCOBJ_EVENTFD, &syncobj_eventfd) != 0) {
		fprintf(stderr, "DRM_IOCTL_SYNCOBJ_EVENTFD failed");
		close(ev_fd);
		return false;
	}

	struct wl_event_source *source = wl_event_loop_add_fd(loop, ev_fd, WL_EVENT_READABLE, handle_eventfd_ready, waiter);
	if (source == NULL) {
		fprintf(stderr, "Failed to add FD to event loop");
		close(ev_fd);
		return false;
	}

	*waiter = (struct wlr_drm_syncobj_timeline_waiter){
		.ev_fd = ev_fd,
		.event_source = source,
		.callback = callback,
	};
	return true;
}

void wyo_drm_syncobj_timeline_waiter_finish(struct wlr_drm_syncobj_timeline_waiter *waiter) {
	wl_event_source_remove(waiter->event_source);
	close(waiter->ev_fd);
}

#if HAVE_LINUX_SYNC_FILE

#include <linux/sync_file.h>
#include <sys/ioctl.h>

static int sync_file_merge(int fd1, int fd2) {
	// The kernel will automatically prune signalled fences
	struct sync_merge_data merge_data = { .fd2 = fd2 };
	if (ioctl(fd1, SYNC_IOC_MERGE, &merge_data) < 0) {
		fprintf(stderr, "ioctl(SYNC_IOC_MERGE) failed");
		return -1;
	}

	return merge_data.fence;
}

#else

static int sync_file_merge(int fd1, int fd2) {
	fprintf(stderr, "sync_file support is unavailable");
	return -1;
}

#endif

struct wlr_drm_syncobj_merger *wyo_drm_syncobj_merger_create(
		struct wlr_drm_syncobj_timeline *dst_timeline, uint64_t dst_point) {
	struct wlr_drm_syncobj_merger *merger = calloc(1, sizeof(*merger));
	if (merger == NULL) {
		return NULL;
	}
	merger->n_ref = 1;
	merger->dst_timeline = wyo_drm_syncobj_timeline_ref(dst_timeline);
	merger->dst_point = dst_point;
	merger->sync_fd = -1;
	return merger;
}

struct wlr_drm_syncobj_merger *wyo_drm_syncobj_merger_ref(
		struct wlr_drm_syncobj_merger *merger) {
	assert(merger->n_ref > 0);
	merger->n_ref++;
	return merger;
}

void wyo_drm_syncobj_merger_unref(struct wlr_drm_syncobj_merger *merger) {
	if (merger == NULL) {
		return;
	}
	assert(merger->n_ref > 0);
	merger->n_ref--;
	if (merger->n_ref > 0) {
		return;
	}

	if (merger->sync_fd != -1) {
		wyo_drm_syncobj_timeline_import_sync_file(merger->dst_timeline,
			merger->dst_point, merger->sync_fd);
		close(merger->sync_fd);
	} else {
		wyo_drm_syncobj_timeline_signal(merger->dst_timeline, merger->dst_point);
	}
	wyo_drm_syncobj_timeline_unref(merger->dst_timeline);
	free(merger);
}

static bool merger_add_exportable(struct wlr_drm_syncobj_merger *merger,
		struct wlr_drm_syncobj_timeline *src_timeline, uint64_t src_point) {
	int new_sync = wyo_drm_syncobj_timeline_export_sync_file(src_timeline, src_point);
	if (merger->sync_fd != -1) {
		int fd2 = new_sync;
		new_sync = sync_file_merge(merger->sync_fd, fd2);
		close(fd2);
		close(merger->sync_fd);
	}
	merger->sync_fd = new_sync;
	return true;
}

struct export_waiter {
	struct wlr_drm_syncobj_timeline_waiter waiter;
	struct wlr_drm_syncobj_merger *merger;
	struct wlr_drm_syncobj_timeline *src_timeline;
	uint64_t src_point;
};

static void export_waiter_handle_ready(struct wlr_drm_syncobj_timeline_waiter *waiter) {
	struct export_waiter *add = wl_container_of(waiter, add, waiter);
	merger_add_exportable(add->merger, add->src_timeline, add->src_point);
	wyo_drm_syncobj_merger_unref(add->merger);
	wyo_drm_syncobj_timeline_unref(add->src_timeline);
	wyo_drm_syncobj_timeline_waiter_finish(&add->waiter);
	free(add);
}

bool wyo_drm_syncobj_merger_add(struct wlr_drm_syncobj_merger *merger,
		struct wlr_drm_syncobj_timeline *src_timeline, uint64_t src_point,
		struct wl_event_loop *loop) {
	assert(loop != NULL);
	bool exportable = false;
	int flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE;
	if (!wyo_drm_syncobj_timeline_check(src_timeline, src_point, flags, &exportable)) {
		return false;
	}
	if (exportable) {
		return merger_add_exportable(merger, src_timeline, src_point);
	}
	struct export_waiter *add = calloc(1, sizeof(*add));
	if (add == NULL) {
		return false;
	}
	if (!wyo_drm_syncobj_timeline_waiter_init(&add->waiter, src_timeline, src_point,
			flags, loop, export_waiter_handle_ready)) {
		return false;
	}
	add->merger = merger;
	add->src_timeline = wyo_drm_syncobj_timeline_ref(src_timeline);
	add->src_point = src_point;
	merger->n_ref++;
	return true;
}

void wyo_texture_init(struct wlr_texture *texture, struct wlr_renderer *renderer,
		const struct wlr_texture_impl *impl, uint32_t width, uint32_t height) {
	assert(renderer);

	*texture = (struct wlr_texture){
		.renderer = renderer,
		.impl = impl,
		.width = width,
		.height = height,
	};
}

void wyo_texture_destroy(struct wlr_texture *texture) {
	if (texture && texture->impl && texture->impl->destroy) {
		texture->impl->destroy(texture);
	} else {
		free(texture);
	}
}

void wyo_texture_read_pixels_options_get_src_box(
		const struct wlr_texture_read_pixels_options *options,
		const struct wlr_texture *texture, struct wlr_box *box) {
	if (wyo_box_empty(&options->src_box)) {
		*box = (struct wlr_box){
			.x = 0,
			.y = 0,
			.width = texture->width,
			.height = texture->height,
		};
		return;
	}

	*box = options->src_box;
}

void *wyo_texture_read_pixel_options_get_data(
		const struct wlr_texture_read_pixels_options *options) {
	const struct wlr_pixel_format_info *fmt = drm_get_pixel_format_info(options->format);

	return (char *)options->data +
		pixel_format_info_min_stride(fmt, options->dst_x) +
		options->dst_y * options->stride;
}

bool wyo_texture_read_pixels(struct wlr_texture *texture,
		const struct wlr_texture_read_pixels_options *options) {
	if (!texture->impl->read_pixels) {
		return false;
	}

	return texture->impl->read_pixels(texture, options);
}

uint32_t wyo_texture_preferred_read_format(struct wlr_texture *texture) {
	if (!texture->impl->preferred_read_format) {
		return DRM_FORMAT_INVALID;
	}

	return texture->impl->preferred_read_format(texture);
}

struct wlr_texture *wyo_texture_from_pixels(struct wlr_renderer *renderer,
		uint32_t fmt, uint32_t stride, uint32_t width, uint32_t height,
		const void *data) {
	assert(width > 0);
	assert(height > 0);
	assert(stride > 0);
	assert(data);

	struct wlr_readonly_data_buffer *buffer =
		readonly_data_buffer_create(fmt, stride, width, height, data);
	if (buffer == NULL) {
		return NULL;
	}

	struct wlr_texture *texture =
		wyo_texture_from_buffer(renderer, &buffer->base);

	// By this point, the renderer should have locked the buffer if it still
	// needs to access it in the future.
	readonly_data_buffer_drop(buffer);

	return texture;
}

struct wlr_texture *wyo_texture_from_dmabuf(struct wlr_renderer *renderer,
		struct wlr_dmabuf_attributes *attribs) {
	struct wlr_dmabuf_buffer *buffer = dmabuf_buffer_create(attribs);
	if (buffer == NULL) {
		return NULL;
	}

	struct wlr_texture *texture =
		wyo_texture_from_buffer(renderer, &buffer->base);

	// By this point, the renderer should have locked the buffer if it still
	// needs to access it in the future.
	dmabuf_buffer_drop(buffer);

	return texture;
}

struct wlr_texture *wyo_texture_from_buffer(struct wlr_renderer *renderer,
		struct wlr_buffer *buffer) {
	if (!renderer->impl->texture_from_buffer) {
		return NULL;
	}
	return renderer->impl->texture_from_buffer(renderer, buffer);
}

bool wyo_texture_update_from_buffer(struct wlr_texture *texture,
		struct wlr_buffer *buffer, const pixman_region32_t *damage) {
	if (!texture->impl->update_from_buffer) {
		return false;
	}
	if (texture->width != (uint32_t)buffer->width ||
			texture->height != (uint32_t)buffer->height) {
		return false;
	}
	const pixman_box32_t *extents = pixman_region32_extents(damage);
	if (extents->x1 < 0 || extents->y1 < 0 || extents->x2 > buffer->width ||
			extents->y2 > buffer->height) {
		return false;
	}
	return texture->impl->update_from_buffer(texture, buffer, damage);
}

void wyo_render_pass_init(struct wlr_render_pass *render_pass,
		const struct wlr_render_pass_impl *impl) {
	assert(impl->submit && impl->add_texture && impl->add_rect);
	*render_pass = (struct wlr_render_pass){
		.impl = impl,
	};
}

bool wyo_render_pass_submit(struct wlr_render_pass *render_pass) {
	return render_pass->impl->submit(render_pass);
}

void wyo_render_pass_add_texture(struct wlr_render_pass *render_pass,
		const struct wlr_render_texture_options *options) {
	// make sure the texture source box does not try and sample outside of the
	// texture
	if (!wyo_fbox_empty(&options->src_box)) {
		const struct wlr_fbox *box = &options->src_box;
		assert(box->x >= 0 && box->y >= 0 &&
		(uint32_t)(box->x + box->width) <= options->texture->width &&
		(uint32_t)(box->y + box->height) <= options->texture->height);
	}

	render_pass->impl->add_texture(render_pass, options);
}

void wyo_render_pass_add_rect(struct wlr_render_pass *render_pass,
		const struct wlr_render_rect_options *options) {
	assert(options->box.width >= 0 && options->box.height >= 0);
	render_pass->impl->add_rect(render_pass, options);
}

void wlr_render_texture_options_get_src_box(const struct wlr_render_texture_options *options,
		struct wlr_fbox *box) {
	*box = options->src_box;
	if (wyo_fbox_empty(box)) {
		*box = (struct wlr_fbox){
			.width = options->texture->width,
			.height = options->texture->height,
		};
	}
}

void wlr_render_texture_options_get_dst_box(const struct wlr_render_texture_options *options,
		struct wlr_box *box) {
	*box = options->dst_box;
	if (wyo_box_empty(box)) {
		box->width = options->texture->width;
		box->height = options->texture->height;
	}
}

float wlr_render_texture_options_get_alpha(const struct wlr_render_texture_options *options) {
	if (options->alpha == NULL) {
		return 1;
	}
	return *options->alpha;
}

void wlr_render_rect_options_get_box(const struct wlr_render_rect_options *options,
		const struct wlr_buffer *buffer, struct wlr_box *box) {
	if (wyo_box_empty(&options->box)) {
		*box = (struct wlr_box){
			.width = buffer->width,
			.height = buffer->height,
		};

		return;
	}

	*box = options->box;
}

static void swapchain_handle_allocator_destroy(struct wl_listener *listener,
		void *data) {
	struct wlr_swapchain *swapchain =
		wl_container_of(listener, swapchain, allocator_destroy);
	swapchain->allocator = NULL;
	wl_list_remove(&swapchain->allocator_destroy.link);
	wl_list_init(&swapchain->allocator_destroy.link);
}

struct wlr_swapchain *wyo_swapchain_create(
		struct wlr_allocator *alloc, int width, int height,
		const struct wlr_drm_format *format) {
	assert(width > 0 && height > 0);

	struct wlr_swapchain *swapchain = calloc(1, sizeof(*swapchain));
	if (swapchain == NULL) {
		return NULL;
	}
	swapchain->allocator = alloc;
	swapchain->width = width;
	swapchain->height = height;

	if (!wyo_drm_format_copy(&swapchain->format, format)) {
		free(swapchain);
		return NULL;
	}

	swapchain->allocator_destroy.notify = swapchain_handle_allocator_destroy;
	wl_signal_add(&alloc->events.destroy, &swapchain->allocator_destroy);

	return swapchain;
}

static void slot_reset(struct wlr_swapchain_slot *slot) {
	if (slot->acquired) {
		wl_list_remove(&slot->release.link);
	}
	wyo_buffer_drop(slot->buffer);
	*slot = (struct wlr_swapchain_slot){0};
}

void wyo_swapchain_destroy(struct wlr_swapchain *swapchain) {
	if (swapchain == NULL) {
		return;
	}
	for (size_t i = 0; i < WLR_SWAPCHAIN_CAP; i++) {
		slot_reset(&swapchain->slots[i]);
	}
	wl_list_remove(&swapchain->allocator_destroy.link);
	wyo_drm_format_finish(&swapchain->format);
	free(swapchain);
}

static void slot_handle_release(struct wl_listener *listener, void *data) {
	struct wlr_swapchain_slot *slot =
		wl_container_of(listener, slot, release);
	wl_list_remove(&slot->release.link);
	slot->acquired = false;
}

static struct wlr_buffer *slot_acquire(struct wlr_swapchain *swapchain,
		struct wlr_swapchain_slot *slot) {
	assert(!slot->acquired);
	assert(slot->buffer != NULL);

	slot->acquired = true;

	slot->release.notify = slot_handle_release;
	wl_signal_add(&slot->buffer->events.release, &slot->release);

	return wyo_buffer_lock(slot->buffer);
}

struct wlr_buffer *wyo_swapchain_acquire(struct wlr_swapchain *swapchain) {
	struct wlr_swapchain_slot *free_slot = NULL;
	for (size_t i = 0; i < WLR_SWAPCHAIN_CAP; i++) {
		struct wlr_swapchain_slot *slot = &swapchain->slots[i];
		if (slot->acquired) {
			continue;
		}
		if (slot->buffer != NULL) {
			return slot_acquire(swapchain, slot);
		}
		free_slot = slot;
	}
	if (free_slot == NULL) {
		fprintf(stderr, "No free output buffer slot");
		return NULL;
	}

	if (swapchain->allocator == NULL) {
		return NULL;
	}

	fprintf(stderr, "Allocating new swapchain buffer");
	free_slot->buffer = wyo_allocator_create_buffer(swapchain->allocator,
		swapchain->width, swapchain->height, &swapchain->format);
	if (free_slot->buffer == NULL) {
		fprintf(stderr, "Failed to allocate buffer");
		return NULL;
	}
	return slot_acquire(swapchain, free_slot);
}

bool wyo_swapchain_has_buffer(struct wlr_swapchain *swapchain,
		struct wlr_buffer *buffer) {
	for (size_t i = 0; i < WLR_SWAPCHAIN_CAP; i++) {
		struct wlr_swapchain_slot *slot = &swapchain->slots[i];
		if (slot->buffer == buffer) {
			return true;
		}
	}
	return false;
}

#if WLR_HAS_GLES2_RENDERER
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
#endif

#if WLR_HAS_VULKAN_RENDERER
#include <wlr/render/vulkan.h>
#endif // WLR_HAS_VULKAN_RENDERER


void wyo_renderer_init(struct wlr_renderer *renderer,
		const struct wlr_renderer_impl *impl, uint32_t render_buffer_caps) {
	assert(impl->begin_buffer_pass);
	assert(impl->get_texture_formats);
	assert(render_buffer_caps != 0);

	*renderer = (struct wlr_renderer){
		.impl = impl,
		.render_buffer_caps = render_buffer_caps,
	};

	wl_signal_init(&renderer->events.destroy);
	wl_signal_init(&renderer->events.lost);
}

void wyo_renderer_destroy(struct wlr_renderer *r) {
	if (!r) {
		return;
	}

	wl_signal_emit_mutable(&r->events.destroy, r);

	assert(wl_list_empty(&r->events.destroy.listener_list));
	assert(wl_list_empty(&r->events.lost.listener_list));

	if (r->impl && r->impl->destroy) {
		r->impl->destroy(r);
	} else {
		free(r);
	}
}

const struct wlr_drm_format_set *wyo_renderer_get_texture_formats(
		struct wlr_renderer *r, uint32_t buffer_caps) {
	return r->impl->get_texture_formats(r, buffer_caps);
}

const struct wlr_drm_format_set *wyo_renderer_get_render_formats(
		struct wlr_renderer *r) {
	if (!r->impl->get_render_formats) {
		return NULL;
	}
	return r->impl->get_render_formats(r);
}

bool wyo_renderer_init_wl_shm(struct wlr_renderer *r,
		struct wl_display *wl_display) {
	return wyo_shm_create_with_renderer(wl_display, 2, r) != NULL;
}

bool wyo_renderer_init_wl_display(struct wlr_renderer *r,
		struct wl_display *wl_display) {
	if (!wyo_renderer_init_wl_shm(r, wl_display)) {
		return false;
	}

	if (wyo_renderer_get_texture_formats(r, WLR_BUFFER_CAP_DMABUF) != NULL &&
			wyo_renderer_get_drm_fd(r) >= 0 &&
			wyo_linux_dmabuf_v1_create_with_renderer(wl_display, 4, r) == NULL) {
		return false;
	}

	return true;
}

static int open_drm_render_node(void) {
	uint32_t flags = 0;
	int devices_len = drmGetDevices2(flags, NULL, 0);
	if (devices_len < 0) {
		fprintf(stderr, "drmGetDevices2 failed: %s", strerror(-devices_len));
		return -1;
	}
	drmDevice **devices = calloc(devices_len, sizeof(*devices));
	if (devices == NULL) {
		fprintf(stderr, "Allocation failed");
		return -1;
	}
	devices_len = drmGetDevices2(flags, devices, devices_len);
	if (devices_len < 0) {
		free(devices);
		fprintf(stderr, "drmGetDevices2 failed: %s", strerror(-devices_len));
		return -1;
	}

	int fd = -1;
	for (int i = 0; i < devices_len; i++) {
		drmDevice *dev = devices[i];
		if (dev->available_nodes & (1 << DRM_NODE_RENDER)) {
			const char *name = dev->nodes[DRM_NODE_RENDER];
			fprintf(stderr, "Opening DRM render node '%s'", name);
			fd = open(name, O_RDWR | O_CLOEXEC);
			if (fd < 0) {
				fprintf(stderr, "Failed to open '%s'", name);
				goto out;
			}
			break;
		}
	}
	if (fd < 0) {
		fprintf(stderr, "Failed to find any DRM render node");
	}

out:
	for (int i = 0; i < devices_len; i++) {
		drmFreeDevice(&devices[i]);
	}
	free(devices);

	return fd;
}

static bool open_preferred_drm_fd(struct wlr_backend *backend, int *drm_fd_ptr,
		bool *own_drm_fd) {
	if (*drm_fd_ptr >= 0) {
		return true;
	}

	if (wyo_env_parse_bool_common("WLR_RENDERER_FORCE_SOFTWARE")) {
		*drm_fd_ptr = -1;
		*own_drm_fd = false;
		return true;
	}

	// Allow the user to override the render node
	const char *render_name = getenv("WLR_RENDER_DRM_DEVICE");
	if (render_name != NULL) {
		fprintf(stderr,
			"Opening DRM render node '%s' from WLR_RENDER_DRM_DEVICE",
			render_name);
		int drm_fd = open(render_name, O_RDWR | O_CLOEXEC);
		if (drm_fd < 0) {
			fprintf(stderr, "Failed to open '%s'", render_name);
			return false;
		}
		if (drmGetNodeTypeFromFd(drm_fd) != DRM_NODE_RENDER) {
			fprintf(stderr, "'%s' is not a DRM render node", render_name);
			close(drm_fd);
			return false;
		}
		*drm_fd_ptr = drm_fd;
		*own_drm_fd = true;
		return true;
	}

	// Prefer the backend's DRM node, if any
	int backend_drm_fd = wyo_backend_get_drm_fd(backend);
	if (backend_drm_fd >= 0) {
		*drm_fd_ptr = backend_drm_fd;
		*own_drm_fd = false;
		return true;
	}

	// If the backend hasn't picked a DRM FD, but accepts DMA-BUFs, pick an
	// arbitrary render node
	if (backend->buffer_caps & WLR_BUFFER_CAP_DMABUF) {
		int drm_fd = open_drm_render_node();
		if (drm_fd < 0) {
			return false;
		}
		*drm_fd_ptr = drm_fd;
		*own_drm_fd = true;
		return true;
	}

	return false;
}

static void log_creation_failure(bool is_auto, const char *msg) {
	fprintf(stderr, "%s%s\n", msg, is_auto ? ". Skipping!" : "");
}

static bool has_render_node(struct wlr_backend *backend) {
	if (!backend) {
		return false;
	}

	int backend_drm_fd = wyo_backend_get_drm_fd(backend);
	if (backend_drm_fd < 0) {
		return false;
	}

	char *render_node = drmGetRenderDeviceNameFromFd(backend_drm_fd);
	bool has_render_node = render_node != NULL;
	free(render_node);

	return has_render_node;
}

static struct wlr_renderer *renderer_autocreate(struct wlr_backend *backend, int drm_fd) {
	const char *renderer_options[] = {
		"auto",
		"gles2",
		"vulkan",
		"pixman",
		NULL
	};

	const char *renderer_name = renderer_options[wyo_env_parse_switch_common("WLR_RENDERER", renderer_options)];
	bool is_auto = strcmp(renderer_name, "auto") == 0;
	struct wlr_renderer *renderer = NULL;

	bool own_drm_fd = false;

	if ((is_auto && WLR_HAS_GLES2_RENDERER) || strcmp(renderer_name, "gles2") == 0) {
		if (!open_preferred_drm_fd(backend, &drm_fd, &own_drm_fd)) {
			log_creation_failure(is_auto, "Cannot create GLES2 renderer: no DRM FD available");
		} else {
#if WLR_HAS_GLES2_RENDERER
			renderer = wyo_gles2_renderer_create_with_drm_fd(drm_fd);
#else
			fprintf(stderr, "Cannot create GLES renderer: disabled at compile-time");
#endif
			if (renderer) {
				goto out;
			} else {
				log_creation_failure(is_auto, "Failed to create a GLES2 renderer");
			}
		}
	}

	if ((is_auto && WLR_HAS_VULKAN_RENDERER) || strcmp(renderer_name, "vulkan") == 0) {
		if (!open_preferred_drm_fd(backend, &drm_fd, &own_drm_fd)) {
			log_creation_failure(is_auto, "Cannot create Vulkan renderer: no DRM FD available");
		} else {
#if WLR_HAS_VULKAN_RENDERER
			renderer = NULL /* wyo: vulkan renderer not ported */;
#else
			fprintf(stderr, "Cannot create Vulkan renderer: disabled at compile-time");
#endif
			if (renderer) {
				goto out;
			} else {
				log_creation_failure(is_auto, "Failed to create a Vulkan renderer");
			}
		}
	}

	if ((is_auto && !has_render_node(backend)) || strcmp(renderer_name, "pixman") == 0) {
		renderer = wyo_pixman_renderer_create();
		if (renderer) {
			goto out;
		} else {
			log_creation_failure(is_auto, "Failed to create a pixman renderer");
		}
	}

out:
	if (renderer == NULL) {
		fprintf(stderr, "Could not initialize renderer");
	}
	if (own_drm_fd && drm_fd >= 0) {
		close(drm_fd);
	}
	if (renderer != NULL && wyo_env_parse_bool_common("WLR_RENDER_NO_EXPLICIT_SYNC")) {
		renderer->features.timeline = false;
	}
	return renderer;
}

struct wlr_renderer *renderer_autocreate_with_drm_fd(int drm_fd) {
	assert(drm_fd >= 0);

	return renderer_autocreate(NULL, drm_fd);
}

struct wlr_renderer *wyo_renderer_autocreate(struct wlr_backend *backend) {
	return renderer_autocreate(backend, -1);
}

int wyo_renderer_get_drm_fd(struct wlr_renderer *r) {
	if (!r->impl->get_drm_fd) {
		return -1;
	}
	return r->impl->get_drm_fd(r);
}

struct wlr_render_pass *wyo_renderer_begin_buffer_pass(struct wlr_renderer *renderer,
		struct wlr_buffer *buffer, const struct wlr_buffer_pass_options *options) {
	struct wlr_buffer_pass_options default_options = {0};
	if (!options) {
		options = &default_options;
	}

	return renderer->impl->begin_buffer_pass(renderer, buffer, options);
}

struct wlr_render_timer *wlr_render_timer_create(struct wlr_renderer *renderer) {
	if (!renderer->impl->render_timer_create) {
		return NULL;
	}
	return renderer->impl->render_timer_create(renderer);
}

int wlr_render_timer_get_duration_ns(struct wlr_render_timer *timer) {
	if (!timer->impl->get_duration_ns) {
		return -1;
	}
	return timer->impl->get_duration_ns(timer);
}

void wlr_render_timer_destroy(struct wlr_render_timer *timer) {
	if (!timer->impl->destroy) {
		return;
	}
	timer->impl->destroy(timer);
}

#pragma GCC diagnostic pop

/* EGL, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

static enum wlr_log_importance egl_log_importance_to_wlr(EGLint type) {
	switch (type) {
	case EGL_DEBUG_MSG_CRITICAL_KHR: return WLR_ERROR;
	case EGL_DEBUG_MSG_ERROR_KHR:    return WLR_ERROR;
	case EGL_DEBUG_MSG_WARN_KHR:     return WLR_ERROR;
	case EGL_DEBUG_MSG_INFO_KHR:     return WLR_INFO;
	default:                         return WLR_INFO;
	}
}

static const char *egl_error_str(EGLint error) {
	switch (error) {
	case EGL_SUCCESS:
		return "EGL_SUCCESS";
	case EGL_NOT_INITIALIZED:
		return "EGL_NOT_INITIALIZED";
	case EGL_BAD_ACCESS:
		return "EGL_BAD_ACCESS";
	case EGL_BAD_ALLOC:
		return "EGL_BAD_ALLOC";
	case EGL_BAD_ATTRIBUTE:
		return "EGL_BAD_ATTRIBUTE";
	case EGL_BAD_CONTEXT:
		return "EGL_BAD_CONTEXT";
	case EGL_BAD_CONFIG:
		return "EGL_BAD_CONFIG";
	case EGL_BAD_CURRENT_SURFACE:
		return "EGL_BAD_CURRENT_SURFACE";
	case EGL_BAD_DISPLAY:
		return "EGL_BAD_DISPLAY";
	case EGL_BAD_DEVICE_EXT:
		return "EGL_BAD_DEVICE_EXT";
	case EGL_BAD_SURFACE:
		return "EGL_BAD_SURFACE";
	case EGL_BAD_MATCH:
		return "EGL_BAD_MATCH";
	case EGL_BAD_PARAMETER:
		return "EGL_BAD_PARAMETER";
	case EGL_BAD_NATIVE_PIXMAP:
		return "EGL_BAD_NATIVE_PIXMAP";
	case EGL_BAD_NATIVE_WINDOW:
		return "EGL_BAD_NATIVE_WINDOW";
	case EGL_CONTEXT_LOST:
		return "EGL_CONTEXT_LOST";
	}
	return "unknown error";
}

static void egl_log(EGLenum error, const char *command, EGLint msg_type,
		EGLLabelKHR thread, EGLLabelKHR obj, const char *msg) {
	_wlr_log(egl_log_importance_to_wlr(msg_type),
		"[EGL] command: %s, error: %s (0x%x), message: \"%s\"",
		command, egl_error_str(error), error, msg);
}

static bool check_egl_ext(const char *exts, const char *ext) {
	size_t extlen = strlen(ext);
	const char *end = exts + strlen(exts);

	while (exts < end) {
		if (*exts == ' ') {
			exts++;
			continue;
		}
		size_t n = strcspn(exts, " ");
		if (n == extlen && strncmp(ext, exts, n) == 0) {
			return true;
		}
		exts += n;
	}
	return false;
}

static void load_egl_proc(void *proc_ptr, const char *name) {
	void *proc = (void *)eglGetProcAddress(name);
	if (proc == NULL) {
		fprintf(stderr, "eglGetProcAddress(%s) failed", name);
		abort();
	}
	*(void **)proc_ptr = proc;
}

static int get_egl_dmabuf_formats(struct wlr_egl *egl, EGLint **formats);
static int get_egl_dmabuf_modifiers(struct wlr_egl *egl, EGLint format,
	uint64_t **modifiers, EGLBoolean **external_only);

static void log_modifier(uint64_t modifier, bool external_only) {
	char *mod_name = drmGetFormatModifierName(modifier);
	fprintf(stderr, "    %s (0x%016"PRIX64"): ✓ texture  %s render",
		mod_name ? mod_name : "<unknown>", modifier, external_only ? "✗" : "✓");
	free(mod_name);
}

static void init_dmabuf_formats(struct wlr_egl *egl) {
	bool no_modifiers = wyo_env_parse_bool_common("WLR_EGL_NO_MODIFIERS");
	if (no_modifiers) {
		fprintf(stderr, "WLR_EGL_NO_MODIFIERS set, disabling modifiers for EGL");
	}

	EGLint *formats;
	int formats_len = get_egl_dmabuf_formats(egl, &formats);
	if (formats_len < 0) {
		return;
	}

	fprintf(stderr, "Supported DMA-BUF formats:");

	bool has_modifiers = false;
	for (int i = 0; i < formats_len; i++) {
		EGLint fmt = formats[i];

		uint64_t *modifiers = NULL;
		EGLBoolean *external_only = NULL;
		int modifiers_len = 0;
		if (!no_modifiers) {
			modifiers_len = get_egl_dmabuf_modifiers(egl, fmt, &modifiers, &external_only);
		}
		if (modifiers_len < 0) {
			continue;
		}

		has_modifiers = has_modifiers || modifiers_len > 0;

		bool all_external_only = true;
		for (int j = 0; j < modifiers_len; j++) {
			wyo_drm_format_set_add(&egl->dmabuf_texture_formats, fmt,
				modifiers[j]);
			if (!external_only[j]) {
				wyo_drm_format_set_add(&egl->dmabuf_render_formats, fmt,
					modifiers[j]);
				all_external_only = false;
			}
		}

		// EGL always supports implicit modifiers. If at least one modifier supports rendering,
		// assume the implicit modifier supports rendering too.
		wyo_drm_format_set_add(&egl->dmabuf_texture_formats, fmt,
			DRM_FORMAT_MOD_INVALID);
		if (modifiers_len == 0 || !all_external_only) {
			wyo_drm_format_set_add(&egl->dmabuf_render_formats, fmt,
				DRM_FORMAT_MOD_INVALID);
		}

		if (modifiers_len == 0) {
			// Assume the linear layout is supported if the driver doesn't
			// explicitly say otherwise
			wyo_drm_format_set_add(&egl->dmabuf_texture_formats, fmt,
				DRM_FORMAT_MOD_LINEAR);
			wyo_drm_format_set_add(&egl->dmabuf_render_formats, fmt,
				DRM_FORMAT_MOD_LINEAR);
		}

		if (wyo_log_get_verbosity() >= WLR_DEBUG) {
			char *fmt_name = drmGetFormatName(fmt);
			fprintf(stderr, "  %s (0x%08"PRIX32")",
				fmt_name ? fmt_name : "<unknown>", fmt);
			free(fmt_name);

			log_modifier(DRM_FORMAT_MOD_INVALID, false);
			if (modifiers_len == 0) {
				log_modifier(DRM_FORMAT_MOD_LINEAR, false);
			}
			for (int j = 0; j < modifiers_len; j++) {
				log_modifier(modifiers[j], external_only[j]);
			}
		}

		free(modifiers);
		free(external_only);
	}
	free(formats);

	egl->has_modifiers = has_modifiers;
	if (!no_modifiers) {
		fprintf(stderr, "EGL DMA-BUF format modifiers %s",
			has_modifiers ? "supported" : "unsupported");
	}
}

static struct wlr_egl *egl_create(void) {
	const char *client_exts_str = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
	if (client_exts_str == NULL) {
		if (eglGetError() == EGL_BAD_DISPLAY) {
			fprintf(stderr, "EGL_EXT_client_extensions not supported");
		} else {
			fprintf(stderr, "Failed to query EGL client extensions");
		}
		return NULL;
	}

	fprintf(stderr, "Supported EGL client extensions: %s", client_exts_str);

	if (!check_egl_ext(client_exts_str, "EGL_EXT_platform_base")) {
		fprintf(stderr, "EGL_EXT_platform_base not supported");
		return NULL;
	}

	struct wlr_egl *egl = calloc(1, sizeof(*egl));
	if (egl == NULL) {
		fprintf(stderr, "Allocation failed");
		return NULL;
	}

	load_egl_proc(&egl->procs.eglGetPlatformDisplayEXT,
		"eglGetPlatformDisplayEXT");

	egl->exts.KHR_platform_gbm = check_egl_ext(client_exts_str,
			"EGL_KHR_platform_gbm");
	egl->exts.EXT_platform_device = check_egl_ext(client_exts_str,
			"EGL_EXT_platform_device");
	egl->exts.KHR_display_reference = check_egl_ext(client_exts_str,
			"EGL_KHR_display_reference");

	if (check_egl_ext(client_exts_str, "EGL_EXT_device_base") || check_egl_ext(client_exts_str, "EGL_EXT_device_enumeration")) {
		load_egl_proc(&egl->procs.eglQueryDevicesEXT, "eglQueryDevicesEXT");
	}

	if (check_egl_ext(client_exts_str, "EGL_EXT_device_base") || check_egl_ext(client_exts_str, "EGL_EXT_device_query")) {
		egl->exts.EXT_device_query = true;
		load_egl_proc(&egl->procs.eglQueryDeviceStringEXT,
			"eglQueryDeviceStringEXT");
		load_egl_proc(&egl->procs.eglQueryDisplayAttribEXT,
			"eglQueryDisplayAttribEXT");
	}

	if (check_egl_ext(client_exts_str, "EGL_KHR_debug")) {
		load_egl_proc(&egl->procs.eglDebugMessageControlKHR,
			"eglDebugMessageControlKHR");

		static const EGLAttrib debug_attribs[] = {
			EGL_DEBUG_MSG_CRITICAL_KHR, EGL_TRUE,
			EGL_DEBUG_MSG_ERROR_KHR, EGL_TRUE,
			EGL_DEBUG_MSG_WARN_KHR, EGL_TRUE,
			EGL_DEBUG_MSG_INFO_KHR, EGL_TRUE,
			EGL_NONE,
		};
		egl->procs.eglDebugMessageControlKHR(egl_log, debug_attribs);
	}

	if (eglBindAPI(EGL_OPENGL_ES_API) == EGL_FALSE) {
		fprintf(stderr, "Failed to bind to the OpenGL ES API");
		free(egl);
		return NULL;
	}

	return egl;
}

static bool egl_init_display(struct wlr_egl *egl, EGLDisplay display,
		bool allow_software) {
	egl->display = display;

	EGLint major, minor;
	if (eglInitialize(egl->display, &major, &minor) == EGL_FALSE) {
		fprintf(stderr, "Failed to initialize EGL");
		return false;
	}

	const char *display_exts_str = eglQueryString(egl->display, EGL_EXTENSIONS);
	if (display_exts_str == NULL) {
		fprintf(stderr, "Failed to query EGL display extensions");
		return false;
	}

	if (check_egl_ext(display_exts_str, "EGL_KHR_image_base")) {
		egl->exts.KHR_image_base = true;
		load_egl_proc(&egl->procs.eglCreateImageKHR, "eglCreateImageKHR");
		load_egl_proc(&egl->procs.eglDestroyImageKHR, "eglDestroyImageKHR");
	}

	egl->exts.EXT_image_dma_buf_import =
		check_egl_ext(display_exts_str, "EGL_EXT_image_dma_buf_import");
	if (check_egl_ext(display_exts_str,
			"EGL_EXT_image_dma_buf_import_modifiers")) {
		egl->exts.EXT_image_dma_buf_import_modifiers = true;
		load_egl_proc(&egl->procs.eglQueryDmaBufFormatsEXT,
			"eglQueryDmaBufFormatsEXT");
		load_egl_proc(&egl->procs.eglQueryDmaBufModifiersEXT,
			"eglQueryDmaBufModifiersEXT");
	}

	egl->exts.EXT_create_context_robustness =
		check_egl_ext(display_exts_str, "EGL_EXT_create_context_robustness");

	const char *device_exts_str = NULL, *driver_name = NULL;
	if (egl->exts.EXT_device_query) {
		EGLAttrib device_attrib;
		if (!egl->procs.eglQueryDisplayAttribEXT(egl->display,
				EGL_DEVICE_EXT, &device_attrib)) {
			fprintf(stderr, "eglQueryDisplayAttribEXT(EGL_DEVICE_EXT) failed");
			return false;
		}
		egl->device = (EGLDeviceEXT)device_attrib;

		device_exts_str =
			egl->procs.eglQueryDeviceStringEXT(egl->device, EGL_EXTENSIONS);
		if (device_exts_str == NULL) {
			fprintf(stderr, "eglQueryDeviceStringEXT(EGL_EXTENSIONS) failed");
			return false;
		}

#ifdef EGL_DRIVER_NAME_EXT
		if (check_egl_ext(device_exts_str, "EGL_EXT_device_persistent_id")) {
			driver_name = egl->procs.eglQueryDeviceStringEXT(egl->device,
				EGL_DRIVER_NAME_EXT);
		}
#endif

		egl->exts.EXT_device_drm =
			check_egl_ext(device_exts_str, "EGL_EXT_device_drm");
		egl->exts.EXT_device_drm_render_node =
			check_egl_ext(device_exts_str, "EGL_EXT_device_drm_render_node");

		// The only way a non-DRM device is selected is when the user
		// explicitly picks software rendering
		if (check_egl_ext(device_exts_str, "EGL_MESA_device_software")) {
			if (allow_software || wyo_env_parse_bool_common("WLR_RENDERER_ALLOW_SOFTWARE")) {
				fprintf(stderr, "Using software rendering");
			} else {
				fprintf(stderr, "Software rendering detected, please use "
					"the WLR_RENDERER_ALLOW_SOFTWARE environment variable "
					"to proceed");
				return false;
			}
		}
	}

	if (!check_egl_ext(display_exts_str, "EGL_KHR_no_config_context") &&
			!check_egl_ext(display_exts_str, "EGL_MESA_configless_context")) {
		fprintf(stderr, "EGL_KHR_no_config_context or "
			"EGL_MESA_configless_context not supported");
		return false;
	}

	if (!check_egl_ext(display_exts_str, "EGL_KHR_surfaceless_context")) {
		fprintf(stderr, "EGL_KHR_surfaceless_context not supported");
		return false;
	}

	if (check_egl_ext(display_exts_str, "EGL_KHR_fence_sync") &&
			check_egl_ext(display_exts_str, "EGL_ANDROID_native_fence_sync")) {
		load_egl_proc(&egl->procs.eglCreateSyncKHR, "eglCreateSyncKHR");
		load_egl_proc(&egl->procs.eglDestroySyncKHR, "eglDestroySyncKHR");
		load_egl_proc(&egl->procs.eglDupNativeFenceFDANDROID,
			"eglDupNativeFenceFDANDROID");
	}

	if (check_egl_ext(display_exts_str, "EGL_KHR_wait_sync")) {
		load_egl_proc(&egl->procs.eglWaitSyncKHR, "eglWaitSyncKHR");
	}

	egl->exts.IMG_context_priority =
		check_egl_ext(display_exts_str, "EGL_IMG_context_priority");

	fprintf(stderr, "Using EGL %d.%d", (int)major, (int)minor);
	fprintf(stderr, "Supported EGL display extensions: %s", display_exts_str);
	if (device_exts_str != NULL) {
		fprintf(stderr, "Supported EGL device extensions: %s", device_exts_str);
	}
	fprintf(stderr, "EGL vendor: %s", eglQueryString(egl->display, EGL_VENDOR));
	if (driver_name != NULL) {
		fprintf(stderr, "EGL driver name: %s", driver_name);
	}

	init_dmabuf_formats(egl);

	return true;
}

static bool egl_init(struct wlr_egl *egl, EGLenum platform,
		void *remote_display, bool allow_software) {
	EGLint display_attribs[3] = {0};
	size_t display_attribs_len = 0;

	if (egl->exts.KHR_display_reference) {
		display_attribs[display_attribs_len++] = EGL_TRACK_REFERENCES_KHR;
		display_attribs[display_attribs_len++] = EGL_TRUE;
	}

	display_attribs[display_attribs_len++] = EGL_NONE;
	assert(display_attribs_len <= sizeof(display_attribs) / sizeof(display_attribs[0]));

	EGLDisplay display = egl->procs.eglGetPlatformDisplayEXT(platform,
		remote_display, display_attribs);
	if (display == EGL_NO_DISPLAY) {
		fprintf(stderr, "Failed to create EGL display");
		return false;
	}

	if (!egl_init_display(egl, display, allow_software)) {
		if (egl->exts.KHR_display_reference) {
			eglTerminate(display);
		}
		return false;
	}

	size_t atti = 0;
	EGLint attribs[7];
	attribs[atti++] = EGL_CONTEXT_CLIENT_VERSION;
	attribs[atti++] = 2;

	// Request a high priority context if possible
	// TODO: only do this if we're running as the DRM master
	bool request_high_priority = egl->exts.IMG_context_priority;

	// Try to reschedule all of our rendering to be completed first. If it
	// fails, it will fallback to the default priority (MEDIUM).
	if (request_high_priority) {
		attribs[atti++] = EGL_CONTEXT_PRIORITY_LEVEL_IMG;
		attribs[atti++] = EGL_CONTEXT_PRIORITY_HIGH_IMG;
	}

	if (egl->exts.EXT_create_context_robustness) {
		attribs[atti++] = EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY_EXT;
		attribs[atti++] = EGL_LOSE_CONTEXT_ON_RESET_EXT;
	}

	attribs[atti++] = EGL_NONE;
	assert(atti <= sizeof(attribs)/sizeof(attribs[0]));

	egl->context = eglCreateContext(egl->display, EGL_NO_CONFIG_KHR,
		EGL_NO_CONTEXT, attribs);
	if (egl->context == EGL_NO_CONTEXT) {
		fprintf(stderr, "Failed to create EGL context");
		return false;
	}

	if (request_high_priority) {
		EGLint priority = EGL_CONTEXT_PRIORITY_MEDIUM_IMG;
		eglQueryContext(egl->display, egl->context,
			EGL_CONTEXT_PRIORITY_LEVEL_IMG, &priority);
		if (priority != EGL_CONTEXT_PRIORITY_HIGH_IMG) {
			fprintf(stderr, "Failed to obtain a high priority context");
		} else {
			fprintf(stderr, "Obtained high priority context");
		}
	}

	return true;
}

static bool device_has_name(const drmDevice *device, const char *name);

static EGLDeviceEXT get_egl_device_from_drm_fd(struct wlr_egl *egl,
		int drm_fd) {
	if (egl->procs.eglQueryDevicesEXT == NULL) {
		fprintf(stderr, "EGL_EXT_device_enumeration not supported");
		return EGL_NO_DEVICE_EXT;
	} else if (!egl->exts.EXT_device_query) {
		fprintf(stderr, "EGL_EXT_device_query not supported");
		return EGL_NO_DEVICE_EXT;
	}

	EGLint nb_devices = 0;
	if (!egl->procs.eglQueryDevicesEXT(0, NULL, &nb_devices)) {
		fprintf(stderr, "Failed to query EGL devices");
		return EGL_NO_DEVICE_EXT;
	}

	EGLDeviceEXT *devices = calloc(nb_devices, sizeof(*devices));
	if (devices == NULL) {
		fprintf(stderr, "Failed to allocate EGL device list");
		return EGL_NO_DEVICE_EXT;
	}

	if (!egl->procs.eglQueryDevicesEXT(nb_devices, devices, &nb_devices)) {
		fprintf(stderr, "Failed to query EGL devices");
		free(devices);
		return EGL_NO_DEVICE_EXT;
	}

	drmDevice *selected_drm_device = NULL;
	if (drm_fd >= 0) {
		int ret = drmGetDevice(drm_fd, &selected_drm_device);
		if (ret < 0) {
			fprintf(stderr, "Failed to get DRM device: %s", strerror(-ret));
			free(devices);
			return EGL_NO_DEVICE_EXT;
		}
	}

	EGLDeviceEXT egl_device = NULL;
	for (int i = 0; i < nb_devices; i++) {
		const char *device_exts_str = egl->procs.eglQueryDeviceStringEXT(devices[i], EGL_EXTENSIONS);
		if (device_exts_str == NULL) {
			fprintf(stderr, "eglQueryDeviceStringEXT(EGL_EXTENSIONS) failed");
			continue;
		}

		const char *egl_device_name = NULL;
		if (check_egl_ext(device_exts_str, "EGL_EXT_device_drm")) {
			egl_device_name = egl->procs.eglQueryDeviceStringEXT(devices[i], EGL_DRM_DEVICE_FILE_EXT);
			if (egl_device_name == NULL) {
				fprintf(stderr, "eglQueryDeviceStringEXT(EGL_DRM_DEVICE_FILE_EXT) failed");
				continue;
			}
		}

		bool is_software = check_egl_ext(device_exts_str, "EGL_MESA_device_software");

		bool found;
		if (selected_drm_device != NULL) {
			found = egl_device_name != NULL && device_has_name(selected_drm_device, egl_device_name);
		} else {
			found = is_software;
		}
		if (found) {
			if (egl_device_name != NULL) {
				fprintf(stderr, "Using EGL device %s", egl_device_name);
			}
			egl_device = devices[i];
			break;
		}
	}

	drmFreeDevice(&selected_drm_device);
	free(devices);

	return egl_device;
}

static int open_render_node(int drm_fd) {
	char *render_name = drmGetRenderDeviceNameFromFd(drm_fd);
	if (render_name == NULL) {
		// This can happen on split render/display platforms, fallback to
		// primary node
		render_name = drmGetPrimaryDeviceNameFromFd(drm_fd);
		if (render_name == NULL) {
			fprintf(stderr, "drmGetPrimaryDeviceNameFromFd failed");
			return -1;
		}
		fprintf(stderr, "DRM device '%s' has no render node, "
			"falling back to primary node", render_name);
	}

	int render_fd = open(render_name, O_RDWR | O_CLOEXEC);
	if (render_fd < 0) {
		fprintf(stderr, "Failed to open DRM node '%s'", render_name);
	}
	free(render_name);
	return render_fd;
}

struct wlr_egl *wyo_egl_create_with_drm_fd(int drm_fd) {
	bool allow_software = drm_fd < 0;

	struct wlr_egl *egl = egl_create();
	if (egl == NULL) {
		fprintf(stderr, "Failed to create EGL context");
		return NULL;
	}

	if (egl->exts.EXT_platform_device) {
		/*
		 * Search for the EGL device matching the DRM fd using the
		 * EXT_device_enumeration extension.
		 */
		EGLDeviceEXT egl_device = get_egl_device_from_drm_fd(egl, drm_fd);
		if (egl_device != EGL_NO_DEVICE_EXT) {
			if (egl_init(egl, EGL_PLATFORM_DEVICE_EXT, egl_device, allow_software)) {
				fprintf(stderr, "Using EGL_PLATFORM_DEVICE_EXT");
				return egl;
			}
			goto error;
		}
		/* Falls back on GBM in case the device was not found */
	} else {
		fprintf(stderr, "EXT_platform_device not supported");
	}

	if (egl->exts.KHR_platform_gbm && drm_fd >= 0) {
		int gbm_fd = open_render_node(drm_fd);
		if (gbm_fd < 0) {
			fprintf(stderr, "Failed to open DRM render node");
			goto error;
		}

		egl->gbm_device = gbm_create_device(gbm_fd);
		if (!egl->gbm_device) {
			close(gbm_fd);
			fprintf(stderr, "Failed to create GBM device");
			goto error;
		}

		if (egl_init(egl, EGL_PLATFORM_GBM_KHR, egl->gbm_device, allow_software)) {
			fprintf(stderr, "Using EGL_PLATFORM_GBM_KHR");
			return egl;
		}

		gbm_device_destroy(egl->gbm_device);
		close(gbm_fd);
	} else {
		fprintf(stderr, "KHR_platform_gbm not supported");
	}

error:
	fprintf(stderr, "Failed to initialize EGL context");
	free(egl);
	eglReleaseThread();
	return NULL;
}

void wyo_egl_destroy(struct wlr_egl *egl) {
	if (egl == NULL) {
		return;
	}

	wyo_drm_format_set_finish(&egl->dmabuf_render_formats);
	wyo_drm_format_set_finish(&egl->dmabuf_texture_formats);

	eglMakeCurrent(egl->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(egl->display, egl->context);

	if (egl->exts.KHR_display_reference) {
		eglTerminate(egl->display);
	}

	eglReleaseThread();

	if (egl->gbm_device) {
		int gbm_fd = gbm_device_get_fd(egl->gbm_device);
		gbm_device_destroy(egl->gbm_device);
		close(gbm_fd);
	}

	free(egl);
}

EGLDisplay wyo_egl_get_display(struct wlr_egl *egl) {
	return egl->display;
}

EGLContext wyo_egl_get_context(struct wlr_egl *egl) {
	return egl->context;
}

bool wyo_egl_destroy_image(struct wlr_egl *egl, EGLImage image) {
	if (!egl->exts.KHR_image_base) {
		return false;
	}
	if (!image) {
		return true;
	}
	return egl->procs.eglDestroyImageKHR(egl->display, image);
}

bool wyo_egl_make_current(struct wlr_egl *egl,
		struct wlr_egl_context *save_context) {
	if (save_context != NULL) {
		save_context->display = eglGetCurrentDisplay();
		save_context->context = eglGetCurrentContext();
		save_context->draw_surface = eglGetCurrentSurface(EGL_DRAW);
		save_context->read_surface = eglGetCurrentSurface(EGL_READ);
	}
	if (!eglMakeCurrent(egl->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
			egl->context)) {
		fprintf(stderr, "eglMakeCurrent failed");
		return false;
	}
	return true;
}

bool wyo_egl_unset_current(struct wlr_egl *egl) {
	if (!eglMakeCurrent(egl->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
			EGL_NO_CONTEXT)) {
		fprintf(stderr, "eglMakeCurrent failed");
		return false;
	}
	return true;
}

bool wyo_egl_restore_context(struct wlr_egl_context *context) {
	// If the saved context is a null-context, we must use the current
	// display instead of the saved display because eglMakeCurrent() can't
	// handle EGL_NO_DISPLAY.
	EGLDisplay display = context->display == EGL_NO_DISPLAY ?
		eglGetCurrentDisplay() : context->display;

	// If the current display is also EGL_NO_DISPLAY, we assume that there
	// is currently no context set and no action needs to be taken to unset
	// the context.
	if (display == EGL_NO_DISPLAY) {
		return true;
	}

	return eglMakeCurrent(display, context->draw_surface,
			context->read_surface, context->context);
}

EGLImageKHR wyo_egl_create_image_from_dmabuf(struct wlr_egl *egl,
		struct wlr_dmabuf_attributes *attributes, bool *external_only) {
	if (!egl->exts.KHR_image_base || !egl->exts.EXT_image_dma_buf_import) {
		fprintf(stderr, "dmabuf import extension not present");
		return NULL;
	}

	if (attributes->modifier != DRM_FORMAT_MOD_INVALID &&
			attributes->modifier != DRM_FORMAT_MOD_LINEAR &&
			!egl->has_modifiers) {
		fprintf(stderr, "EGL implementation doesn't support modifiers");
		return NULL;
	}

	unsigned int atti = 0;
	EGLint attribs[50];
	attribs[atti++] = EGL_WIDTH;
	attribs[atti++] = attributes->width;
	attribs[atti++] = EGL_HEIGHT;
	attribs[atti++] = attributes->height;
	attribs[atti++] = EGL_LINUX_DRM_FOURCC_EXT;
	attribs[atti++] = attributes->format;

	struct {
		EGLint fd;
		EGLint offset;
		EGLint pitch;
		EGLint mod_lo;
		EGLint mod_hi;
	} attr_names[WLR_DMABUF_MAX_PLANES] = {
		{
			EGL_DMA_BUF_PLANE0_FD_EXT,
			EGL_DMA_BUF_PLANE0_OFFSET_EXT,
			EGL_DMA_BUF_PLANE0_PITCH_EXT,
			EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
			EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT
		}, {
			EGL_DMA_BUF_PLANE1_FD_EXT,
			EGL_DMA_BUF_PLANE1_OFFSET_EXT,
			EGL_DMA_BUF_PLANE1_PITCH_EXT,
			EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
			EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT
		}, {
			EGL_DMA_BUF_PLANE2_FD_EXT,
			EGL_DMA_BUF_PLANE2_OFFSET_EXT,
			EGL_DMA_BUF_PLANE2_PITCH_EXT,
			EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT,
			EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT
		}, {
			EGL_DMA_BUF_PLANE3_FD_EXT,
			EGL_DMA_BUF_PLANE3_OFFSET_EXT,
			EGL_DMA_BUF_PLANE3_PITCH_EXT,
			EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT,
			EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT
		}
	};

	for (int i = 0; i < attributes->n_planes; i++) {
		attribs[atti++] = attr_names[i].fd;
		attribs[atti++] = attributes->fd[i];
		attribs[atti++] = attr_names[i].offset;
		attribs[atti++] = attributes->offset[i];
		attribs[atti++] = attr_names[i].pitch;
		attribs[atti++] = attributes->stride[i];
		if (egl->has_modifiers &&
				attributes->modifier != DRM_FORMAT_MOD_INVALID) {
			attribs[atti++] = attr_names[i].mod_lo;
			attribs[atti++] = attributes->modifier & 0xFFFFFFFF;
			attribs[atti++] = attr_names[i].mod_hi;
			attribs[atti++] = attributes->modifier >> 32;
		}
	}

	// Our clients don't expect our usage to trash the buffer contents
	attribs[atti++] = EGL_IMAGE_PRESERVED_KHR;
	attribs[atti++] = EGL_TRUE;

	attribs[atti++] = EGL_NONE;
	assert(atti <= sizeof(attribs)/sizeof(attribs[0]));

	EGLImageKHR image = egl->procs.eglCreateImageKHR(egl->display, EGL_NO_CONTEXT,
		EGL_LINUX_DMA_BUF_EXT, NULL, attribs);
	if (image == EGL_NO_IMAGE_KHR) {
		fprintf(stderr, "eglCreateImageKHR failed");
		return EGL_NO_IMAGE_KHR;
	}

	*external_only = !wyo_drm_format_set_has(&egl->dmabuf_render_formats,
		attributes->format, attributes->modifier);
	return image;
}

static int get_egl_dmabuf_formats(struct wlr_egl *egl, EGLint **formats) {
	if (!egl->exts.EXT_image_dma_buf_import) {
		fprintf(stderr, "DMA-BUF import extension not present");
		return -1;
	}

	// when we only have the image_dmabuf_import extension we can't query
	// which formats are supported. These two are on almost always
	// supported; it's the intended way to just try to create buffers.
	// Just a guess but better than not supporting dmabufs at all,
	// given that the modifiers extension isn't supported everywhere.
	if (!egl->exts.EXT_image_dma_buf_import_modifiers) {
		static const EGLint fallback_formats[] = {
			DRM_FORMAT_ARGB8888,
			DRM_FORMAT_XRGB8888,
		};
		int num = sizeof(fallback_formats) / sizeof(fallback_formats[0]);

		*formats = calloc(num, sizeof(**formats));
		if (!*formats) {
			fprintf(stderr, "Allocation failed");
			return -1;
		}

		memcpy(*formats, fallback_formats, num * sizeof(**formats));
		return num;
	}

	EGLint num;
	if (!egl->procs.eglQueryDmaBufFormatsEXT(egl->display, 0, NULL, &num)) {
		fprintf(stderr, "Failed to query number of dmabuf formats");
		return -1;
	}

	*formats = calloc(num, sizeof(**formats));
	if (*formats == NULL) {
		fprintf(stderr, "Allocation failed: %s", strerror(errno));
		return -1;
	}

	if (!egl->procs.eglQueryDmaBufFormatsEXT(egl->display, num, *formats, &num)) {
		fprintf(stderr, "Failed to query dmabuf format");
		free(*formats);
		return -1;
	}
	return num;
}

static int get_egl_dmabuf_modifiers(struct wlr_egl *egl, EGLint format,
		uint64_t **modifiers, EGLBoolean **external_only) {
	*modifiers = NULL;
	*external_only = NULL;

	if (!egl->exts.EXT_image_dma_buf_import) {
		fprintf(stderr, "DMA-BUF extension not present");
		return -1;
	}
	if (!egl->exts.EXT_image_dma_buf_import_modifiers) {
		return 0;
	}

	EGLint num;
	if (!egl->procs.eglQueryDmaBufModifiersEXT(egl->display, format, 0,
			NULL, NULL, &num)) {
		fprintf(stderr, "Failed to query dmabuf number of modifiers");
		return -1;
	}
	if (num == 0) {
		return 0;
	}

	*modifiers = calloc(num, sizeof(**modifiers));
	if (*modifiers == NULL) {
		fprintf(stderr, "Allocation failed");
		return -1;
	}
	*external_only = calloc(num, sizeof(**external_only));
	if (*external_only == NULL) {
		fprintf(stderr, "Allocation failed");
		free(*modifiers);
		*modifiers = NULL;
		return -1;
	}

	if (!egl->procs.eglQueryDmaBufModifiersEXT(egl->display, format, num,
			*modifiers, *external_only, &num)) {
		fprintf(stderr, "Failed to query dmabuf modifiers");
		free(*modifiers);
		free(*external_only);
		return -1;
	}
	return num;
}

const struct wlr_drm_format_set *wyo_egl_get_dmabuf_texture_formats(
		struct wlr_egl *egl) {
	return &egl->dmabuf_texture_formats;
}

const struct wlr_drm_format_set *wyo_egl_get_dmabuf_render_formats(
		struct wlr_egl *egl) {
	return &egl->dmabuf_render_formats;
}

static bool device_has_name(const drmDevice *device, const char *name) {
	for (size_t i = 0; i < DRM_NODE_MAX; i++) {
		if (!(device->available_nodes & (1 << i))) {
			continue;
		}
		if (strcmp(device->nodes[i], name) == 0) {
			return true;
		}
	}
	return false;
}

static char *get_render_name(const char *name) {
	uint32_t flags = 0;
	int devices_len = drmGetDevices2(flags, NULL, 0);
	if (devices_len < 0) {
		fprintf(stderr, "drmGetDevices2 failed: %s", strerror(-devices_len));
		return NULL;
	}
	drmDevice **devices = calloc(devices_len, sizeof(*devices));
	if (devices == NULL) {
		fprintf(stderr, "Allocation failed");
		return NULL;
	}
	devices_len = drmGetDevices2(flags, devices, devices_len);
	if (devices_len < 0) {
		free(devices);
		fprintf(stderr, "drmGetDevices2 failed: %s", strerror(-devices_len));
		return NULL;
	}

	const drmDevice *match = NULL;
	for (int i = 0; i < devices_len; i++) {
		if (device_has_name(devices[i], name)) {
			match = devices[i];
			break;
		}
	}

	char *render_name = NULL;
	if (match == NULL) {
		fprintf(stderr, "Cannot find DRM device %s", name);
	} else if (!(match->available_nodes & (1 << DRM_NODE_RENDER))) {
		// Likely a split display/render setup. Pick the primary node and hope
		// Mesa will open the right render node under-the-hood.
		fprintf(stderr, "DRM device %s has no render node, "
			"falling back to primary node", name);
		assert(match->available_nodes & (1 << DRM_NODE_PRIMARY));
		render_name = strdup(match->nodes[DRM_NODE_PRIMARY]);
	} else {
		render_name = strdup(match->nodes[DRM_NODE_RENDER]);
	}

	for (int i = 0; i < devices_len; i++) {
		drmFreeDevice(&devices[i]);
	}
	free(devices);

	return render_name;
}

static int dup_egl_device_drm_fd(struct wlr_egl *egl) {
	if (egl->device == EGL_NO_DEVICE_EXT || (!egl->exts.EXT_device_drm &&
			!egl->exts.EXT_device_drm_render_node)) {
		return -1;
	}

	char *render_name = NULL;
#ifdef EGL_EXT_device_drm_render_node
	if (egl->exts.EXT_device_drm_render_node) {
		const char *name = egl->procs.eglQueryDeviceStringEXT(egl->device,
			EGL_DRM_RENDER_NODE_FILE_EXT);
		if (name == NULL) {
			fprintf(stderr, "EGL device has no render node");
			return -1;
		}
		render_name = strdup(name);
	}
#endif

	if (render_name == NULL) {
		const char *primary_name = egl->procs.eglQueryDeviceStringEXT(egl->device,
			EGL_DRM_DEVICE_FILE_EXT);
		if (primary_name == NULL) {
			fprintf(stderr,
				"eglQueryDeviceStringEXT(EGL_DRM_DEVICE_FILE_EXT) failed");
			return -1;
		}

		render_name = get_render_name(primary_name);
		if (render_name == NULL) {
			fprintf(stderr, "Can't find render node name for device %s",
				primary_name);
			return -1;
		}
	}

	int render_fd = open(render_name, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (render_fd < 0) {
		fprintf(stderr, "Failed to open DRM render node %s",
			render_name);
		free(render_name);
		return -1;
	}
	free(render_name);

	return render_fd;
}

int wyo_egl_dup_drm_fd(struct wlr_egl *egl) {
	int fd = dup_egl_device_drm_fd(egl);
	if (fd >= 0) {
		return fd;
	}

	// Fallback to GBM's FD if we can't use EGLDevice
	if (egl->gbm_device == NULL) {
		return -1;
	}

	fd = fcntl(gbm_device_get_fd(egl->gbm_device), F_DUPFD_CLOEXEC, 0);
	if (fd < 0) {
		fprintf(stderr, "Failed to dup GBM FD");
	}
	return fd;
}

EGLSyncKHR wyo_egl_create_sync(struct wlr_egl *egl, int fence_fd) {
	if (!egl->procs.eglCreateSyncKHR) {
		return EGL_NO_SYNC_KHR;
	}

	EGLint attribs[3] = { EGL_NONE };
	int dup_fd = -1;
	if (fence_fd >= 0) {
		dup_fd = fcntl(fence_fd, F_DUPFD_CLOEXEC, 0);
		if (dup_fd < 0) {
			fprintf(stderr, "dup failed");
			return EGL_NO_SYNC_KHR;
		}

		attribs[0] = EGL_SYNC_NATIVE_FENCE_FD_ANDROID;
		attribs[1] = dup_fd;
		attribs[2] = EGL_NONE;
	}

	EGLSyncKHR sync = egl->procs.eglCreateSyncKHR(egl->display,
		EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
	if (sync == EGL_NO_SYNC_KHR) {
		fprintf(stderr, "eglCreateSyncKHR failed");
		if (dup_fd >= 0) {
			close(dup_fd);
		}
	}
	return sync;
}

void wyo_egl_destroy_sync(struct wlr_egl *egl, EGLSyncKHR sync) {
	if (sync == EGL_NO_SYNC_KHR) {
		return;
	}
	assert(egl->procs.eglDestroySyncKHR);
	if (egl->procs.eglDestroySyncKHR(egl->display, sync) != EGL_TRUE) {
		fprintf(stderr, "eglDestroySyncKHR failed");
	}
}

int wyo_egl_dup_fence_fd(struct wlr_egl *egl, EGLSyncKHR sync) {
	if (!egl->procs.eglDupNativeFenceFDANDROID) {
		return -1;
	}

	int fd = egl->procs.eglDupNativeFenceFDANDROID(egl->display, sync);
	if (fd == EGL_NO_NATIVE_FENCE_FD_ANDROID) {
		fprintf(stderr, "eglDupNativeFenceFDANDROID failed");
		return -1;
	}

	return fd;
}

bool wyo_egl_wait_sync(struct wlr_egl *egl, EGLSyncKHR sync) {
	if (egl->procs.eglWaitSyncKHR(egl->display, sync, 0) != EGL_TRUE) {
		fprintf(stderr, "eglWaitSyncKHR failed");
		return false;
	}
	return true;
}

#pragma GCC diagnostic pop

/* GLES2 renderer, ported in-tree from wlroots 0.20.2 (MIT). */
/* Shader sources, embedded from wlroots gles2 shaders (MIT). */

/* Input color transform shader (wyowm addition): linearize with the
 * inverse EOTF of the source transfer function, convert primaries to
 * sRGB with a 3x3 matrix (absolute colorimetric), re-encode as sRGB.
 * Range expansion (limited -> full) is applied before linearization.
 * BT.1886 uses the black-level-0 simplification pow(x, 2.4). PQ values
 * are normalized to [0,1] as a fraction of 10000 cd/m2 - no tone mapping
 * is performed, out-of-gamut results are clamped. */
static const char tex_rgba_ct_frag_src[] =
"#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
"precision highp float;\n"
"#else\n"
"precision mediump float;\n"
"#endif\n"
"\n"
"varying vec2 v_texcoord;\n"
"uniform sampler2D tex;\n"
"uniform float alpha;\n"
"uniform mat3 color_mat;\n"
"uniform mat3 ycbcr_mat;\n"
"uniform int tf_mode;\n"
"uniform int encoding_mode;\n"
"uniform vec2 range_params;\n"
"uniform vec2 chroma_params;\n"
"uniform float premultiplied;\n"
"uniform float corner_radius;\n"
"uniform vec2 dst_size;\n"
"varying vec2 v_uv;\n"
"\n"
"float corner_mask(vec2 uv) {\n"
"\tvec2 p = uv * dst_size;\n"
"\tvec2 q = abs(p - dst_size * 0.5) - (dst_size * 0.5 - corner_radius);\n"
"\tfloat d = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - corner_radius;\n"
"\treturn smoothstep(0.5, -0.5, d);\n"
"}\n"
"float pq_inv_eotf(float x) {\n"
"\tx = clamp(x, 0.0, 1.0);\n"
"\tfloat ep = pow(x, 1.0 / 78.84375);\n"
"\tfloat num = max(ep - 0.8359375, 0.0);\n"
"\tfloat den = 18.8515625 - 18.6875 * ep;\n"
"\treturn pow(num / den, 1.0 / 0.1593017578125);\n"
"}\n"

"float inv_eotf(float x) {\n"
"\tx = clamp(x, 0.0, 1.0);\n"
"\tif (tf_mode == 0) {\n"
"\t\treturn x <= 0.04045 ? x / 12.92 : pow((x + 0.055) / 1.055, 2.4);\n"
"\t} else if (tf_mode == 1) {\n"
"\t\treturn pq_inv_eotf(x);\n"
"\t} else if (tf_mode == 2) {\n"
"\t\treturn x;\n"
"\t} else if (tf_mode == 4) {\n"
"\t\treturn pow(x, 2.4);\n"
"\t}\n"
"\treturn pow(x, 2.2);\n"
"}\n"
"\n"
"float srgb_encode(float x) {\n"
"\tx = clamp(x, 0.0, 1.0);\n"
"\treturn x <= 0.0031308 ? 12.92 * x : 1.055 * pow(x, 1.0 / 2.4) - 0.055;\n"
"}\n"
"\n"
"void main() {\n"
"\tvec4 c = texture2D(tex, v_texcoord);\n"
"\tvec3 rgb;\n"
"\tif (encoding_mode == 7) {\n"
"\t\t// BT.2020CL: chroma offsets are relative to nonlinear Y';\n"
"\t\t// coefficients switch on chroma sign (BT.2020 Table 5).\n"
"\t\tfloat Yp = clamp(c.r * range_params.x + range_params.y, 0.0, 1.0);\n"
"\t\tfloat Cbc = c.g * chroma_params.x + chroma_params.y;\n"
"\t\tfloat Crc = c.b * chroma_params.x + chroma_params.y;\n"
"\t\tfloat Rp = Yp + Crc * (Crc <= 0.0 ? 1.7184 : 0.9936);\n"
"\t\tfloat Bp = Yp + Cbc * (Cbc <= 0.0 ? 1.9404 : 1.5816);\n"
"\t\tvec3 lin = vec3(inv_eotf(Rp), 0.0, inv_eotf(Bp));\n"
"\t\tlin.g = (inv_eotf(Yp) - 0.0593 * lin.b - 0.2627 * lin.r) / 0.6780;\n"
"\t\trgb = color_mat * lin;\n"
"\t} else if (encoding_mode == 6) {\n"
"\t\t// ICTCP: ycbcr_mat = ICtCp->L'M'S', color_mat is precombined\n"
"\t\t// LMS->RGB * primaries (CPU); result is linear light.\n"
"\t\tvec3 ycc = vec3(\n"
"\t\t\tclamp(c.r * range_params.x + range_params.y, 0.0, 1.0),\n"
"\t\t\tc.g * chroma_params.x + chroma_params.y,\n"
"\t\t\tc.b * chroma_params.x + chroma_params.y);\n"
"\t\tvec3 lms_p = ycbcr_mat * ycc;\n"
"\t\tvec3 lms = vec3(pq_inv_eotf(lms_p.r), pq_inv_eotf(lms_p.g), pq_inv_eotf(lms_p.b));\n"
"\t\trgb = color_mat * lms;\n"
"\t} else if (encoding_mode != 0) {\n"
"\t\tvec3 ycc = vec3(\n"
"\t\t\tclamp(c.r * range_params.x + range_params.y, 0.0, 1.0),\n"
"\t\t\tc.g * chroma_params.x + chroma_params.y,\n"
"\t\t\tc.b * chroma_params.x + chroma_params.y);\n"
"\t\trgb = ycbcr_mat * ycc;\n"
"\t} else {\n"
"\t\trgb = c.rgb;\n"
"\t\tif (premultiplied > 0.5 && c.a > 0.0) {\n"
"\t\t\trgb /= c.a;\n"
"\t\t}\n"
"\t\trgb = clamp(rgb * range_params.x + range_params.y, 0.0, 1.0);\n"
"\t}\n"
"\tif (encoding_mode != 6 && encoding_mode != 7) {\n"
"\t\trgb = vec3(inv_eotf(rgb.r), inv_eotf(rgb.g), inv_eotf(rgb.b));\n"
"\t\trgb = color_mat * rgb;\n"
"\t}\n"
"\trgb = vec3(srgb_encode(rgb.r), srgb_encode(rgb.g), srgb_encode(rgb.b));\n"
"\tif (premultiplied > 0.5 && encoding_mode == 0) {\n"
"\t\trgb *= c.a;\n"
"\t}\n"
"\tvec4 out_col = vec4(rgb, c.a) * alpha;\n"
"\tif (corner_radius > 0.0) out_col *= corner_mask(v_uv);\n"
"\tgl_FragColor = out_col;\n"
"}\n";

/* Same transform for GL_TEXTURE_EXTERNAL_OES (dmabuf/EGLImage) textures. */
static const char tex_ext_ct_frag_src[] =
"#extension GL_OES_EGL_image_external : require\n"
"#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
"precision highp float;\n"
"#else\n"
"precision mediump float;\n"
"#endif\n"
"\n"
"varying vec2 v_texcoord;\n"
"uniform samplerExternalOES tex;\n"
"uniform float alpha;\n"
"uniform mat3 color_mat;\n"
"uniform mat3 ycbcr_mat;\n"
"uniform int tf_mode;\n"
"uniform int encoding_mode;\n"
"uniform vec2 range_params;\n"
"uniform vec2 chroma_params;\n"
"uniform float premultiplied;\n"
"uniform float corner_radius;\n"
"uniform vec2 dst_size;\n"
"varying vec2 v_uv;\n"
"float corner_mask(vec2 uv) {\n"
"\tvec2 p = uv * dst_size;\n"
"\tvec2 q = abs(p - dst_size * 0.5) - (dst_size * 0.5 - corner_radius);\n"
"\tfloat d = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - corner_radius;\n"
"\treturn smoothstep(0.5, -0.5, d);\n"
"}\n"
"float pq_inv_eotf(float x) {\n"
"\tx = clamp(x, 0.0, 1.0);\n"
"\tfloat ep = pow(x, 1.0 / 78.84375);\n"
"\tfloat num = max(ep - 0.8359375, 0.0);\n"
"\tfloat den = 18.8515625 - 18.6875 * ep;\n"
"\treturn pow(num / den, 1.0 / 0.1593017578125);\n"
"}\n"

"float inv_eotf(float x) {\n"
"\tx = clamp(x, 0.0, 1.0);\n"
"\tif (tf_mode == 0) {\n"
"\t\treturn x <= 0.04045 ? x / 12.92 : pow((x + 0.055) / 1.055, 2.4);\n"
"\t} else if (tf_mode == 1) {\n"
"\t\treturn pq_inv_eotf(x);\n"
"\t} else if (tf_mode == 2) {\n"
"\t\treturn x;\n"
"\t} else if (tf_mode == 4) {\n"
"\t\treturn pow(x, 2.4);\n"
"\t}\n"
"\treturn pow(x, 2.2);\n"
"}\n"
"float srgb_encode(float x) {\n"
"\tx = clamp(x, 0.0, 1.0);\n"
"\treturn x <= 0.0031308 ? 12.92 * x : 1.055 * pow(x, 1.0 / 2.4) - 0.055;\n"
"}\n"
"void main() {\n"
"\tvec4 c = texture2D(tex, v_texcoord);\n"
"\tvec3 rgb;\n"
"\tif (encoding_mode == 7) {\n"
"\t\t// BT.2020CL: chroma offsets are relative to nonlinear Y';\n"
"\t\t// coefficients switch on chroma sign (BT.2020 Table 5).\n"
"\t\tfloat Yp = clamp(c.r * range_params.x + range_params.y, 0.0, 1.0);\n"
"\t\tfloat Cbc = c.g * chroma_params.x + chroma_params.y;\n"
"\t\tfloat Crc = c.b * chroma_params.x + chroma_params.y;\n"
"\t\tfloat Rp = Yp + Crc * (Crc <= 0.0 ? 1.7184 : 0.9936);\n"
"\t\tfloat Bp = Yp + Cbc * (Cbc <= 0.0 ? 1.9404 : 1.5816);\n"
"\t\tvec3 lin = vec3(inv_eotf(Rp), 0.0, inv_eotf(Bp));\n"
"\t\tlin.g = (inv_eotf(Yp) - 0.0593 * lin.b - 0.2627 * lin.r) / 0.6780;\n"
"\t\trgb = color_mat * lin;\n"
"\t} else if (encoding_mode == 6) {\n"
"\t\t// ICTCP: ycbcr_mat = ICtCp->L'M'S', color_mat is precombined\n"
"\t\t// LMS->RGB * primaries (CPU); result is linear light.\n"
"\t\tvec3 ycc = vec3(\n"
"\t\t\tclamp(c.r * range_params.x + range_params.y, 0.0, 1.0),\n"
"\t\t\tc.g * chroma_params.x + chroma_params.y,\n"
"\t\t\tc.b * chroma_params.x + chroma_params.y);\n"
"\t\tvec3 lms_p = ycbcr_mat * ycc;\n"
"\t\tvec3 lms = vec3(pq_inv_eotf(lms_p.r), pq_inv_eotf(lms_p.g), pq_inv_eotf(lms_p.b));\n"
"\t\trgb = color_mat * lms;\n"
"\t} else if (encoding_mode != 0) {\n"
"\t\tvec3 ycc = vec3(\n"
"\t\t\tclamp(c.r * range_params.x + range_params.y, 0.0, 1.0),\n"
"\t\t\tc.g * chroma_params.x + chroma_params.y,\n"
"\t\t\tc.b * chroma_params.x + chroma_params.y);\n"
"\t\trgb = ycbcr_mat * ycc;\n"
"\t} else {\n"
"\t\trgb = c.rgb;\n"
"\t\tif (premultiplied > 0.5 && c.a > 0.0) {\n"
"\t\t\trgb /= c.a;\n"
"\t\t}\n"
"\t\trgb = clamp(rgb * range_params.x + range_params.y, 0.0, 1.0);\n"
"\t}\n"
"\tif (encoding_mode != 6 && encoding_mode != 7) {\n"
"\t\trgb = vec3(inv_eotf(rgb.r), inv_eotf(rgb.g), inv_eotf(rgb.b));\n"
"\t\trgb = color_mat * rgb;\n"
"\t}\n"
"\trgb = vec3(srgb_encode(rgb.r), srgb_encode(rgb.g), srgb_encode(rgb.b));\n"
"\tif (premultiplied > 0.5 && encoding_mode == 0) {\n"
"\t\trgb *= c.a;\n"
"\t}\n"
"\tvec4 out_col = vec4(rgb, c.a) * alpha;\n"
"\tif (corner_radius > 0.0) out_col *= corner_mask(v_uv);\n"
"\tgl_FragColor = out_col;\n"
"}\n";
static const char common_vert_src[] = {0x75,0x6e,0x69,0x66,0x6f,0x72,0x6d,0x20,0x6d,0x61,0x74,0x33,0x20,0x70,0x72,0x6f,0x6a,0x3b,0x0a,0x75,0x6e,0x69,0x66,0x6f,0x72,0x6d,0x20,0x6d,0x61,0x74,0x33,0x20,0x74,0x65,0x78,0x5f,0x70,0x72,0x6f,0x6a,0x3b,0x0a,0x61,0x74,0x74,0x72,0x69,0x62,0x75,0x74,0x65,0x20,0x76,0x65,0x63,0x32,0x20,0x70,0x6f,0x73,0x3b,0x0a,0x76,0x61,0x72,0x79,0x69,0x6e,0x67,0x20,0x76,0x65,0x63,0x32,0x20,0x76,0x5f,0x74,0x65,0x78,0x63,0x6f,0x6f,0x72,0x64,0x3b,0x0a,0x76,0x61,0x72,0x79,0x69,0x6e,0x67,0x20,0x76,0x65,0x63,0x32,0x20,0x76,0x5f,0x75,0x76,0x3b,0x0a,0x0a,0x76,0x6f,0x69,0x64,0x20,0x6d,0x61,0x69,0x6e,0x28,0x29,0x20,0x7b,0x0a,0x09,0x76,0x65,0x63,0x33,0x20,0x70,0x6f,0x73,0x33,0x20,0x3d,0x20,0x76,0x65,0x63,0x33,0x28,0x70,0x6f,0x73,0x2c,0x20,0x31,0x2e,0x30,0x29,0x3b,0x0a,0x09,0x67,0x6c,0x5f,0x50,0x6f,0x73,0x69,0x74,0x69,0x6f,0x6e,0x20,0x3d,0x20,0x76,0x65,0x63,0x34,0x28,0x70,0x6f,0x73,0x33,0x20,0x2a,0x20,0x70,0x72,0x6f,0x6a,0x2c,0x20,0x31,0x2e,0x30,0x29,0x3b,0x0a,0x09,0x76,0x5f,0x74,0x65,0x78,0x63,0x6f,0x6f,0x72,0x64,0x20,0x3d,0x20,0x28,0x70,0x6f,0x73,0x33,0x20,0x2a,0x20,0x74,0x65,0x78,0x5f,0x70,0x72,0x6f,0x6a,0x29,0x2e,0x78,0x79,0x3b,0x0a,0x09,0x76,0x5f,0x75,0x76,0x20,0x3d,0x20,0x70,0x6f,0x73,0x3b,0x0a,0x7d,0x0a,0x00,0x00};
static const char quad_frag_src[] =
"#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
"precision highp float;\n"
"#else\n"
"precision mediump float;\n"
"#endif\n"
"\n"
"varying vec2 v_uv;\n"
"uniform vec4 color;\n"
"uniform float corner_radius;\n"
"uniform vec2 dst_size;\n"
"uniform float inner_inset;\n"
"uniform float inner_radius;\n"
"\n"
"float corner_mask(vec2 uv) {\n"
"\tvec2 p = uv * dst_size;\n"
"\tvec2 q = abs(p - dst_size * 0.5) - (dst_size * 0.5 - corner_radius);\n"
"\tfloat d = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - corner_radius;\n"
"\treturn smoothstep(0.5, -0.5, d);\n"
"}\n"
"\n"
"void main() {\n"
"\tif (corner_radius > 0.0 || inner_inset > 0.0) {\n"
"\t\tfloat m = corner_radius > 0.0 ? corner_mask(v_uv) : 1.0;\n"
"\t\tif (inner_inset > 0.0) {\n"
"\t\t\tvec2 ip = v_uv * dst_size - inner_inset;\n"
"\t\t\tvec2 isz = dst_size - inner_inset * 2.0;\n"
"\t\t\tvec2 q = abs(ip - isz * 0.5) - (isz * 0.5 - inner_radius);\n"
"\t\t\tfloat d = length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - inner_radius;\n"
"\t\t\tm *= 1.0 - smoothstep(0.5, -0.5, d);\n"
"\t\t}\n"
"\t\tgl_FragColor = vec4(color.rgb * color.a * m, color.a * m);\n"
"\t} else {\n"
"\t\tgl_FragColor = color;\n"
"\t}\n"
"}\n";
static const char tex_rgba_frag_src[] = {0x23,0x69,0x66,0x64,0x65,0x66,0x20,0x47,0x4c,0x5f,0x46,0x52,0x41,0x47,0x4d,0x45,0x4e,0x54,0x5f,0x50,0x52,0x45,0x43,0x49,0x53,0x49,0x4f,0x4e,0x5f,0x48,0x49,0x47,0x48,0x0a,0x70,0x72,0x65,0x63,0x69,0x73,0x69,0x6f,0x6e,0x20,0x68,0x69,0x67,0x68,0x70,0x20,0x66,0x6c,0x6f,0x61,0x74,0x3b,0x0a,0x23,0x65,0x6c,0x73,0x65,0x0a,0x70,0x72,0x65,0x63,0x69,0x73,0x69,0x6f,0x6e,0x20,0x6d,0x65,0x64,0x69,0x75,0x6d,0x70,0x20,0x66,0x6c,0x6f,0x61,0x74,0x3b,0x0a,0x23,0x65,0x6e,0x64,0x69,0x66,0x0a,0x0a,0x76,0x61,0x72,0x79,0x69,0x6e,0x67,0x20,0x76,0x65,0x63,0x32,0x20,0x76,0x5f,0x74,0x65,0x78,0x63,0x6f,0x6f,0x72,0x64,0x3b,0x0a,0x76,0x61,0x72,0x79,0x69,0x6e,0x67,0x20,0x76,0x65,0x63,0x32,0x20,0x76,0x5f,0x75,0x76,0x3b,0x0a,0x75,0x6e,0x69,0x66,0x6f,0x72,0x6d,0x20,0x66,0x6c,0x6f,0x61,0x74,0x20,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x72,0x61,0x64,0x69,0x75,0x73,0x3b,0x0a,0x75,0x6e,0x69,0x66,0x6f,0x72,0x6d,0x20,0x76,0x65,0x63,0x32,0x20,0x64,0x73,0x74,0x5f,0x73,0x69,0x7a,0x65,0x3b,0x0a,0x0a,0x66,0x6c,0x6f,0x61,0x74,0x20,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x6d,0x61,0x73,0x6b,0x28,0x76,0x65,0x63,0x32,0x20,0x75,0x76,0x29,0x20,0x7b,0x0a,0x09,0x76,0x65,0x63,0x32,0x20,0x70,0x20,0x3d,0x20,0x75,0x76,0x20,0x2a,0x20,0x64,0x73,0x74,0x5f,0x73,0x69,0x7a,0x65,0x3b,0x0a,0x09,0x76,0x65,0x63,0x32,0x20,0x71,0x20,0x3d,0x20,0x61,0x62,0x73,0x28,0x70,0x20,0x2d,0x20,0x64,0x73,0x74,0x5f,0x73,0x69,0x7a,0x65,0x20,0x2a,0x20,0x30,0x2e,0x35,0x29,0x20,0x2d,0x20,0x28,0x64,0x73,0x74,0x5f,0x73,0x69,0x7a,0x65,0x20,0x2a,0x20,0x30,0x2e,0x35,0x20,0x2d,0x20,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x72,0x61,0x64,0x69,0x75,0x73,0x29,0x3b,0x0a,0x09,0x66,0x6c,0x6f,0x61,0x74,0x20,0x64,0x20,0x3d,0x20,0x6c,0x65,0x6e,0x67,0x74,0x68,0x28,0x6d,0x61,0x78,0x28,0x71,0x2c,0x20,0x76,0x65,0x63,0x32,0x28,0x30,0x2e,0x30,0x29,0x29,0x29,0x20,0x2b,0x20,0x6d,0x69,0x6e,0x28,0x6d,0x61,0x78,0x28,0x71,0x2e,0x78,0x2c,0x20,0x71,0x2e,0x79,0x29,0x2c,0x20,0x30,0x2e,0x30,0x29,0x20,0x2d,0x20,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x72,0x61,0x64,0x69,0x75,0x73,0x3b,0x0a,0x09,0x72,0x65,0x74,0x75,0x72,0x6e,0x20,0x73,0x6d,0x6f,0x6f,0x74,0x68,0x73,0x74,0x65,0x70,0x28,0x30,0x2e,0x35,0x2c,0x20,0x2d,0x30,0x2e,0x35,0x2c,0x20,0x64,0x29,0x3b,0x0a,0x7d,0x0a,0x0a,0x75,0x6e,0x69,0x66,0x6f,0x72,0x6d,0x20,0x73,0x61,0x6d,0x70,0x6c,0x65,0x72,0x32,0x44,0x20,0x74,0x65,0x78,0x3b,0x0a,0x75,0x6e,0x69,0x66,0x6f,0x72,0x6d,0x20,0x66,0x6c,0x6f,0x61,0x74,0x20,0x61,0x6c,0x70,0x68,0x61,0x3b,0x0a,0x0a,0x76,0x6f,0x69,0x64,0x20,0x6d,0x61,0x69,0x6e,0x28,0x29,0x20,0x7b,0x0a,0x09,0x76,0x65,0x63,0x34,0x20,0x63,0x6f,0x6c,0x20,0x3d,0x20,0x74,0x65,0x78,0x74,0x75,0x72,0x65,0x32,0x44,0x28,0x74,0x65,0x78,0x2c,0x20,0x76,0x5f,0x74,0x65,0x78,0x63,0x6f,0x6f,0x72,0x64,0x29,0x20,0x2a,0x20,0x61,0x6c,0x70,0x68,0x61,0x3b,0x0a,0x09,0x69,0x66,0x20,0x28,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x72,0x61,0x64,0x69,0x75,0x73,0x20,0x3e,0x20,0x30,0x2e,0x30,0x29,0x20,0x63,0x6f,0x6c,0x20,0x2a,0x3d,0x20,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x6d,0x61,0x73,0x6b,0x28,0x76,0x5f,0x75,0x76,0x29,0x3b,0x0a,0x09,0x67,0x6c,0x5f,0x46,0x72,0x61,0x67,0x43,0x6f,0x6c,0x6f,0x72,0x20,0x3d,0x20,0x63,0x6f,0x6c,0x3b,0x0a,0x7d,0x0a,0x00,0x00};
static const char tex_rgbx_frag_src[] = {0x23,0x69,0x66,0x64,0x65,0x66,0x20,0x47,0x4c,0x5f,0x46,0x52,0x41,0x47,0x4d,0x45,0x4e,0x54,0x5f,0x50,0x52,0x45,0x43,0x49,0x53,0x49,0x4f,0x4e,0x5f,0x48,0x49,0x47,0x48,0x0a,0x70,0x72,0x65,0x63,0x69,0x73,0x69,0x6f,0x6e,0x20,0x68,0x69,0x67,0x68,0x70,0x20,0x66,0x6c,0x6f,0x61,0x74,0x3b,0x0a,0x23,0x65,0x6c,0x73,0x65,0x0a,0x70,0x72,0x65,0x63,0x69,0x73,0x69,0x6f,0x6e,0x20,0x6d,0x65,0x64,0x69,0x75,0x6d,0x70,0x20,0x66,0x6c,0x6f,0x61,0x74,0x3b,0x0a,0x23,0x65,0x6e,0x64,0x69,0x66,0x0a,0x0a,0x76,0x61,0x72,0x79,0x69,0x6e,0x67,0x20,0x76,0x65,0x63,0x32,0x20,0x76,0x5f,0x74,0x65,0x78,0x63,0x6f,0x6f,0x72,0x64,0x3b,0x0a,0x76,0x61,0x72,0x79,0x69,0x6e,0x67,0x20,0x76,0x65,0x63,0x32,0x20,0x76,0x5f,0x75,0x76,0x3b,0x0a,0x75,0x6e,0x69,0x66,0x6f,0x72,0x6d,0x20,0x66,0x6c,0x6f,0x61,0x74,0x20,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x72,0x61,0x64,0x69,0x75,0x73,0x3b,0x0a,0x75,0x6e,0x69,0x66,0x6f,0x72,0x6d,0x20,0x76,0x65,0x63,0x32,0x20,0x64,0x73,0x74,0x5f,0x73,0x69,0x7a,0x65,0x3b,0x0a,0x0a,0x66,0x6c,0x6f,0x61,0x74,0x20,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x6d,0x61,0x73,0x6b,0x28,0x76,0x65,0x63,0x32,0x20,0x75,0x76,0x29,0x20,0x7b,0x0a,0x09,0x76,0x65,0x63,0x32,0x20,0x70,0x20,0x3d,0x20,0x75,0x76,0x20,0x2a,0x20,0x64,0x73,0x74,0x5f,0x73,0x69,0x7a,0x65,0x3b,0x0a,0x09,0x76,0x65,0x63,0x32,0x20,0x71,0x20,0x3d,0x20,0x61,0x62,0x73,0x28,0x70,0x20,0x2d,0x20,0x64,0x73,0x74,0x5f,0x73,0x69,0x7a,0x65,0x20,0x2a,0x20,0x30,0x2e,0x35,0x29,0x20,0x2d,0x20,0x28,0x64,0x73,0x74,0x5f,0x73,0x69,0x7a,0x65,0x20,0x2a,0x20,0x30,0x2e,0x35,0x20,0x2d,0x20,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x72,0x61,0x64,0x69,0x75,0x73,0x29,0x3b,0x0a,0x09,0x66,0x6c,0x6f,0x61,0x74,0x20,0x64,0x20,0x3d,0x20,0x6c,0x65,0x6e,0x67,0x74,0x68,0x28,0x6d,0x61,0x78,0x28,0x71,0x2c,0x20,0x76,0x65,0x63,0x32,0x28,0x30,0x2e,0x30,0x29,0x29,0x29,0x20,0x2b,0x20,0x6d,0x69,0x6e,0x28,0x6d,0x61,0x78,0x28,0x71,0x2e,0x78,0x2c,0x20,0x71,0x2e,0x79,0x29,0x2c,0x20,0x30,0x2e,0x30,0x29,0x20,0x2d,0x20,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x72,0x61,0x64,0x69,0x75,0x73,0x3b,0x0a,0x09,0x72,0x65,0x74,0x75,0x72,0x6e,0x20,0x73,0x6d,0x6f,0x6f,0x74,0x68,0x73,0x74,0x65,0x70,0x28,0x30,0x2e,0x35,0x2c,0x20,0x2d,0x30,0x2e,0x35,0x2c,0x20,0x64,0x29,0x3b,0x0a,0x7d,0x0a,0x0a,0x75,0x6e,0x69,0x66,0x6f,0x72,0x6d,0x20,0x73,0x61,0x6d,0x70,0x6c,0x65,0x72,0x32,0x44,0x20,0x74,0x65,0x78,0x3b,0x0a,0x75,0x6e,0x69,0x66,0x6f,0x72,0x6d,0x20,0x66,0x6c,0x6f,0x61,0x74,0x20,0x61,0x6c,0x70,0x68,0x61,0x3b,0x0a,0x0a,0x76,0x6f,0x69,0x64,0x20,0x6d,0x61,0x69,0x6e,0x28,0x29,0x20,0x7b,0x0a,0x09,0x76,0x65,0x63,0x34,0x20,0x63,0x6f,0x6c,0x20,0x3d,0x20,0x76,0x65,0x63,0x34,0x28,0x74,0x65,0x78,0x74,0x75,0x72,0x65,0x32,0x44,0x28,0x74,0x65,0x78,0x2c,0x20,0x76,0x5f,0x74,0x65,0x78,0x63,0x6f,0x6f,0x72,0x64,0x29,0x2e,0x72,0x67,0x62,0x2c,0x20,0x31,0x2e,0x30,0x29,0x20,0x2a,0x20,0x61,0x6c,0x70,0x68,0x61,0x3b,0x0a,0x09,0x69,0x66,0x20,0x28,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x72,0x61,0x64,0x69,0x75,0x73,0x20,0x3e,0x20,0x30,0x2e,0x30,0x29,0x20,0x63,0x6f,0x6c,0x20,0x2a,0x3d,0x20,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x6d,0x61,0x73,0x6b,0x28,0x76,0x5f,0x75,0x76,0x29,0x3b,0x0a,0x09,0x67,0x6c,0x5f,0x46,0x72,0x61,0x67,0x43,0x6f,0x6c,0x6f,0x72,0x20,0x3d,0x20,0x63,0x6f,0x6c,0x3b,0x0a,0x7d,0x0a,0x00,0x00};
static const char tex_external_frag_src[] = {0x23,0x65,0x78,0x74,0x65,0x6e,0x73,0x69,0x6f,0x6e,0x20,0x47,0x4c,0x5f,0x4f,0x45,0x53,0x5f,0x45,0x47,0x4c,0x5f,0x69,0x6d,0x61,0x67,0x65,0x5f,0x65,0x78,0x74,0x65,0x72,0x6e,0x61,0x6c,0x20,0x3a,0x20,0x72,0x65,0x71,0x75,0x69,0x72,0x65,0x0a,0x0a,0x23,0x69,0x66,0x64,0x65,0x66,0x20,0x47,0x4c,0x5f,0x46,0x52,0x41,0x47,0x4d,0x45,0x4e,0x54,0x5f,0x50,0x52,0x45,0x43,0x49,0x53,0x49,0x4f,0x4e,0x5f,0x48,0x49,0x47,0x48,0x0a,0x70,0x72,0x65,0x63,0x69,0x73,0x69,0x6f,0x6e,0x20,0x68,0x69,0x67,0x68,0x70,0x20,0x66,0x6c,0x6f,0x61,0x74,0x3b,0x0a,0x23,0x65,0x6c,0x73,0x65,0x0a,0x70,0x72,0x65,0x63,0x69,0x73,0x69,0x6f,0x6e,0x20,0x6d,0x65,0x64,0x69,0x75,0x6d,0x70,0x20,0x66,0x6c,0x6f,0x61,0x74,0x3b,0x0a,0x23,0x65,0x6e,0x64,0x69,0x66,0x0a,0x0a,0x76,0x61,0x72,0x79,0x69,0x6e,0x67,0x20,0x76,0x65,0x63,0x32,0x20,0x76,0x5f,0x74,0x65,0x78,0x63,0x6f,0x6f,0x72,0x64,0x3b,0x0a,0x76,0x61,0x72,0x79,0x69,0x6e,0x67,0x20,0x76,0x65,0x63,0x32,0x20,0x76,0x5f,0x75,0x76,0x3b,0x0a,0x75,0x6e,0x69,0x66,0x6f,0x72,0x6d,0x20,0x66,0x6c,0x6f,0x61,0x74,0x20,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x72,0x61,0x64,0x69,0x75,0x73,0x3b,0x0a,0x75,0x6e,0x69,0x66,0x6f,0x72,0x6d,0x20,0x76,0x65,0x63,0x32,0x20,0x64,0x73,0x74,0x5f,0x73,0x69,0x7a,0x65,0x3b,0x0a,0x0a,0x66,0x6c,0x6f,0x61,0x74,0x20,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x6d,0x61,0x73,0x6b,0x28,0x76,0x65,0x63,0x32,0x20,0x75,0x76,0x29,0x20,0x7b,0x0a,0x09,0x76,0x65,0x63,0x32,0x20,0x70,0x20,0x3d,0x20,0x75,0x76,0x20,0x2a,0x20,0x64,0x73,0x74,0x5f,0x73,0x69,0x7a,0x65,0x3b,0x0a,0x09,0x76,0x65,0x63,0x32,0x20,0x71,0x20,0x3d,0x20,0x61,0x62,0x73,0x28,0x70,0x20,0x2d,0x20,0x64,0x73,0x74,0x5f,0x73,0x69,0x7a,0x65,0x20,0x2a,0x20,0x30,0x2e,0x35,0x29,0x20,0x2d,0x20,0x28,0x64,0x73,0x74,0x5f,0x73,0x69,0x7a,0x65,0x20,0x2a,0x20,0x30,0x2e,0x35,0x20,0x2d,0x20,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x72,0x61,0x64,0x69,0x75,0x73,0x29,0x3b,0x0a,0x09,0x66,0x6c,0x6f,0x61,0x74,0x20,0x64,0x20,0x3d,0x20,0x6c,0x65,0x6e,0x67,0x74,0x68,0x28,0x6d,0x61,0x78,0x28,0x71,0x2c,0x20,0x76,0x65,0x63,0x32,0x28,0x30,0x2e,0x30,0x29,0x29,0x29,0x20,0x2b,0x20,0x6d,0x69,0x6e,0x28,0x6d,0x61,0x78,0x28,0x71,0x2e,0x78,0x2c,0x20,0x71,0x2e,0x79,0x29,0x2c,0x20,0x30,0x2e,0x30,0x29,0x20,0x2d,0x20,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x72,0x61,0x64,0x69,0x75,0x73,0x3b,0x0a,0x09,0x72,0x65,0x74,0x75,0x72,0x6e,0x20,0x73,0x6d,0x6f,0x6f,0x74,0x68,0x73,0x74,0x65,0x70,0x28,0x30,0x2e,0x35,0x2c,0x20,0x2d,0x30,0x2e,0x35,0x2c,0x20,0x64,0x29,0x3b,0x0a,0x7d,0x0a,0x0a,0x75,0x6e,0x69,0x66,0x6f,0x72,0x6d,0x20,0x73,0x61,0x6d,0x70,0x6c,0x65,0x72,0x45,0x78,0x74,0x65,0x72,0x6e,0x61,0x6c,0x4f,0x45,0x53,0x20,0x74,0x65,0x78,0x74,0x75,0x72,0x65,0x30,0x3b,0x0a,0x75,0x6e,0x69,0x66,0x6f,0x72,0x6d,0x20,0x66,0x6c,0x6f,0x61,0x74,0x20,0x61,0x6c,0x70,0x68,0x61,0x3b,0x0a,0x0a,0x76,0x6f,0x69,0x64,0x20,0x6d,0x61,0x69,0x6e,0x28,0x29,0x20,0x7b,0x0a,0x09,0x76,0x65,0x63,0x34,0x20,0x63,0x6f,0x6c,0x20,0x3d,0x20,0x74,0x65,0x78,0x74,0x75,0x72,0x65,0x32,0x44,0x28,0x74,0x65,0x78,0x74,0x75,0x72,0x65,0x30,0x2c,0x20,0x76,0x5f,0x74,0x65,0x78,0x63,0x6f,0x6f,0x72,0x64,0x29,0x20,0x2a,0x20,0x61,0x6c,0x70,0x68,0x61,0x3b,0x0a,0x09,0x69,0x66,0x20,0x28,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x72,0x61,0x64,0x69,0x75,0x73,0x20,0x3e,0x20,0x30,0x2e,0x30,0x29,0x20,0x63,0x6f,0x6c,0x20,0x2a,0x3d,0x20,0x63,0x6f,0x72,0x6e,0x65,0x72,0x5f,0x6d,0x61,0x73,0x6b,0x28,0x76,0x5f,0x75,0x76,0x29,0x3b,0x0a,0x09,0x67,0x6c,0x5f,0x46,0x72,0x61,0x67,0x43,0x6f,0x6c,0x6f,0x72,0x20,0x3d,0x20,0x63,0x6f,0x6c,0x3b,0x0a,0x7d,0x0a,0x00,0x00};
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

static const struct wlr_renderer_impl renderer_impl;
static const struct wlr_render_timer_impl render_timer_impl;

bool wyo_renderer_is_gles2(struct wlr_renderer *wlr_renderer) {
	return wlr_renderer->impl == &renderer_impl;
}

struct wyo_gles2_renderer *gles2_get_renderer(
		struct wlr_renderer *wlr_renderer) {
	assert(wyo_renderer_is_gles2(wlr_renderer));
	struct wyo_gles2_renderer *renderer = wl_container_of(wlr_renderer, renderer, wlr_renderer);
	return renderer;
}

bool wlr_render_timer_is_gles2(struct wlr_render_timer *timer) {
	return timer->impl == &render_timer_impl;
}

struct wyo_gles2_render_timer *gles2_get_render_timer(struct wlr_render_timer *wlr_timer) {
	assert(wlr_render_timer_is_gles2(wlr_timer));
	struct wyo_gles2_render_timer *timer = wl_container_of(wlr_timer, timer, base);
	return timer;
}

static void destroy_buffer(struct wyo_gles2_buffer *buffer) {
	wl_list_remove(&buffer->link);
	wyo_addon_finish(&buffer->addon);

	struct wlr_egl_context prev_ctx;
	wyo_egl_make_current(buffer->renderer->egl, &prev_ctx);

	push_gles2_debug(buffer->renderer);

	glDeleteFramebuffers(1, &buffer->fbo);
	glDeleteRenderbuffers(1, &buffer->rbo);
	glDeleteTextures(1, &buffer->tex);

	pop_gles2_debug(buffer->renderer);

	wyo_egl_destroy_image(buffer->renderer->egl, buffer->image);

	wyo_egl_restore_context(&prev_ctx);

	free(buffer);
}

static void handle_buffer_destroy(struct wlr_addon *addon) {
	struct wyo_gles2_buffer *buffer =
		wl_container_of(addon, buffer, addon);
	destroy_buffer(buffer);
}

static const struct wlr_addon_interface buffer_addon_impl = {
	.name = "wyo_gles2_buffer",
	.destroy = handle_buffer_destroy,
};

GLuint gles2_buffer_get_fbo(struct wyo_gles2_buffer *buffer) {
	if (buffer->external_only) {
		fprintf(stderr, "DMA-BUF format is external-only");
		return 0;
	}

	if (buffer->fbo) {
		return buffer->fbo;
	}

	push_gles2_debug(buffer->renderer);

	if (!buffer->rbo) {
		glGenRenderbuffers(1, &buffer->rbo);
		glBindRenderbuffer(GL_RENDERBUFFER, buffer->rbo);
		buffer->renderer->procs.glEGLImageTargetRenderbufferStorageOES(GL_RENDERBUFFER,
			buffer->image);
		glBindRenderbuffer(GL_RENDERBUFFER, 0);
	}

	glGenFramebuffers(1, &buffer->fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, buffer->fbo);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
		GL_RENDERBUFFER, buffer->rbo);
	GLenum fb_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);

	if (fb_status != GL_FRAMEBUFFER_COMPLETE) {
		fprintf(stderr, "Failed to create FBO");
		glDeleteFramebuffers(1, &buffer->fbo);
		buffer->fbo = 0;
	}

	pop_gles2_debug(buffer->renderer);

	return buffer->fbo;
}

struct wyo_gles2_buffer *gles2_buffer_get_or_create(struct wyo_gles2_renderer *renderer,
		struct wlr_buffer *wlr_buffer) {
	struct wlr_addon *addon =
		wyo_addon_find(&wlr_buffer->addons, renderer, &buffer_addon_impl);
	if (addon) {
		struct wyo_gles2_buffer *buffer = wl_container_of(addon, buffer, addon);
		return buffer;
	}

	struct wyo_gles2_buffer *buffer = calloc(1, sizeof(*buffer));
	if (buffer == NULL) {
		fprintf(stderr, "Allocation failed");
		return NULL;
	}
	buffer->buffer = wlr_buffer;
	buffer->renderer = renderer;

	struct wlr_dmabuf_attributes dmabuf = {0};
	if (!wyo_buffer_get_dmabuf(wlr_buffer, &dmabuf)) {
		goto error_buffer;
	}

	buffer->image = wyo_egl_create_image_from_dmabuf(renderer->egl,
		&dmabuf, &buffer->external_only);
	if (buffer->image == EGL_NO_IMAGE_KHR) {
		goto error_buffer;
	}

	wyo_addon_init(&buffer->addon, &wlr_buffer->addons, renderer,
		&buffer_addon_impl);

	wl_list_insert(&renderer->buffers, &buffer->link);

	fprintf(stderr, "Created GL FBO for buffer %dx%d",
		wlr_buffer->width, wlr_buffer->height);

	return buffer;

error_buffer:
	free(buffer);
	return NULL;
}

static const struct wlr_drm_format_set *gles2_get_texture_formats(
		struct wlr_renderer *wlr_renderer, uint32_t buffer_caps) {
	struct wyo_gles2_renderer *renderer = gles2_get_renderer(wlr_renderer);
	if (buffer_caps & WLR_BUFFER_CAP_DMABUF) {
		return wyo_egl_get_dmabuf_texture_formats(renderer->egl);
	} else if (buffer_caps & WLR_BUFFER_CAP_DATA_PTR) {
		return &renderer->shm_texture_formats;
	} else {
		return NULL;
	}
}

static const struct wlr_drm_format_set *gles2_get_render_formats(
		struct wlr_renderer *wlr_renderer) {
	struct wyo_gles2_renderer *renderer = gles2_get_renderer(wlr_renderer);
	return wyo_egl_get_dmabuf_render_formats(renderer->egl);
}

static int gles2_get_drm_fd(struct wlr_renderer *wlr_renderer) {
	struct wyo_gles2_renderer *renderer =
		gles2_get_renderer(wlr_renderer);

	if (renderer->drm_fd < 0) {
		renderer->drm_fd = wyo_egl_dup_drm_fd(renderer->egl);
	}

	return renderer->drm_fd;
}

struct wlr_egl *wyo_gles2_renderer_get_egl(struct wlr_renderer *wlr_renderer) {
	struct wyo_gles2_renderer *renderer =
		gles2_get_renderer(wlr_renderer);
	return renderer->egl;
}

static void gles2_destroy(struct wlr_renderer *wlr_renderer) {
	struct wyo_gles2_renderer *renderer = gles2_get_renderer(wlr_renderer);

	wyo_egl_make_current(renderer->egl, NULL);

	struct wyo_gles2_texture *tex, *tex_tmp;
	wl_list_for_each_safe(tex, tex_tmp, &renderer->textures, link) {
		gles2_texture_destroy(tex);
	}

	struct wyo_gles2_buffer *buffer, *buffer_tmp;
	wl_list_for_each_safe(buffer, buffer_tmp, &renderer->buffers, link) {
		destroy_buffer(buffer);
	}

	push_gles2_debug(renderer);
	glDeleteProgram(renderer->shaders.quad.program);
	glDeleteProgram(renderer->shaders.tex_rgba.program);
	glDeleteProgram(renderer->shaders.tex_rgbx.program);
	glDeleteProgram(renderer->shaders.tex_ext.program);
	glDeleteProgram(renderer->shaders.tex_rgba_ct.program);
	glDeleteProgram(renderer->shaders.tex_ext_ct.program);
	pop_gles2_debug(renderer);

	if (renderer->exts.KHR_debug) {
		glDisable(GL_DEBUG_OUTPUT_KHR);
		renderer->procs.glDebugMessageCallbackKHR(NULL, NULL);
	}

	wyo_egl_unset_current(renderer->egl);
	wyo_egl_destroy(renderer->egl);

	wyo_drm_format_set_finish(&renderer->shm_texture_formats);

	if (renderer->drm_fd >= 0) {
		close(renderer->drm_fd);
	}

	free(renderer);
}

static struct wlr_render_pass *gles2_begin_buffer_pass(struct wlr_renderer *wlr_renderer,
		struct wlr_buffer *wlr_buffer, const struct wlr_buffer_pass_options *options) {
	struct wyo_gles2_renderer *renderer = gles2_get_renderer(wlr_renderer);

	struct wlr_egl_context prev_ctx = {0};
	if (!wyo_egl_make_current(renderer->egl, &prev_ctx)) {
		return NULL;
	}

	struct wyo_gles2_render_timer *timer = NULL;
	if (options->timer) {
		timer = gles2_get_render_timer(options->timer);
		clock_gettime(CLOCK_MONOTONIC, &timer->cpu_start);
	}

	struct wyo_gles2_buffer *buffer = gles2_buffer_get_or_create(renderer, wlr_buffer);
	if (!buffer) {
		return NULL;
	}

	struct wyo_gles2_render_pass *pass = begin_gles2_buffer_pass(buffer,
		&prev_ctx, timer, options->signal_timeline, options->signal_point);
	if (!pass) {
		return NULL;
	}
	return &pass->base;
}

GLuint wyo_gles2_renderer_get_buffer_fbo(struct wlr_renderer *wlr_renderer,
		struct wlr_buffer *wlr_buffer) {
	struct wyo_gles2_renderer *renderer = gles2_get_renderer(wlr_renderer);
	GLuint fbo = 0;

	struct wlr_egl_context prev_ctx = {0};
	if (!wyo_egl_make_current(renderer->egl, &prev_ctx)) {
		return 0;
	}

	struct wyo_gles2_buffer *buffer = gles2_buffer_get_or_create(renderer, wlr_buffer);
	if (buffer) {
		fbo = gles2_buffer_get_fbo(buffer);
	}

	wyo_egl_restore_context(&prev_ctx);
	return fbo;
}

static struct wlr_render_timer *gles2_render_timer_create(struct wlr_renderer *wlr_renderer) {
	struct wyo_gles2_renderer *renderer = gles2_get_renderer(wlr_renderer);
	if (!renderer->exts.EXT_disjoint_timer_query) {
		fprintf(stderr, "can't create timer, EXT_disjoint_timer_query not available");
		return NULL;
	}

	struct wyo_gles2_render_timer *timer = calloc(1, sizeof(*timer));
	if (!timer) {
		return NULL;
	}
	timer->base.impl = &render_timer_impl;
	timer->renderer = renderer;

	struct wlr_egl_context prev_ctx;
	wyo_egl_make_current(renderer->egl, &prev_ctx);
	renderer->procs.glGenQueriesEXT(1, &timer->id);
	wyo_egl_restore_context(&prev_ctx);

	return &timer->base;
}

static int gles2_get_render_time(struct wlr_render_timer *wlr_timer) {
	struct wyo_gles2_render_timer *timer = gles2_get_render_timer(wlr_timer);
	struct wyo_gles2_renderer *renderer = timer->renderer;

	struct wlr_egl_context prev_ctx;
	wyo_egl_make_current(renderer->egl, &prev_ctx);

	GLint64 disjoint;
	renderer->procs.glGetInteger64vEXT(GL_GPU_DISJOINT_EXT, &disjoint);
	if (disjoint) {
		fprintf(stderr, "a disjoint operation occurred and the render timer is invalid");
		wyo_egl_restore_context(&prev_ctx);
		return -1;
	}

	GLint available;
	renderer->procs.glGetQueryObjectivEXT(timer->id,
		GL_QUERY_RESULT_AVAILABLE_EXT, &available);
	if (!available) {
		fprintf(stderr, "timer was read too early, gpu isn't done!");
		wyo_egl_restore_context(&prev_ctx);
		return -1;
	}

	GLuint64 gl_render_end;
	renderer->procs.glGetQueryObjectui64vEXT(timer->id, GL_QUERY_RESULT_EXT,
		&gl_render_end);

	int64_t cpu_nsec_total = wyo_timespec_to_nsec(&timer->cpu_end) - wyo_timespec_to_nsec(&timer->cpu_start);

	wyo_egl_restore_context(&prev_ctx);
	return gl_render_end - timer->gl_cpu_end + cpu_nsec_total;
}

static void gles2_render_timer_destroy(struct wlr_render_timer *wlr_timer) {
	struct wyo_gles2_render_timer *timer = wl_container_of(wlr_timer, timer, base);
	struct wyo_gles2_renderer *renderer = timer->renderer;

	struct wlr_egl_context prev_ctx;
	wyo_egl_make_current(renderer->egl, &prev_ctx);
	renderer->procs.glDeleteQueriesEXT(1, &timer->id);
	wyo_egl_restore_context(&prev_ctx);
	free(timer);
}

static const struct wlr_renderer_impl renderer_impl = {
	.destroy = gles2_destroy,
	.get_texture_formats = gles2_get_texture_formats,
	.get_render_formats = gles2_get_render_formats,
	.get_drm_fd = gles2_get_drm_fd,
	.texture_from_buffer = gles2_texture_from_buffer,
	.begin_buffer_pass = gles2_begin_buffer_pass,
	.render_timer_create = gles2_render_timer_create,
};

static const struct wlr_render_timer_impl render_timer_impl = {
	.get_duration_ns = gles2_get_render_time,
	.destroy = gles2_render_timer_destroy,
};

void push_gles2_debug_(struct wyo_gles2_renderer *renderer,
		const char *file, const char *func) {
	if (!renderer->procs.glPushDebugGroupKHR) {
		return;
	}

	int len = snprintf(NULL, 0, "%s:%s", file, func) + 1;
	char str[len];
	snprintf(str, len, "%s:%s", file, func);
	renderer->procs.glPushDebugGroupKHR(GL_DEBUG_SOURCE_APPLICATION_KHR, 1, -1, str);
}

void pop_gles2_debug(struct wyo_gles2_renderer *renderer) {
	if (renderer->procs.glPopDebugGroupKHR) {
		renderer->procs.glPopDebugGroupKHR();
	}
}

static enum wlr_log_importance gles2_log_importance_to_wlr(GLenum type) {
	switch (type) {
	case GL_DEBUG_TYPE_ERROR_KHR:               return WLR_ERROR;
	case GL_DEBUG_TYPE_DEPRECATED_BEHAVIOR_KHR: return WLR_DEBUG;
	case GL_DEBUG_TYPE_UNDEFINED_BEHAVIOR_KHR:  return WLR_ERROR;
	case GL_DEBUG_TYPE_PORTABILITY_KHR:         return WLR_DEBUG;
	case GL_DEBUG_TYPE_PERFORMANCE_KHR:         return WLR_DEBUG;
	case GL_DEBUG_TYPE_OTHER_KHR:               return WLR_DEBUG;
	case GL_DEBUG_TYPE_MARKER_KHR:              return WLR_DEBUG;
	case GL_DEBUG_TYPE_PUSH_GROUP_KHR:          return WLR_DEBUG;
	case GL_DEBUG_TYPE_POP_GROUP_KHR:           return WLR_DEBUG;
	default:                                    return WLR_DEBUG;
	}
}

static void gles2_log(GLenum src, GLenum type, GLuint id, GLenum severity,
		GLsizei len, const GLchar *msg, const void *user) {
	_wlr_log(gles2_log_importance_to_wlr(type), "[GLES2] %s", msg);
}

static GLuint compile_shader(struct wyo_gles2_renderer *renderer,
		GLenum type, const GLchar *src) {
	push_gles2_debug(renderer);

	GLuint shader = glCreateShader(type);
	glShaderSource(shader, 1, &src, NULL);
	glCompileShader(shader);

	GLint ok;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (ok == GL_FALSE) {
		fprintf(stderr, "Failed to compile shader");
		glDeleteShader(shader);
		shader = 0;
	}

	pop_gles2_debug(renderer);
	return shader;
}

static GLuint link_program(struct wyo_gles2_renderer *renderer,
		const GLchar *vert_src, const GLchar *frag_src) {
	push_gles2_debug(renderer);

	GLuint vert = compile_shader(renderer, GL_VERTEX_SHADER, vert_src);
	if (!vert) {
		goto error;
	}

	GLuint frag = compile_shader(renderer, GL_FRAGMENT_SHADER, frag_src);
	if (!frag) {
		glDeleteShader(vert);
		goto error;
	}

	GLuint prog = glCreateProgram();
	glAttachShader(prog, vert);
	glAttachShader(prog, frag);
	glLinkProgram(prog);

	glDetachShader(prog, vert);
	glDetachShader(prog, frag);
	glDeleteShader(vert);
	glDeleteShader(frag);

	GLint ok;
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (ok == GL_FALSE) {
		fprintf(stderr, "Failed to link shader");
		glDeleteProgram(prog);
		goto error;
	}

	pop_gles2_debug(renderer);
	return prog;

error:
	pop_gles2_debug(renderer);
	return 0;
}

static bool check_gl_ext(const char *exts, const char *ext) {
	size_t extlen = strlen(ext);
	const char *end = exts + strlen(exts);

	while (exts < end) {
		if (exts[0] == ' ') {
			exts++;
			continue;
		}
		size_t n = strcspn(exts, " ");
		if (n == extlen && strncmp(ext, exts, n) == 0) {
			return true;
		}
		exts += n;
	}
	return false;
}

static void load_gl_proc(void *proc_ptr, const char *name) {
	void *proc = (void *)eglGetProcAddress(name);
	if (proc == NULL) {
		fprintf(stderr, "eglGetProcAddress(%s) failed", name);
		abort();
	}
	*(void **)proc_ptr = proc;
}

struct wlr_renderer *wyo_gles2_renderer_create_with_drm_fd(int drm_fd) {
	struct wlr_egl *egl = wyo_egl_create_with_drm_fd(drm_fd);
	if (egl == NULL) {
		fprintf(stderr, "Could not initialize EGL");
		return NULL;
	}

	struct wlr_renderer *renderer = wyo_gles2_renderer_create(egl);
	if (!renderer) {
		fprintf(stderr, "Failed to create GLES2 renderer");
		wyo_egl_destroy(egl);
		return NULL;
	}

	return renderer;
}

struct wlr_renderer *wyo_gles2_renderer_create(struct wlr_egl *egl) {
	if (!wyo_egl_make_current(egl, NULL)) {
		return NULL;
	}

	const char *exts_str = (const char *)glGetString(GL_EXTENSIONS);
	if (exts_str == NULL) {
		fprintf(stderr, "Failed to get GL_EXTENSIONS");
		return NULL;
	}

	struct wyo_gles2_renderer *renderer = calloc(1, sizeof(*renderer));
	if (renderer == NULL) {
		return NULL;
	}
	wyo_renderer_init(&renderer->wlr_renderer, &renderer_impl, WLR_BUFFER_CAP_DMABUF);
	renderer->wlr_renderer.features.output_color_transform = false;

	wl_list_init(&renderer->buffers);
	wl_list_init(&renderer->textures);

	renderer->egl = egl;
	renderer->exts_str = exts_str;
	renderer->drm_fd = -1;

	fprintf(stderr, "Creating GLES2 renderer");
	fprintf(stderr, "Using %s", glGetString(GL_VERSION));
	fprintf(stderr, "GL vendor: %s", glGetString(GL_VENDOR));
	fprintf(stderr, "GL renderer: %s", glGetString(GL_RENDERER));
	fprintf(stderr, "Supported GLES2 extensions: %s", exts_str);

	if (!renderer->egl->exts.EXT_image_dma_buf_import) {
		fprintf(stderr, "EGL_EXT_image_dma_buf_import not supported");
		free(renderer);
		return NULL;
	}
	if (!check_gl_ext(exts_str, "GL_EXT_texture_format_BGRA8888")) {
		fprintf(stderr, "BGRA8888 format not supported by GLES2");
		free(renderer);
		return NULL;
	}
	if (!check_gl_ext(exts_str, "GL_EXT_unpack_subimage")) {
		fprintf(stderr, "GL_EXT_unpack_subimage not supported");
		free(renderer);
		return NULL;
	}

	renderer->exts.EXT_read_format_bgra =
		check_gl_ext(exts_str, "GL_EXT_read_format_bgra");

	renderer->exts.EXT_texture_type_2_10_10_10_REV =
		check_gl_ext(exts_str, "GL_EXT_texture_type_2_10_10_10_REV");

	renderer->exts.OES_texture_half_float_linear =
		check_gl_ext(exts_str, "GL_OES_texture_half_float_linear");

	renderer->exts.EXT_texture_norm16 =
		check_gl_ext(exts_str, "GL_EXT_texture_norm16");

	if (check_gl_ext(exts_str, "GL_KHR_debug")) {
		renderer->exts.KHR_debug = true;
		load_gl_proc(&renderer->procs.glDebugMessageCallbackKHR,
			"glDebugMessageCallbackKHR");
		load_gl_proc(&renderer->procs.glDebugMessageControlKHR,
			"glDebugMessageControlKHR");
	}

	if (check_gl_ext(exts_str, "GL_OES_EGL_image_external")) {
		renderer->exts.OES_egl_image_external = true;
		load_gl_proc(&renderer->procs.glEGLImageTargetTexture2DOES,
			"glEGLImageTargetTexture2DOES");
	}

	if (check_gl_ext(exts_str, "GL_OES_EGL_image")) {
		renderer->exts.OES_egl_image = true;
		load_gl_proc(&renderer->procs.glEGLImageTargetRenderbufferStorageOES,
			"glEGLImageTargetRenderbufferStorageOES");
	}

	if (check_gl_ext(exts_str, "GL_KHR_robustness")) {
		GLint notif_strategy = 0;
		glGetIntegerv(GL_RESET_NOTIFICATION_STRATEGY_KHR, &notif_strategy);
		switch (notif_strategy) {
		case GL_LOSE_CONTEXT_ON_RESET_KHR:
			fprintf(stderr, "GPU reset notifications are enabled");
			load_gl_proc(&renderer->procs.glGetGraphicsResetStatusKHR,
				"glGetGraphicsResetStatusKHR");
			break;
		case GL_NO_RESET_NOTIFICATION_KHR:
			fprintf(stderr, "GPU reset notifications are disabled");
			break;
		}
	}

	if (check_gl_ext(exts_str, "GL_EXT_disjoint_timer_query")) {
		renderer->exts.EXT_disjoint_timer_query = true;
		load_gl_proc(&renderer->procs.glGenQueriesEXT, "glGenQueriesEXT");
		load_gl_proc(&renderer->procs.glDeleteQueriesEXT, "glDeleteQueriesEXT");
		load_gl_proc(&renderer->procs.glQueryCounterEXT, "glQueryCounterEXT");
		load_gl_proc(&renderer->procs.glGetQueryObjectivEXT, "glGetQueryObjectivEXT");
		load_gl_proc(&renderer->procs.glGetQueryObjectui64vEXT, "glGetQueryObjectui64vEXT");
		if (eglGetProcAddress("glGetInteger64vEXT")) {
			load_gl_proc(&renderer->procs.glGetInteger64vEXT, "glGetInteger64vEXT");
		} else {
			load_gl_proc(&renderer->procs.glGetInteger64vEXT, "glGetInteger64v");
		}
	}

	if (renderer->exts.KHR_debug) {
		glEnable(GL_DEBUG_OUTPUT_KHR);
		glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS_KHR);
		renderer->procs.glDebugMessageCallbackKHR(gles2_log, NULL);

		// Silence unwanted message types
		renderer->procs.glDebugMessageControlKHR(GL_DONT_CARE,
			GL_DEBUG_TYPE_POP_GROUP_KHR, GL_DONT_CARE, 0, NULL, GL_FALSE);
		renderer->procs.glDebugMessageControlKHR(GL_DONT_CARE,
			GL_DEBUG_TYPE_PUSH_GROUP_KHR, GL_DONT_CARE, 0, NULL, GL_FALSE);
	}

	push_gles2_debug(renderer);

	GLuint prog;
	renderer->shaders.quad.program = prog =
		link_program(renderer, common_vert_src, quad_frag_src);
	if (!renderer->shaders.quad.program) {
		goto error;
	}
	renderer->shaders.quad.proj = glGetUniformLocation(prog, "proj");
	renderer->shaders.quad.color = glGetUniformLocation(prog, "color");
	renderer->shaders.quad.corner_radius = glGetUniformLocation(prog, "corner_radius");
	renderer->shaders.quad.dst_size = glGetUniformLocation(prog, "dst_size");
	renderer->shaders.quad.inner_inset = glGetUniformLocation(prog, "inner_inset");
	renderer->shaders.quad.inner_radius = glGetUniformLocation(prog, "inner_radius");
	renderer->shaders.quad.pos_attrib = glGetAttribLocation(prog, "pos");

	renderer->shaders.tex_rgba.program = prog =
		link_program(renderer, common_vert_src, tex_rgba_frag_src);
	if (!renderer->shaders.tex_rgba.program) {
		goto error;
	}
	renderer->shaders.tex_rgba.proj = glGetUniformLocation(prog, "proj");
	renderer->shaders.tex_rgba.tex_proj = glGetUniformLocation(prog, "tex_proj");
	renderer->shaders.tex_rgba.tex = glGetUniformLocation(prog, "tex");
	renderer->shaders.tex_rgba.alpha = glGetUniformLocation(prog, "alpha");
	renderer->shaders.tex_rgba.pos_attrib = glGetAttribLocation(prog, "pos");
	renderer->shaders.tex_rgba.corner_radius = glGetUniformLocation(prog, "corner_radius");
	renderer->shaders.tex_rgba.dst_size = glGetUniformLocation(prog, "dst_size");

	renderer->shaders.tex_rgbx.program = prog =
		link_program(renderer, common_vert_src, tex_rgbx_frag_src);
	if (!renderer->shaders.tex_rgbx.program) {
		goto error;
	}
	renderer->shaders.tex_rgbx.proj = glGetUniformLocation(prog, "proj");
	renderer->shaders.tex_rgbx.tex_proj = glGetUniformLocation(prog, "tex_proj");
	renderer->shaders.tex_rgbx.tex = glGetUniformLocation(prog, "tex");
	renderer->shaders.tex_rgbx.alpha = glGetUniformLocation(prog, "alpha");
	renderer->shaders.tex_rgbx.pos_attrib = glGetAttribLocation(prog, "pos");
	renderer->shaders.tex_rgbx.corner_radius = glGetUniformLocation(prog, "corner_radius");
	renderer->shaders.tex_rgbx.dst_size = glGetUniformLocation(prog, "dst_size");

	if (renderer->exts.OES_egl_image_external) {
		renderer->shaders.tex_ext.program = prog =
			link_program(renderer, common_vert_src, tex_external_frag_src);
		if (!renderer->shaders.tex_ext.program) {
			goto error;
		}
		renderer->shaders.tex_ext.proj = glGetUniformLocation(prog, "proj");
		renderer->shaders.tex_ext.tex_proj = glGetUniformLocation(prog, "tex_proj");
		renderer->shaders.tex_ext.tex = glGetUniformLocation(prog, "tex");
		renderer->shaders.tex_ext.alpha = glGetUniformLocation(prog, "alpha");
		renderer->shaders.tex_ext.pos_attrib = glGetAttribLocation(prog, "pos");
	renderer->shaders.tex_ext.corner_radius = glGetUniformLocation(prog, "corner_radius");
	renderer->shaders.tex_ext.dst_size = glGetUniformLocation(prog, "dst_size");

		/* Best-effort: if this fails, external textures fall back to the
		 * plain passthrough shader and input_color_transform stays false. */
		prog = link_program(renderer, common_vert_src, tex_ext_ct_frag_src);
		if (prog) {
			renderer->shaders.tex_ext_ct.program = prog;
			renderer->shaders.tex_ext_ct.proj = glGetUniformLocation(prog, "proj");
			renderer->shaders.tex_ext_ct.tex_proj = glGetUniformLocation(prog, "tex_proj");
			renderer->shaders.tex_ext_ct.tex = glGetUniformLocation(prog, "tex");
			renderer->shaders.tex_ext_ct.alpha = glGetUniformLocation(prog, "alpha");
			renderer->shaders.tex_ext_ct.pos_attrib = glGetAttribLocation(prog, "pos");
	renderer->shaders.tex_ext_ct.corner_radius = glGetUniformLocation(prog, "corner_radius");
	renderer->shaders.tex_ext_ct.dst_size = glGetUniformLocation(prog, "dst_size");
			renderer->shaders.tex_ext_ct.color_mat = glGetUniformLocation(prog, "color_mat");
			renderer->shaders.tex_ext_ct.ycbcr_mat = glGetUniformLocation(prog, "ycbcr_mat");
			renderer->shaders.tex_ext_ct.tf_mode = glGetUniformLocation(prog, "tf_mode");
			renderer->shaders.tex_ext_ct.encoding_mode = glGetUniformLocation(prog, "encoding_mode");
			renderer->shaders.tex_ext_ct.chroma_params = glGetUniformLocation(prog, "chroma_params");
			renderer->shaders.tex_ext_ct.range_params = glGetUniformLocation(prog, "range_params");
			renderer->shaders.tex_ext_ct.premultiplied = glGetUniformLocation(prog, "premultiplied");
		} else {
			fprintf(stderr, "wyoWM: failed to link external color-transform shader, "
				"disabling input_color_transform for external textures\n");
		}
	}

	renderer->shaders.tex_rgba_ct.program = prog =
		link_program(renderer, common_vert_src, tex_rgba_ct_frag_src);
	if (!renderer->shaders.tex_rgba_ct.program) {
		goto error;
	}
	renderer->shaders.tex_rgba_ct.proj = glGetUniformLocation(prog, "proj");
	renderer->shaders.tex_rgba_ct.tex_proj = glGetUniformLocation(prog, "tex_proj");
	renderer->shaders.tex_rgba_ct.tex = glGetUniformLocation(prog, "tex");
	renderer->shaders.tex_rgba_ct.alpha = glGetUniformLocation(prog, "alpha");
	renderer->shaders.tex_rgba_ct.pos_attrib = glGetAttribLocation(prog, "pos");
	renderer->shaders.tex_rgba_ct.corner_radius = glGetUniformLocation(prog, "corner_radius");
	renderer->shaders.tex_rgba_ct.dst_size = glGetUniformLocation(prog, "dst_size");
	renderer->shaders.tex_rgba_ct.color_mat = glGetUniformLocation(prog, "color_mat");
	renderer->shaders.tex_rgba_ct.ycbcr_mat = glGetUniformLocation(prog, "ycbcr_mat");
	renderer->shaders.tex_rgba_ct.tf_mode = glGetUniformLocation(prog, "tf_mode");
	renderer->shaders.tex_rgba_ct.encoding_mode = glGetUniformLocation(prog, "encoding_mode");
	renderer->shaders.tex_rgba_ct.chroma_params = glGetUniformLocation(prog, "chroma_params");
	renderer->shaders.tex_rgba_ct.range_params = glGetUniformLocation(prog, "range_params");
	renderer->shaders.tex_rgba_ct.premultiplied = glGetUniformLocation(prog, "premultiplied");

	pop_gles2_debug(renderer);

	wyo_egl_unset_current(renderer->egl);

	get_gles2_shm_formats(renderer, &renderer->shm_texture_formats);

	int drm_fd = wyo_renderer_get_drm_fd(&renderer->wlr_renderer);
	uint64_t cap_syncobj_timeline;
	if (drm_fd >= 0 && drmGetCap(drm_fd, DRM_CAP_SYNCOBJ_TIMELINE, &cap_syncobj_timeline) == 0) {
		renderer->wlr_renderer.features.timeline = egl->procs.eglDupNativeFenceFDANDROID &&
			egl->procs.eglWaitSyncKHR && cap_syncobj_timeline != 0;
	}

	/* Input color transforms are implemented for all texture targets
	 * (2D shader verified pixel-exact via screencopy readback; external
	 * shader is best-effort at link time). YCbCr encodings still fall
	 * back to passthrough in the pass. */
	renderer->wlr_renderer.features.input_color_transform =
		renderer->shaders.tex_rgba_ct.program != 0 &&
		(!renderer->exts.OES_egl_image_external ||
			renderer->shaders.tex_ext_ct.program != 0);

	return &renderer->wlr_renderer;

error:
	glDeleteProgram(renderer->shaders.quad.program);
	glDeleteProgram(renderer->shaders.tex_rgba.program);
	glDeleteProgram(renderer->shaders.tex_rgbx.program);
	glDeleteProgram(renderer->shaders.tex_ext.program);
	glDeleteProgram(renderer->shaders.tex_rgba_ct.program);
	glDeleteProgram(renderer->shaders.tex_ext_ct.program);

	pop_gles2_debug(renderer);

	if (renderer->exts.KHR_debug) {
		glDisable(GL_DEBUG_OUTPUT_KHR);
		renderer->procs.glDebugMessageCallbackKHR(NULL, NULL);
	}

	wyo_egl_unset_current(renderer->egl);

	free(renderer);
	return NULL;
}

bool wyo_gles2_renderer_check_ext(struct wlr_renderer *wlr_renderer,
		const char *ext) {
	struct wyo_gles2_renderer *renderer = gles2_get_renderer(wlr_renderer);
	return check_gl_ext(renderer->exts_str, ext);
}

static const struct wlr_texture_impl texture_impl;

bool wyo_texture_is_gles2(struct wlr_texture *wlr_texture) {
	return wlr_texture->impl == &texture_impl;
}

struct wyo_gles2_texture *gles2_get_texture(
		struct wlr_texture *wlr_texture) {
	assert(wyo_texture_is_gles2(wlr_texture));
	struct wyo_gles2_texture *texture = wl_container_of(wlr_texture, texture, wlr_texture);
	return texture;
}

static bool gles2_texture_update_from_buffer(struct wlr_texture *wlr_texture,
		struct wlr_buffer *buffer, const pixman_region32_t *damage) {
	struct wyo_gles2_texture *texture = gles2_get_texture(wlr_texture);

	if (texture->drm_format == DRM_FORMAT_INVALID) {
		return false;
	}

	void *data;
	uint32_t format;
	size_t stride;
	if (!wyo_buffer_begin_data_ptr_access(buffer,
			WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format, &stride)) {
		return false;
	}

	if (format != texture->drm_format) {
		wyo_buffer_end_data_ptr_access(buffer);
		return false;
	}

	const struct wyo_gles2_pixel_format *fmt =
		get_gles2_format_from_drm(texture->drm_format);
	assert(fmt);

	const struct wlr_pixel_format_info *drm_fmt =
		drm_get_pixel_format_info(texture->drm_format);
	assert(drm_fmt);
	if (pixel_format_info_pixels_per_block(drm_fmt) != 1) {
		wyo_buffer_end_data_ptr_access(buffer);
		fprintf(stderr, "Cannot update texture: block formats are not supported");
		return false;
	}

	if (!pixel_format_info_check_stride(drm_fmt, stride, buffer->width)) {
		wyo_buffer_end_data_ptr_access(buffer);
		return false;
	}

	struct wlr_egl_context prev_ctx;
	wyo_egl_make_current(texture->renderer->egl, &prev_ctx);

	push_gles2_debug(texture->renderer);

	glBindTexture(GL_TEXTURE_2D, texture->tex);

	int rects_len = 0;
	const pixman_box32_t *rects = pixman_region32_rectangles(damage, &rects_len);

	for (int i = 0; i < rects_len; i++) {
		pixman_box32_t rect = rects[i];

		glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, stride / drm_fmt->bytes_per_block);
		glPixelStorei(GL_UNPACK_SKIP_PIXELS_EXT, rect.x1);
		glPixelStorei(GL_UNPACK_SKIP_ROWS_EXT, rect.y1);

		int width = rect.x2 - rect.x1;
		int height = rect.y2 - rect.y1;
		glTexSubImage2D(GL_TEXTURE_2D, 0, rect.x1, rect.y1, width, height,
			fmt->gl_format, fmt->gl_type, data);
	}

	glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 0);
	glPixelStorei(GL_UNPACK_SKIP_PIXELS_EXT, 0);
	glPixelStorei(GL_UNPACK_SKIP_ROWS_EXT, 0);

	glBindTexture(GL_TEXTURE_2D, 0);

	pop_gles2_debug(texture->renderer);

	wyo_egl_restore_context(&prev_ctx);

	wyo_buffer_end_data_ptr_access(buffer);

	return true;
}

void gles2_texture_destroy(struct wyo_gles2_texture *texture) {
	wl_list_remove(&texture->link);
	if (texture->buffer != NULL) {
		wyo_buffer_unlock(texture->buffer->buffer);
	} else {
		struct wlr_egl_context prev_ctx;
		wyo_egl_make_current(texture->renderer->egl, &prev_ctx);

		push_gles2_debug(texture->renderer);

		glDeleteTextures(1, &texture->tex);
		glDeleteFramebuffers(1, &texture->fbo);

		pop_gles2_debug(texture->renderer);

		wyo_egl_restore_context(&prev_ctx);
	}

	free(texture);
}

static void handle_gles2_texture_destroy(struct wlr_texture *wlr_texture) {
	gles2_texture_destroy(gles2_get_texture(wlr_texture));
}

static bool gles2_texture_bind(struct wyo_gles2_texture *texture) {
	if (texture->fbo) {
		glBindFramebuffer(GL_FRAMEBUFFER, texture->fbo);
	} else if (texture->buffer) {
		if (texture->buffer->external_only) {
			return false;
		}

		GLuint fbo = gles2_buffer_get_fbo(texture->buffer);
		if (!fbo) {
			return false;
		}

		glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	} else {
		glGenFramebuffers(1, &texture->fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, texture->fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			texture->target, texture->tex, 0);

		GLenum fb_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
		if (fb_status != GL_FRAMEBUFFER_COMPLETE) {
			fprintf(stderr, "Failed to create FBO");
			glDeleteFramebuffers(1, &texture->fbo);
			texture->fbo = 0;

			glBindFramebuffer(GL_FRAMEBUFFER, 0);
			return false;
		}
	}

	return true;
}

static bool gles2_texture_read_pixels(struct wlr_texture *wlr_texture,
		const struct wlr_texture_read_pixels_options *options) {
	struct wyo_gles2_texture *texture = gles2_get_texture(wlr_texture);

	struct wlr_box src;
	wyo_texture_read_pixels_options_get_src_box(options, wlr_texture, &src);

	const struct wyo_gles2_pixel_format *fmt =
		get_gles2_format_from_drm(options->format);
	if (fmt == NULL || !is_gles2_pixel_format_supported(texture->renderer, fmt)) {
		fprintf(stderr, "Cannot read pixels: unsupported pixel format 0x%"PRIX32, options->format);
		return false;
	}

	if (fmt->gl_format == GL_BGRA_EXT && !texture->renderer->exts.EXT_read_format_bgra) {
		fprintf(stderr,
			"Cannot read pixels: missing GL_EXT_read_format_bgra extension");
		return false;
	}

	const struct wlr_pixel_format_info *drm_fmt =
		drm_get_pixel_format_info(fmt->drm_format);
	assert(drm_fmt);
	if (pixel_format_info_pixels_per_block(drm_fmt) != 1) {
		fprintf(stderr, "Cannot read pixels: block formats are not supported");
		return false;
	}

	push_gles2_debug(texture->renderer);
	struct wlr_egl_context prev_ctx;
	if (!wyo_egl_make_current(texture->renderer->egl, &prev_ctx)) {
		return false;
	}

	if (!gles2_texture_bind(texture)) {
		return false;
	}

	// Make sure any pending drawing is finished before we try to read it
	glFinish();

	glGetError(); // Clear the error flag

	unsigned char *p = wyo_texture_read_pixel_options_get_data(options);

	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	uint32_t pack_stride = pixel_format_info_min_stride(drm_fmt, src.width);
	if (pack_stride == options->stride && options->dst_x == 0) {
		// Under these particular conditions, we can read the pixels with only
		// one glReadPixels call

		glReadPixels(src.x, src.y, src.width, src.height, fmt->gl_format, fmt->gl_type, p);
	} else {
		// Unfortunately GLES2 doesn't support GL_PACK_ROW_LENGTH, so we have to read
		// the lines out row by row
		for (int32_t i = 0; i < src.height; ++i) {
			uint32_t y = src.y + i;
			glReadPixels(src.x, y, src.width, 1, fmt->gl_format,
				fmt->gl_type, p + i * options->stride);
		}
	}

	wyo_egl_restore_context(&prev_ctx);
	pop_gles2_debug(texture->renderer);

	return glGetError() == GL_NO_ERROR;
}

static uint32_t gles2_texture_preferred_read_format(struct wlr_texture *wlr_texture) {
	struct wyo_gles2_texture *texture = gles2_get_texture(wlr_texture);

	push_gles2_debug(texture->renderer);

	uint32_t fmt = DRM_FORMAT_INVALID;

	struct wlr_egl_context prev_ctx;
	if (!wyo_egl_make_current(texture->renderer->egl, &prev_ctx)) {
		return fmt;
	}

	if (!gles2_texture_bind(texture)) {
		goto out;
	}

	GLint gl_format = -1, gl_type = -1, alpha_size = -1;
	glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_FORMAT, &gl_format);
	glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE, &gl_type);
	glGetIntegerv(GL_ALPHA_BITS, &alpha_size);

	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	pop_gles2_debug(texture->renderer);

	const struct wyo_gles2_pixel_format *pix_fmt =
		get_gles2_format_from_gl(gl_format, gl_type, alpha_size > 0);
	if (pix_fmt != NULL) {
		fmt = pix_fmt->drm_format;
		goto out;
	}

	if (texture->renderer->exts.EXT_read_format_bgra) {
		fmt = DRM_FORMAT_XRGB8888;
		goto out;
	}

out:
	wyo_egl_restore_context(&prev_ctx);
	return fmt;
}

static const struct wlr_texture_impl texture_impl = {
	.update_from_buffer = gles2_texture_update_from_buffer,
	.read_pixels = gles2_texture_read_pixels,
	.preferred_read_format = gles2_texture_preferred_read_format,
	.destroy = handle_gles2_texture_destroy,
};

static struct wyo_gles2_texture *gles2_texture_create(
		struct wyo_gles2_renderer *renderer, uint32_t width, uint32_t height) {
	struct wyo_gles2_texture *texture = calloc(1, sizeof(*texture));
	if (texture == NULL) {
		fprintf(stderr, "Allocation failed");
		return NULL;
	}
	wyo_texture_init(&texture->wlr_texture, &renderer->wlr_renderer,
		&texture_impl, width, height);
	texture->renderer = renderer;
	wl_list_insert(&renderer->textures, &texture->link);
	return texture;
}

static struct wlr_texture *gles2_texture_from_pixels(
		struct wlr_renderer *wlr_renderer,
		uint32_t drm_format, uint32_t stride, uint32_t width,
		uint32_t height, const void *data) {
	struct wyo_gles2_renderer *renderer = gles2_get_renderer(wlr_renderer);

	const struct wyo_gles2_pixel_format *fmt =
		get_gles2_format_from_drm(drm_format);
	if (fmt == NULL) {
		fprintf(stderr, "Unsupported pixel format 0x%"PRIX32, drm_format);
		return NULL;
	}

	const struct wlr_pixel_format_info *drm_fmt =
		drm_get_pixel_format_info(drm_format);
	assert(drm_fmt);
	if (pixel_format_info_pixels_per_block(drm_fmt) != 1) {
		fprintf(stderr, "Cannot upload texture: block formats are not supported");
		return NULL;
	}

	if (!pixel_format_info_check_stride(drm_fmt, stride, width)) {
		return NULL;
	}

	struct wyo_gles2_texture *texture =
		gles2_texture_create(renderer, width, height);
	if (texture == NULL) {
		return NULL;
	}
	texture->target = GL_TEXTURE_2D;
	texture->has_alpha = pixel_format_has_alpha(fmt->drm_format);
	texture->drm_format = fmt->drm_format;

	GLint internal_format = fmt->gl_internalformat;
	if (!internal_format) {
		internal_format = fmt->gl_format;
	}

	struct wlr_egl_context prev_ctx;
	wyo_egl_make_current(renderer->egl, &prev_ctx);

	push_gles2_debug(renderer);

	glGenTextures(1, &texture->tex);
	glBindTexture(GL_TEXTURE_2D, texture->tex);

	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, stride / drm_fmt->bytes_per_block);
	glTexImage2D(GL_TEXTURE_2D, 0, internal_format, width, height, 0,
		fmt->gl_format, fmt->gl_type, data);
	glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 0);

	glBindTexture(GL_TEXTURE_2D, 0);

	pop_gles2_debug(renderer);

	wyo_egl_restore_context(&prev_ctx);

	return &texture->wlr_texture;
}

static struct wlr_texture *gles2_texture_from_dmabuf(
		struct wyo_gles2_renderer *renderer, struct wlr_buffer *wlr_buffer,
		struct wlr_dmabuf_attributes *attribs) {
	if (!renderer->procs.glEGLImageTargetTexture2DOES) {
		return NULL;
	}

	struct wyo_gles2_buffer *buffer = gles2_buffer_get_or_create(renderer, wlr_buffer);
	if (!buffer) {
		return NULL;
	}

	struct wyo_gles2_texture *texture =
		gles2_texture_create(renderer, attribs->width, attribs->height);
	if (texture == NULL) {
		return NULL;
	}

	texture->target = buffer->external_only ? GL_TEXTURE_EXTERNAL_OES : GL_TEXTURE_2D;
	texture->buffer = buffer;
	texture->drm_format = DRM_FORMAT_INVALID; // texture can't be written anyways
	texture->has_alpha = pixel_format_has_alpha(attribs->format);

	struct wlr_egl_context prev_ctx;
	wyo_egl_make_current(renderer->egl, &prev_ctx);
	push_gles2_debug(texture->renderer);

	bool invalid;
	if (!buffer->tex) {
		glGenTextures(1, &buffer->tex);
		invalid = true;
	} else {
		// External changes are immediately made visible by the GL implementation
		invalid = !buffer->external_only;
	}

	if (invalid) {
		glBindTexture(texture->target, buffer->tex);
		glTexParameteri(texture->target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(texture->target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		renderer->procs.glEGLImageTargetTexture2DOES(texture->target, buffer->image);
		glBindTexture(texture->target, 0);
	}

	pop_gles2_debug(texture->renderer);
	wyo_egl_restore_context(&prev_ctx);

	texture->tex = buffer->tex;
	wyo_buffer_lock(texture->buffer->buffer);
	return &texture->wlr_texture;
}

struct wlr_texture *gles2_texture_from_buffer(struct wlr_renderer *wlr_renderer,
		struct wlr_buffer *buffer) {
	struct wyo_gles2_renderer *renderer = gles2_get_renderer(wlr_renderer);

	void *data;
	uint32_t format;
	size_t stride;
	struct wlr_dmabuf_attributes dmabuf;
	if (wyo_buffer_get_dmabuf(buffer, &dmabuf)) {
		return gles2_texture_from_dmabuf(renderer, buffer, &dmabuf);
	} else if (wyo_buffer_begin_data_ptr_access(buffer,
			WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format, &stride)) {
		struct wlr_texture *tex = gles2_texture_from_pixels(wlr_renderer,
			format, stride, buffer->width, buffer->height, data);
		wyo_buffer_end_data_ptr_access(buffer);
		return tex;
	} else {
		return NULL;
	}
}

void wyo_gles2_texture_get_attribs(struct wlr_texture *wlr_texture,
		struct wyo_gles2_texture_attribs *attribs) {
	struct wyo_gles2_texture *texture = gles2_get_texture(wlr_texture);
	*attribs = (struct wyo_gles2_texture_attribs){
		.target = texture->target,
		.tex = texture->tex,
		.has_alpha = texture->has_alpha,
	};
}

#define MAX_QUADS 86 // 4kb

static const struct wlr_render_pass_impl render_pass_impl;

static struct wyo_gles2_render_pass *get_render_pass(struct wlr_render_pass *wlr_pass) {
	assert(wlr_pass->impl == &render_pass_impl);
	struct wyo_gles2_render_pass *pass = wl_container_of(wlr_pass, pass, base);
	return pass;
}

static bool render_pass_submit(struct wlr_render_pass *wlr_pass) {
	struct wyo_gles2_render_pass *pass = get_render_pass(wlr_pass);
	struct wyo_gles2_renderer *renderer = pass->buffer->renderer;
	struct wyo_gles2_render_timer *timer = pass->timer;
	bool ok = false;

	push_gles2_debug(renderer);

	if (timer) {
		// clear disjoint flag
		GLint64 disjoint;
		renderer->procs.glGetInteger64vEXT(GL_GPU_DISJOINT_EXT, &disjoint);
		// set up the query
		renderer->procs.glQueryCounterEXT(timer->id, GL_TIMESTAMP_EXT);
		// get end-of-CPU-work time in GL time domain
		renderer->procs.glGetInteger64vEXT(GL_TIMESTAMP_EXT, &timer->gl_cpu_end);
		// get end-of-CPU-work time in CPU time domain
		clock_gettime(CLOCK_MONOTONIC, &timer->cpu_end);
	}

	if (pass->signal_timeline != NULL) {
		EGLSyncKHR sync = wyo_egl_create_sync(renderer->egl, -1);
		if (sync == EGL_NO_SYNC_KHR) {
			goto out;
		}

		int sync_file_fd = wyo_egl_dup_fence_fd(renderer->egl, sync);
		wyo_egl_destroy_sync(renderer->egl, sync);
		if (sync_file_fd < 0) {
			goto out;
		}

		ok = wyo_drm_syncobj_timeline_import_sync_file(pass->signal_timeline, pass->signal_point, sync_file_fd);
		close(sync_file_fd);
		if (!ok) {
			goto out;
		}
	} else {
		glFlush();
	}

	ok = true;

out:
	glBindFramebuffer(GL_FRAMEBUFFER, 0);

	pop_gles2_debug(renderer);
	wyo_egl_restore_context(&pass->prev_ctx);

	wyo_drm_syncobj_timeline_unref(pass->signal_timeline);
	wyo_buffer_unlock(pass->buffer->buffer);
	free(pass);

	return ok;
}

static void render(const struct wlr_box *box, const pixman_region32_t *clip, GLint attrib) {
	pixman_region32_t region;
	pixman_region32_init_rect(&region, box->x, box->y, box->width, box->height);

	if (clip) {
		pixman_region32_intersect(&region, &region, clip);
	}

	int rects_len;
	const pixman_box32_t *rects = pixman_region32_rectangles(&region, &rects_len);
	if (rects_len == 0) {
		pixman_region32_fini(&region);
		return;
	}

	glEnableVertexAttribArray(attrib);

	for (int i = 0; i < rects_len;) {
		int batch = rects_len - i < MAX_QUADS ? rects_len - i : MAX_QUADS;
		int batch_end = batch + i;

		size_t vert_index = 0;
		GLfloat verts[MAX_QUADS * 6 * 2];
		for (; i < batch_end; i++) {
			const pixman_box32_t *rect = &rects[i];

			verts[vert_index++] = (GLfloat)(rect->x1 - box->x) / box->width;
			verts[vert_index++] = (GLfloat)(rect->y1 - box->y) / box->height;
			verts[vert_index++] = (GLfloat)(rect->x2 - box->x) / box->width;
			verts[vert_index++] = (GLfloat)(rect->y1 - box->y) / box->height;
			verts[vert_index++] = (GLfloat)(rect->x1 - box->x) / box->width;
			verts[vert_index++] = (GLfloat)(rect->y2 - box->y) / box->height;
			verts[vert_index++] = (GLfloat)(rect->x2 - box->x) / box->width;
			verts[vert_index++] = (GLfloat)(rect->y1 - box->y) / box->height;
			verts[vert_index++] = (GLfloat)(rect->x2 - box->x) / box->width;
			verts[vert_index++] = (GLfloat)(rect->y2 - box->y) / box->height;
			verts[vert_index++] = (GLfloat)(rect->x1 - box->x) / box->width;
			verts[vert_index++] = (GLfloat)(rect->y2 - box->y) / box->height;
		}

		glVertexAttribPointer(attrib, 2, GL_FLOAT, GL_FALSE, 0, verts);
		glDrawArrays(GL_TRIANGLES, 0, batch * 6);
	}

	glDisableVertexAttribArray(attrib);

	pixman_region32_fini(&region);
}

static void set_proj_matrix(GLint loc, float proj[9], const struct wlr_box *box) {
	float gl_matrix[9];
	wyo_matrix_identity(gl_matrix);
	wyo_matrix_translate(gl_matrix, box->x, box->y);
	wyo_matrix_scale(gl_matrix, box->width, box->height);
	wyo_matrix_multiply(gl_matrix, proj, gl_matrix);
	glUniformMatrix3fv(loc, 1, GL_FALSE, gl_matrix);
}

static void set_tex_matrix(GLint loc, enum wl_output_transform trans,
		const struct wlr_fbox *box) {
	float tex_matrix[9];
	wyo_matrix_identity(tex_matrix);
	wyo_matrix_translate(tex_matrix, box->x, box->y);
	wyo_matrix_scale(tex_matrix, box->width, box->height);
	wyo_matrix_translate(tex_matrix, .5, .5);

	// since textures have a different origin point we have to transform
	// differently if we are rotating
	if (trans & WL_OUTPUT_TRANSFORM_90) {
		wyo_matrix_transform(tex_matrix, wyo_output_transform_invert(trans));
	} else {
		wyo_matrix_transform(tex_matrix, trans);
	}
	wyo_matrix_translate(tex_matrix, -.5, -.5);

	glUniformMatrix3fv(loc, 1, GL_FALSE, tex_matrix);
}

static void setup_blending(enum wlr_render_blend_mode mode) {
	switch (mode) {
	case WLR_RENDER_BLEND_MODE_PREMULTIPLIED:
		glEnable(GL_BLEND);
		break;
	case WLR_RENDER_BLEND_MODE_NONE:
		glDisable(GL_BLEND);
		break;
	}
}

/* Decide whether the tex_rgba_ct shader is needed for these options and,
 * if so, compute its parameters. Returns false for the historical default
 * combination (gamma22 transfer, sRGB primaries, full range), preserving
 * exact passthrough behavior for surfaces without an image description.
 * YCbCr encodings are not handled yet and fall back to passthrough. */
static bool gles2_color_transform_params(const struct wlr_render_texture_options *options,
		bool allow_ycbcr,
		int *tf_mode_out, float mat_out[static 9], float *range_mul_out, float *range_add_out,
		float ycbcr_mat_out[static 9], float *chroma_mul_out, float *chroma_add_out,
		int *encoding_mode_out) {
	int encoding_mode = 0;
	float kr = 0.0f, kb = 0.0f;
	if (allow_ycbcr) {
		switch (options->color_encoding) {
		case WLR_COLOR_ENCODING_NONE:
		case WLR_COLOR_ENCODING_IDENTITY:
			break;
		case WLR_COLOR_ENCODING_BT709:
			encoding_mode = 1; kr = 0.2126f; kb = 0.0722f; break;
		case WLR_COLOR_ENCODING_FCC:
			encoding_mode = 2; kr = 0.30f; kb = 0.11f; break;
		case WLR_COLOR_ENCODING_BT601:
			encoding_mode = 3; kr = 0.299f; kb = 0.114f; break;
		case WLR_COLOR_ENCODING_SMPTE240:
			encoding_mode = 4; kr = 0.212f; kb = 0.087f; break;
		case WLR_COLOR_ENCODING_BT2020:
		case WLR_COLOR_ENCODING_BT2020_CL:
			encoding_mode = 7; break;
		case WLR_COLOR_ENCODING_ICTCP:
			encoding_mode = 6; break;
		default:
			// ICTCP and unknown encodings: passthrough.
			return false;
		}
	}

	struct wlr_color_primaries src_primaries;
	if (options->primaries != NULL) {
		src_primaries = *options->primaries;
	} else {
		wyo_color_primaries_from_named(&src_primaries, WLR_COLOR_NAMED_PRIMARIES_SRGB);
	}
	struct wlr_color_primaries dst_primaries;
	wyo_color_primaries_from_named(&dst_primaries, WLR_COLOR_NAMED_PRIMARIES_SRGB);

	bool primaries_differ =
		src_primaries.red.x != dst_primaries.red.x || src_primaries.red.y != dst_primaries.red.y ||
		src_primaries.green.x != dst_primaries.green.x || src_primaries.green.y != dst_primaries.green.y ||
		src_primaries.blue.x != dst_primaries.blue.x || src_primaries.blue.y != dst_primaries.blue.y ||
		src_primaries.white.x != dst_primaries.white.x || src_primaries.white.y != dst_primaries.white.y;

	bool range_limited = options->color_range == WLR_COLOR_RANGE_LIMITED;

	int tf_mode;
	bool tf_uses_ct_shader;
	switch (options->transfer_function) {
	case WLR_COLOR_TRANSFER_FUNCTION_SRGB:
		tf_mode = 0; tf_uses_ct_shader = true; break;
	case WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ:
		tf_mode = 1; tf_uses_ct_shader = true; break;
	case WLR_COLOR_TRANSFER_FUNCTION_EXT_LINEAR:
		tf_mode = 2; tf_uses_ct_shader = true; break;
	case WLR_COLOR_TRANSFER_FUNCTION_BT1886:
		tf_mode = 4; tf_uses_ct_shader = true; break;
	case WLR_COLOR_TRANSFER_FUNCTION_GAMMA22:
	default:
		tf_mode = 3; tf_uses_ct_shader = false; break;
	}

	if (!primaries_differ && !range_limited && !tf_uses_ct_shader && encoding_mode == 0) {
		return false;
	}

	if (primaries_differ) {
		wyo_color_primaries_transform_absolute_colorimetric(&src_primaries, &dst_primaries, mat_out);
	} else {
		wyo_matrix_identity(mat_out);
	}
	*tf_mode_out = tf_mode;
	if (range_limited) {
		*range_mul_out = 255.0f / 219.0f;
		*range_add_out = -16.0f / 219.0f;
	} else {
		*range_mul_out = 1.0f;
		*range_add_out = 0.0f;
	}
	if (encoding_mode == 6) {
		// BT.2100 ICTCP (PQ variant) decode matrices, inverted in
		// double precision and cross-checked against libplacebo:
		// ICtCp -> L'M'S', and LMS -> BT.2020 RGB (combined into the
		// primaries matrix below since the result is already linear).
		static const float ictcp_to_lms_p[9] = {
			1.0f, 0.008609037038f, 0.111029625f,
			1.0f, -0.008609037038f, -0.111029625f,
			1.0f, 0.5600313357f, -0.320627175f,
		};
		static const float lms_to_rgb[9] = {
			3.436606694f, -2.506452119f, 0.06984542432f,
			-0.7913295556f, 1.983600452f, -0.1922708962f,
			-0.02594989969f, -0.09891371471f, 1.124863614f,
		};
		memcpy(ycbcr_mat_out, ictcp_to_lms_p, sizeof(ictcp_to_lms_p));
		if (range_limited) {
			*chroma_mul_out = 255.0f / 224.0f;
			*chroma_add_out = -128.0f / 224.0f;
		} else {
			*chroma_mul_out = 1.0f;
			*chroma_add_out = -0.5f;
		}
		float combined[9];
		for (int i = 0; i < 3; i++) {
			for (int j = 0; j < 3; j++) {
				float sum = 0.0f;
				for (int k = 0; k < 3; k++) {
					sum += mat_out[i * 3 + k] * lms_to_rgb[k * 3 + j];
				}
				combined[i * 3 + j] = sum;
			}
		}
		memcpy(mat_out, combined, sizeof(combined));
	} else if (encoding_mode != 0) {
		float denom = 1.0f - kr - kb;
		float m[9] = {
			1.0f, 0.0f, 2.0f * (1.0f - kr),
			1.0f, -2.0f * (1.0f - kb) * kb / denom, -2.0f * (1.0f - kr) * kr / denom,
			1.0f, 2.0f * (1.0f - kb), 0.0f,
		};
		memcpy(ycbcr_mat_out, m, sizeof(m));
		if (range_limited) {
			*chroma_mul_out = 255.0f / 224.0f;
			*chroma_add_out = -128.0f / 224.0f;
		} else {
			*chroma_mul_out = 1.0f;
			*chroma_add_out = -0.5f;
		}
	} else {
		wyo_matrix_identity(ycbcr_mat_out);
		*chroma_mul_out = *range_mul_out;
		*chroma_add_out = *range_add_out;
	}
	*encoding_mode_out = encoding_mode;
	return true;
}

static void render_pass_add_texture(struct wlr_render_pass *wlr_pass,
		const struct wlr_render_texture_options *options) {
	struct wyo_gles2_render_pass *pass = get_render_pass(wlr_pass);
	struct wyo_gles2_renderer *renderer = pass->buffer->renderer;
	struct wyo_gles2_texture *texture = gles2_get_texture(options->texture);

	struct wyo_gles2_tex_shader *shader = NULL;

	int ct_tf_mode = 0;
	float ct_mat[9] = {0};
	float ct_ycbcr_mat[9] = {0};
	float ct_range_mul = 1.0f, ct_range_add = 0.0f;
	float ct_chroma_mul = 1.0f, ct_chroma_add = 0.0f;
	int ct_encoding_mode = 0;
	bool use_color_transform = false;

	switch (texture->target) {
	case GL_TEXTURE_2D:
		if (gles2_color_transform_params(options, true, &ct_tf_mode, ct_mat,
				&ct_range_mul, &ct_range_add, ct_ycbcr_mat,
				&ct_chroma_mul, &ct_chroma_add, &ct_encoding_mode)) {
			shader = &renderer->shaders.tex_rgba_ct;
			use_color_transform = true;
		} else if (texture->has_alpha) {
			shader = &renderer->shaders.tex_rgba;
		} else {
			shader = &renderer->shaders.tex_rgbx;
		}
		break;
	case GL_TEXTURE_EXTERNAL_OES:
		// EGL_EXT_image_dma_buf_import_modifiers requires
		// GL_OES_EGL_image_external
		assert(renderer->exts.OES_egl_image_external);
		if (renderer->shaders.tex_ext_ct.program != 0 &&
				gles2_color_transform_params(options, false, &ct_tf_mode, ct_mat,
					&ct_range_mul, &ct_range_add, ct_ycbcr_mat,
					&ct_chroma_mul, &ct_chroma_add, &ct_encoding_mode)) {
			shader = &renderer->shaders.tex_ext_ct;
			use_color_transform = true;
		} else {
			shader = &renderer->shaders.tex_ext;
		}
		break;
	default:
		abort();
	}

	struct wlr_box dst_box;
	struct wlr_fbox src_fbox;
	wlr_render_texture_options_get_src_box(options, &src_fbox);
	wlr_render_texture_options_get_dst_box(options, &dst_box);
	float alpha = wlr_render_texture_options_get_alpha(options);

	src_fbox.x /= options->texture->width;
	src_fbox.y /= options->texture->height;
	src_fbox.width /= options->texture->width;
	src_fbox.height /= options->texture->height;

	push_gles2_debug(renderer);

	if (options->wait_timeline != NULL) {
		int sync_file_fd =
			wyo_drm_syncobj_timeline_export_sync_file(options->wait_timeline, options->wait_point);
		if (sync_file_fd < 0) {
			return;
		}

		EGLSyncKHR sync = wyo_egl_create_sync(renderer->egl, sync_file_fd);
		close(sync_file_fd);
		if (sync == EGL_NO_SYNC_KHR) {
			return;
		}

		bool ok = wyo_egl_wait_sync(renderer->egl, sync);
		wyo_egl_destroy_sync(renderer->egl, sync);
		if (!ok) {
			return;
		}
	}

	float corner_radius = options->corner_radius;
	if (corner_radius > 0.0f) {
		float max_radius = (dst_box.width < dst_box.height ?
			dst_box.width : dst_box.height) * 0.5f;
		if (corner_radius > max_radius) {
			corner_radius = max_radius;
		}
	}
	setup_blending(corner_radius > 0.0f ? WLR_RENDER_BLEND_MODE_PREMULTIPLIED :
		(!texture->has_alpha && alpha == 1.0 ?
			WLR_RENDER_BLEND_MODE_NONE : options->blend_mode));

	glUseProgram(shader->program);

	glActiveTexture(GL_TEXTURE0);
	glBindTexture(texture->target, texture->tex);

	switch (options->filter_mode) {
	case WLR_SCALE_FILTER_BILINEAR:
		glTexParameteri(texture->target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(texture->target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		break;
	case WLR_SCALE_FILTER_NEAREST:
		glTexParameteri(texture->target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(texture->target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		break;
	}

	glUniform1i(shader->tex, 0);
	glUniform1f(shader->alpha, alpha);
	glUniform1f(shader->corner_radius, corner_radius);
	glUniform2f(shader->dst_size, (float)dst_box.width, (float)dst_box.height);
	if (use_color_transform) {
		glUniformMatrix3fv(shader->color_mat, 1, GL_TRUE, ct_mat);
		glUniformMatrix3fv(shader->ycbcr_mat, 1, GL_TRUE, ct_ycbcr_mat);
		glUniform1i(shader->tf_mode, ct_tf_mode);
		glUniform1i(shader->encoding_mode, ct_encoding_mode);
		glUniform2f(shader->range_params, ct_range_mul, ct_range_add);
		glUniform2f(shader->chroma_params, ct_chroma_mul, ct_chroma_add);
		glUniform1f(shader->premultiplied,
			texture->has_alpha && ct_encoding_mode != 6 && ct_encoding_mode != 7 ? 1.0f : 0.0f);
	}
	set_proj_matrix(shader->proj, pass->projection_matrix, &dst_box);
	set_tex_matrix(shader->tex_proj, options->transform, &src_fbox);

	render(&dst_box, options->clip, shader->pos_attrib);

	glBindTexture(texture->target, 0);
	pop_gles2_debug(renderer);
}

static void render_pass_add_rect(struct wlr_render_pass *wlr_pass,
		const struct wlr_render_rect_options *options) {
	struct wyo_gles2_render_pass *pass = get_render_pass(wlr_pass);
	struct wyo_gles2_renderer *renderer = pass->buffer->renderer;

	const struct wlr_render_color *color = &options->color;
	struct wlr_box box;
	struct wlr_buffer *wlr_buffer = pass->buffer->buffer;
	wlr_render_rect_options_get_box(options, wlr_buffer, &box);

	float corner_radius = options->corner_radius;
	float inner_inset = options->inner_inset;
	float inner_radius = options->inner_radius;
	float min_dim = box.width < box.height ? (float)box.width : (float)box.height;
	if (corner_radius > 0.0f && corner_radius > min_dim * 0.5f) {
		corner_radius = min_dim * 0.5f;
	}
	if (inner_inset < 0.0f || 2.0f * inner_inset >= min_dim) {
		inner_inset = 0.0f;
		inner_radius = 0.0f;
	}
	if (inner_radius < 0.0f) {
		inner_radius = 0.0f;
	}
	if (inner_radius > (min_dim * 0.5f - inner_inset)) {
		inner_radius = min_dim * 0.5f - inner_inset;
	}
	bool rounded = corner_radius > 0.0f || inner_inset > 0.0f;

	push_gles2_debug(renderer);
	enum wlr_render_blend_mode blend_mode = rounded ?
		WLR_RENDER_BLEND_MODE_PREMULTIPLIED :
		(color->a == 1.0 ? WLR_RENDER_BLEND_MODE_NONE : options->blend_mode);
	if (!rounded &&
			blend_mode == WLR_RENDER_BLEND_MODE_NONE &&
			options->clip == NULL &&
			box.x == 0 && box.y == 0 &&
			box.width == wlr_buffer->width &&
			box.height == wlr_buffer->height) {
		glClearColor(color->r, color->g, color->b, color->a);
		glClear(GL_COLOR_BUFFER_BIT);
	} else {
		setup_blending(blend_mode);
		glUseProgram(renderer->shaders.quad.program);
		set_proj_matrix(renderer->shaders.quad.proj, pass->projection_matrix, &box);
		glUniform4f(renderer->shaders.quad.color, color->r, color->g, color->b, color->a);
		glUniform1f(renderer->shaders.quad.corner_radius, corner_radius);
		glUniform2f(renderer->shaders.quad.dst_size, box.width, box.height);
		glUniform1f(renderer->shaders.quad.inner_inset, inner_inset);
		glUniform1f(renderer->shaders.quad.inner_radius, inner_radius);
		render(&box, options->clip, renderer->shaders.quad.pos_attrib);
	}

	pop_gles2_debug(renderer);
}

static const struct wlr_render_pass_impl render_pass_impl = {
	.submit = render_pass_submit,
	.add_texture = render_pass_add_texture,
	.add_rect = render_pass_add_rect,
};

static const char *reset_status_str(GLenum status) {
	switch (status) {
	case GL_GUILTY_CONTEXT_RESET_KHR:
		return "guilty";
	case GL_INNOCENT_CONTEXT_RESET_KHR:
		return "innocent";
	case GL_UNKNOWN_CONTEXT_RESET_KHR:
		return "unknown";
	default:
		return "<invalid>";
	}
}

struct wyo_gles2_render_pass *begin_gles2_buffer_pass(struct wyo_gles2_buffer *buffer,
		struct wlr_egl_context *prev_ctx, struct wyo_gles2_render_timer *timer,
		struct wlr_drm_syncobj_timeline *signal_timeline, uint64_t signal_point) {
	struct wyo_gles2_renderer *renderer = buffer->renderer;
	struct wlr_buffer *wlr_buffer = buffer->buffer;

	if (renderer->procs.glGetGraphicsResetStatusKHR) {
		GLenum status = renderer->procs.glGetGraphicsResetStatusKHR();
		if (status != GL_NO_ERROR) {
			fprintf(stderr, "GPU reset (%s)", reset_status_str(status));
			wl_signal_emit_mutable(&renderer->wlr_renderer.events.lost, NULL);
			return NULL;
		}
	}

	GLint fbo = gles2_buffer_get_fbo(buffer);
	if (!fbo) {
		return NULL;
	}

	struct wyo_gles2_render_pass *pass = calloc(1, sizeof(*pass));
	if (pass == NULL) {
		return NULL;
	}

	wyo_render_pass_init(&pass->base, &render_pass_impl);
	wyo_buffer_lock(wlr_buffer);
	pass->buffer = buffer;
	pass->timer = timer;
	pass->prev_ctx = *prev_ctx;
	if (signal_timeline != NULL) {
		pass->signal_timeline = wyo_drm_syncobj_timeline_ref(signal_timeline);
		pass->signal_point = signal_point;
	}

	matrix_projection(pass->projection_matrix, wlr_buffer->width, wlr_buffer->height,
		WL_OUTPUT_TRANSFORM_FLIPPED_180);

	push_gles2_debug(renderer);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);

	glViewport(0, 0, wlr_buffer->width, wlr_buffer->height);
	glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	glDisable(GL_SCISSOR_TEST);
	pop_gles2_debug(renderer);

	return pass;
}

/*
 * The DRM formats are little endian while the GL formats are big endian,
 * so DRM_FORMAT_ARGB8888 is actually compatible with GL_BGRA_EXT.
 */
static const struct wyo_gles2_pixel_format formats[] = {
	{
		.drm_format = DRM_FORMAT_ARGB8888,
		.gl_format = GL_BGRA_EXT,
		.gl_type = GL_UNSIGNED_BYTE,
	},
	{
		.drm_format = DRM_FORMAT_XRGB8888,
		.gl_format = GL_BGRA_EXT,
		.gl_type = GL_UNSIGNED_BYTE,
	},
	{
		.drm_format = DRM_FORMAT_XBGR8888,
		.gl_format = GL_RGBA,
		.gl_type = GL_UNSIGNED_BYTE,
	},
	{
		.drm_format = DRM_FORMAT_ABGR8888,
		.gl_format = GL_RGBA,
		.gl_type = GL_UNSIGNED_BYTE,
	},
	{
		.drm_format = DRM_FORMAT_BGR888,
		.gl_format = GL_RGB,
		.gl_type = GL_UNSIGNED_BYTE,
	},
#if WLR_LITTLE_ENDIAN
	{
		.drm_format = DRM_FORMAT_RGBX4444,
		.gl_format = GL_RGBA,
		.gl_type = GL_UNSIGNED_SHORT_4_4_4_4,
	},
	{
		.drm_format = DRM_FORMAT_RGBA4444,
		.gl_format = GL_RGBA,
		.gl_type = GL_UNSIGNED_SHORT_4_4_4_4,
	},
	{
		.drm_format = DRM_FORMAT_RGBX5551,
		.gl_format = GL_RGBA,
		.gl_type = GL_UNSIGNED_SHORT_5_5_5_1,
	},
	{
		.drm_format = DRM_FORMAT_RGBA5551,
		.gl_format = GL_RGBA,
		.gl_type = GL_UNSIGNED_SHORT_5_5_5_1,
	},
	{
		.drm_format = DRM_FORMAT_RGB565,
		.gl_format = GL_RGB,
		.gl_type = GL_UNSIGNED_SHORT_5_6_5,
	},
	{
		.drm_format = DRM_FORMAT_XBGR2101010,
		.gl_format = GL_RGBA,
		.gl_type = GL_UNSIGNED_INT_2_10_10_10_REV_EXT,
	},
	{
		.drm_format = DRM_FORMAT_ABGR2101010,
		.gl_format = GL_RGBA,
		.gl_type = GL_UNSIGNED_INT_2_10_10_10_REV_EXT,
	},
	{
		.drm_format = DRM_FORMAT_BGR161616F,
		.gl_format = GL_RGB,
		.gl_type = GL_HALF_FLOAT_OES,
	},
	{
		.drm_format = DRM_FORMAT_XBGR16161616F,
		.gl_format = GL_RGBA,
		.gl_type = GL_HALF_FLOAT_OES,
	},
	{
		.drm_format = DRM_FORMAT_ABGR16161616F,
		.gl_format = GL_RGBA,
		.gl_type = GL_HALF_FLOAT_OES,
	},
	{
		.drm_format = DRM_FORMAT_BGR161616,
		.gl_internalformat = GL_RGB16_EXT,
		.gl_format = GL_RGB,
		.gl_type = GL_UNSIGNED_SHORT,
	},
	{
		.drm_format = DRM_FORMAT_XBGR16161616,
		.gl_internalformat = GL_RGBA16_EXT,
		.gl_format = GL_RGBA,
		.gl_type = GL_UNSIGNED_SHORT,
	},
	{
		.drm_format = DRM_FORMAT_ABGR16161616,
		.gl_internalformat = GL_RGBA16_EXT,
		.gl_format = GL_RGBA,
		.gl_type = GL_UNSIGNED_SHORT,
	},
#endif
};

// TODO: more pixel formats

/*
 * Return true if supported for texturing, even if other operations like
 * reading aren't supported.
 */
bool is_gles2_pixel_format_supported(const struct wyo_gles2_renderer *renderer,
		const struct wyo_gles2_pixel_format *format) {
	if (format->gl_type == GL_UNSIGNED_INT_2_10_10_10_REV_EXT
			&& !renderer->exts.EXT_texture_type_2_10_10_10_REV) {
		return false;
	}
	if (format->gl_type == GL_HALF_FLOAT_OES
			&& !renderer->exts.OES_texture_half_float_linear) {
		return false;
	}
	if (format->gl_type == GL_UNSIGNED_SHORT
			&& !renderer->exts.EXT_texture_norm16) {
		return false;
	}
	/*
	 * Note that we don't need to check for GL_EXT_texture_format_BGRA8888
	 * here, since we've already checked if we have it at renderer creation
	 * time and bailed out if not. We do the check there because Wayland
	 * requires all compositors to support SHM buffers in that format.
	 */
	return true;
}

const struct wyo_gles2_pixel_format *get_gles2_format_from_drm(uint32_t fmt) {
	for (size_t i = 0; i < sizeof(formats) / sizeof(*formats); ++i) {
		if (formats[i].drm_format == fmt) {
			return &formats[i];
		}
	}
	return NULL;
}

const struct wyo_gles2_pixel_format *get_gles2_format_from_gl(
		GLint gl_format, GLint gl_type, bool alpha) {
	for (size_t i = 0; i < sizeof(formats) / sizeof(*formats); ++i) {
		if (formats[i].gl_format != gl_format ||
				formats[i].gl_type != gl_type) {
			continue;
		}

		if (pixel_format_has_alpha(formats[i].drm_format) != alpha) {
			continue;
		}

		return &formats[i];
	}
	return NULL;
}

void get_gles2_shm_formats(const struct wyo_gles2_renderer *renderer,
		struct wlr_drm_format_set *out) {
	for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
		if (!is_gles2_pixel_format_supported(renderer, &formats[i])) {
			continue;
		}
		wyo_drm_format_set_add(out, formats[i].drm_format, DRM_FORMAT_MOD_INVALID);
		wyo_drm_format_set_add(out, formats[i].drm_format, DRM_FORMAT_MOD_LINEAR);
	}
}

#pragma GCC diagnostic pop

/* Allocator, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#if WLR_HAS_GBM_ALLOCATOR
#endif

#if WLR_HAS_UDMABUF_ALLOCATOR
#endif

void wyo_allocator_init(struct wlr_allocator *alloc,
		const struct wlr_allocator_interface *impl, uint32_t buffer_caps) {
	assert(impl && impl->destroy && impl->create_buffer);
	*alloc = (struct wlr_allocator){
		.impl = impl,
		.buffer_caps = buffer_caps,
	};

	wl_signal_init(&alloc->events.destroy);
}

/* Re-open the DRM node to avoid GEM handle ref'counting issues. See:
 * https://gitlab.freedesktop.org/mesa/drm/-/merge_requests/110
 */
static int reopen_drm_node_core(int drm_fd, bool allow_render_node) {
	if (drmIsMaster(drm_fd)) {
		// Only recent kernels support empty leases
		uint32_t lessee_id;
		int lease_fd = drmModeCreateLease(drm_fd, NULL, 0, O_CLOEXEC, &lessee_id);
		if (lease_fd >= 0) {
			return lease_fd;
		} else if (lease_fd != -EINVAL && lease_fd != -EOPNOTSUPP) {
			fprintf(stderr, "drmModeCreateLease failed");
			return -1;
		}
		fprintf(stderr, "drmModeCreateLease failed, "
			"falling back to plain open");
	}

	char *name = NULL;
	if (allow_render_node) {
		name = drmGetRenderDeviceNameFromFd(drm_fd);
	}
	if (name == NULL) {
		// Either the DRM device has no render node, either the caller wants
		// a primary node
		name = drmGetDeviceNameFromFd2(drm_fd);
		if (name == NULL) {
			fprintf(stderr, "drmGetDeviceNameFromFd2 failed");
			return -1;
		}
	}

	int new_fd = open(name, O_RDWR | O_CLOEXEC);
	if (new_fd < 0) {
		fprintf(stderr, "Failed to open DRM node '%s'", name);
		free(name);
		return -1;
	}

	free(name);

	// If we're using a DRM primary node and we are DRM master (e.g. because
	// we're running under the DRM backend), we need to use the legacy DRM
	// authentication mechanism to have the permission to manipulate DRM dumb
	// buffers.
	if (drmIsMaster(drm_fd) && drmGetNodeTypeFromFd(new_fd) == DRM_NODE_PRIMARY) {
		drm_magic_t magic;
		if (drmGetMagic(new_fd, &magic) < 0) {
			fprintf(stderr, "drmGetMagic failed");
			close(new_fd);
			return -1;
		}

		if (drmAuthMagic(drm_fd, magic) < 0) {
			fprintf(stderr, "drmAuthMagic failed");
			close(new_fd);
			return -1;
		}
	}

	return new_fd;
}

struct wlr_allocator *wyo_allocator_autocreate(struct wlr_backend *backend,
		struct wlr_renderer *renderer) {
	uint32_t backend_caps = backend->buffer_caps;
	uint32_t renderer_caps = renderer->render_buffer_caps;

	// Note, drm_fd may be negative if unavailable
	int drm_fd = wyo_backend_get_drm_fd(backend);
	if (drm_fd < 0) {
		drm_fd = wyo_renderer_get_drm_fd(renderer);
	}

	struct wlr_allocator *alloc = NULL;

	uint32_t gbm_caps = WLR_BUFFER_CAP_DMABUF;
	if ((backend_caps & gbm_caps) && (renderer_caps & gbm_caps)
			&& drm_fd >= 0) {
#if WLR_HAS_GBM_ALLOCATOR
		fprintf(stderr, "Trying to create gbm allocator");
		int gbm_fd = reopen_drm_node_core(drm_fd, true);
		if (gbm_fd < 0) {
			return NULL;
		}
		if ((alloc = wyo_gbm_allocator_create(gbm_fd)) != NULL) {
			return alloc;
		}
		close(gbm_fd);
		fprintf(stderr, "Failed to create gbm allocator");
#else
		fprintf(stderr, "Skipping gbm allocator: disabled at compile-time");
#endif
	}

	uint32_t shm_caps = WLR_BUFFER_CAP_SHM | WLR_BUFFER_CAP_DATA_PTR;
	if ((backend_caps & shm_caps) && (renderer_caps & shm_caps)) {
		fprintf(stderr, "Trying to create shm allocator");
		if ((alloc = wyo_shm_allocator_create()) != NULL) {
			return alloc;
		}
		fprintf(stderr, "Failed to create shm allocator");
	}

	uint32_t drm_caps = WLR_BUFFER_CAP_DMABUF | WLR_BUFFER_CAP_DATA_PTR;
	if ((backend_caps & drm_caps) && (renderer_caps & drm_caps)
			&& drm_fd >= 0 && drmIsMaster(drm_fd)) {
		fprintf(stderr, "Trying to create drm dumb allocator");
		int dumb_fd = reopen_drm_node_core(drm_fd, false);
		if (dumb_fd < 0) {
			return NULL;
		}
		if ((alloc = wyo_drm_dumb_allocator_create(dumb_fd)) != NULL) {
			return alloc;
		}
		close(dumb_fd);
		fprintf(stderr, "Failed to create drm dumb allocator");
	}

	uint32_t udmabuf_caps = WLR_BUFFER_CAP_DMABUF | WLR_BUFFER_CAP_SHM;
	if ((backend_caps & udmabuf_caps) && (renderer_caps & udmabuf_caps) &&
			drm_fd < 0) {
#if WLR_HAS_UDMABUF_ALLOCATOR
		fprintf(stderr, "Trying udmabuf allocator");
		if ((alloc = wyo_udmabuf_allocator_create()) != NULL) {
			return alloc;
		}
		fprintf(stderr, "Failed to create udmabuf allocator");
#else
		fprintf(stderr, "Skipping udmabuf allocator: disabled at compile-time");
#endif
	}

	fprintf(stderr, "Failed to create allocator");
	return NULL;
}

void wyo_allocator_destroy(struct wlr_allocator *alloc) {
	if (alloc == NULL) {
		return;
	}
	wl_signal_emit_mutable(&alloc->events.destroy, NULL);

	assert(wl_list_empty(&alloc->events.destroy.listener_list));

	alloc->impl->destroy(alloc);
}

struct wlr_buffer *wyo_allocator_create_buffer(struct wlr_allocator *alloc,
		int width, int height, const struct wlr_drm_format *format) {
	struct wlr_buffer *buffer =
		alloc->impl->create_buffer(alloc, width, height, format);
	if (buffer == NULL) {
		return NULL;
	}
	if (alloc->buffer_caps & WLR_BUFFER_CAP_DATA_PTR) {
		assert(buffer->impl->begin_data_ptr_access &&
			buffer->impl->end_data_ptr_access);
	}
	if (alloc->buffer_caps & WLR_BUFFER_CAP_DMABUF) {
		assert(buffer->impl->get_dmabuf);
	}
	if (alloc->buffer_caps & WLR_BUFFER_CAP_SHM) {
		assert(buffer->impl->get_shm);
	}
	return buffer;
}

static const struct wlr_buffer_impl buffer_impl_gbm;

static struct wlr_gbm_buffer *get_gbm_buffer_from_buffer_gbm(
		struct wlr_buffer *wlr_buffer) {
	assert(wlr_buffer->impl == &buffer_impl_gbm);
	struct wlr_gbm_buffer *buffer = wl_container_of(wlr_buffer, buffer, base);
	return buffer;
}

static bool export_gbm_bo_gbm(struct gbm_bo *bo,
		struct wlr_dmabuf_attributes *out) {
	struct wlr_dmabuf_attributes attribs = {0};

	attribs.n_planes = gbm_bo_get_plane_count(bo);
	if (attribs.n_planes > WLR_DMABUF_MAX_PLANES) {
		fprintf(stderr, "GBM BO contains too many planes (%d)",
			attribs.n_planes);
		return false;
	}

	attribs.width = gbm_bo_get_width(bo);
	attribs.height = gbm_bo_get_height(bo);
	attribs.format = gbm_bo_get_format(bo);
	attribs.modifier = gbm_bo_get_modifier(bo);

	int i;
	for (i = 0; i < attribs.n_planes; ++i) {
		attribs.fd[i] = gbm_bo_get_fd_for_plane(bo, i);
		if (attribs.fd[i] < 0) {
			fprintf(stderr, "gbm_bo_get_fd_for_plane failed");
			goto error_fd;
		}

		attribs.offset[i] = gbm_bo_get_offset(bo, i);
		attribs.stride[i] = gbm_bo_get_stride_for_plane(bo, i);
	}

	*out = attribs;
	return true;

error_fd:
	for (int j = 0; j < i; ++j) {
		close(attribs.fd[j]);
	}
	return false;
}

static struct wlr_gbm_buffer *create_buffer_gbm(struct wlr_gbm_allocator *alloc,
		int width, int height, const struct wlr_drm_format *format) {
	struct gbm_device *gbm_device = alloc->gbm_device;

	assert(format->len > 0);

	bool has_modifier = true;
	uint64_t fallback_modifier = DRM_FORMAT_MOD_INVALID;
	errno = 0;
	struct gbm_bo *bo = gbm_bo_create_with_modifiers(gbm_device, width, height,
		format->format, format->modifiers, format->len);
	if (bo == NULL) {
		uint32_t usage = GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING;
		if (format->len == 1 &&
				format->modifiers[0] == DRM_FORMAT_MOD_LINEAR) {
			usage |= GBM_BO_USE_LINEAR;
			fallback_modifier = DRM_FORMAT_MOD_LINEAR;
		} else if (!wyo_drm_format_has(format, DRM_FORMAT_MOD_INVALID)) {
			// If the format doesn't accept an implicit modifier, bail out.
			fprintf(stderr, "gbm_bo_create_with_modifiers failed");
			return NULL;
		}
		errno = 0;
		bo = gbm_bo_create(gbm_device, width, height, format->format, usage);
		has_modifier = false;
	}
	if (bo == NULL) {
		fprintf(stderr, "gbm_bo_create failed");
		return NULL;
	}

	struct wlr_gbm_buffer *buffer = calloc(1, sizeof(*buffer));
	if (buffer == NULL) {
		gbm_bo_destroy(bo);
		return NULL;
	}
	wyo_buffer_init(&buffer->base, &buffer_impl_gbm, width, height);
	buffer->gbm_bo = bo;

	if (!export_gbm_bo_gbm(bo, &buffer->dmabuf)) {
		free(buffer);
		gbm_bo_destroy(bo);
		return NULL;
	}

	// If the buffer has been allocated with an implicit modifier, make sure we
	// don't populate the modifier field: other parts of the stack may not
	// understand modifiers, and they can't strip the modifier.
	if (!has_modifier) {
		buffer->dmabuf.modifier = fallback_modifier;
	}

	wl_list_insert(&alloc->buffers, &buffer->link);

	char *format_name = drmGetFormatName(buffer->dmabuf.format);
	char *modifier_name = drmGetFormatModifierName(buffer->dmabuf.modifier);
	fprintf(stderr, "Allocated %dx%d GBM buffer "
		"with format %s (0x%08"PRIX32"), modifier %s (0x%016"PRIX64")",
		buffer->base.width, buffer->base.height,
		format_name ? format_name : "<unknown>", buffer->dmabuf.format,
		modifier_name ? modifier_name : "<unknown>", buffer->dmabuf.modifier);
	free(format_name);
	free(modifier_name);

	return buffer;
}

static void buffer_destroy_gbm(struct wlr_buffer *wlr_buffer) {
	struct wlr_gbm_buffer *buffer = get_gbm_buffer_from_buffer_gbm(wlr_buffer);

	wyo_buffer_finish(wlr_buffer);

	wyo_dmabuf_attributes_finish(&buffer->dmabuf);
	if (buffer->gbm_bo != NULL) {
		gbm_bo_destroy(buffer->gbm_bo);
	}
	wl_list_remove(&buffer->link);
	free(buffer);
}

static bool buffer_get_dmabuf_gbm(struct wlr_buffer *wlr_buffer,
		struct wlr_dmabuf_attributes *attribs) {
	struct wlr_gbm_buffer *buffer =
		get_gbm_buffer_from_buffer_gbm(wlr_buffer);
	*attribs = buffer->dmabuf;
	return true;
}

static const struct wlr_buffer_impl buffer_impl_gbm = {
	.destroy = buffer_destroy_gbm,
	.get_dmabuf = buffer_get_dmabuf_gbm,
};

static const struct wlr_allocator_interface allocator_impl_gbm;

static struct wlr_gbm_allocator *get_gbm_alloc_from_alloc_gbm(
		struct wlr_allocator *wlr_alloc) {
	assert(wlr_alloc->impl == &allocator_impl_gbm);
	struct wlr_gbm_allocator *alloc = wl_container_of(wlr_alloc, alloc, base);
	return alloc;
}

struct wlr_allocator *wyo_gbm_allocator_create(int fd) {
	uint64_t cap;
	if (drmGetCap(fd, DRM_CAP_PRIME, &cap) ||
			!(cap & DRM_PRIME_CAP_EXPORT)) {
		fprintf(stderr, "PRIME export not supported");
		return NULL;
	}

	struct wlr_gbm_allocator *alloc = calloc(1, sizeof(*alloc));
	if (alloc == NULL) {
		return NULL;
	}
	wyo_allocator_init(&alloc->base, &allocator_impl_gbm, WLR_BUFFER_CAP_DMABUF);

	alloc->fd = fd;
	wl_list_init(&alloc->buffers);

	alloc->gbm_device = gbm_create_device(fd);
	if (alloc->gbm_device == NULL) {
		fprintf(stderr, "gbm_create_device failed");
		free(alloc);
		return NULL;
	}

	fprintf(stderr, "Created GBM allocator with backend %s",
		gbm_device_get_backend_name(alloc->gbm_device));
	char *drm_name = drmGetDeviceNameFromFd2(fd);
	fprintf(stderr, "Using DRM node %s", drm_name);
	free(drm_name);

	return &alloc->base;
}

static void allocator_destroy_gbm(struct wlr_allocator *wlr_alloc) {
	struct wlr_gbm_allocator *alloc = get_gbm_alloc_from_alloc_gbm(wlr_alloc);

	// The gbm_bo objects need to be destroyed before the gbm_device
	struct wlr_gbm_buffer *buf, *buf_tmp;
	wl_list_for_each_safe(buf, buf_tmp, &alloc->buffers, link) {
		gbm_bo_destroy(buf->gbm_bo);
		buf->gbm_bo = NULL;
		wl_list_remove(&buf->link);
		wl_list_init(&buf->link);
	}

	gbm_device_destroy(alloc->gbm_device);
	close(alloc->fd);
	free(alloc);
}

static struct wlr_buffer *allocator_create_buffer_gbm(
		struct wlr_allocator *wlr_alloc, int width, int height,
		const struct wlr_drm_format *format) {
	struct wlr_gbm_allocator *alloc = get_gbm_alloc_from_alloc_gbm(wlr_alloc);
	struct wlr_gbm_buffer *buffer = create_buffer_gbm(alloc, width, height, format);
	if (buffer == NULL) {
		return NULL;
	}
	return &buffer->base;
}

static const struct wlr_allocator_interface allocator_impl_gbm = {
	.destroy = allocator_destroy_gbm,
	.create_buffer = allocator_create_buffer_gbm,
};

static const struct wlr_buffer_impl buffer_impl_shm_alloc;

static struct wyo_shm_allocator_buffer *shm_buffer_from_buffer_shm_alloc(
		struct wlr_buffer *wlr_buffer) {
	assert(wlr_buffer->impl == &buffer_impl_shm_alloc);
	struct wyo_shm_allocator_buffer *buffer = wl_container_of(wlr_buffer, buffer, base);
	return buffer;
}

static void buffer_destroy_shm_alloc(struct wlr_buffer *wlr_buffer) {
	struct wyo_shm_allocator_buffer *buffer = shm_buffer_from_buffer_shm_alloc(wlr_buffer);
	wyo_buffer_finish(wlr_buffer);
	munmap(buffer->data, buffer->size);
	close(buffer->shm.fd);
	free(buffer);
}

static bool buffer_get_shm_shm_alloc(struct wlr_buffer *wlr_buffer,
		struct wlr_shm_attributes *shm) {
	struct wyo_shm_allocator_buffer *buffer = shm_buffer_from_buffer_shm_alloc(wlr_buffer);
	*shm = buffer->shm;
	return true;
}

static bool shm_buffer_begin_data_ptr_access_shm_alloc(struct wlr_buffer *wlr_buffer,
		uint32_t flags, void **data, uint32_t *format, size_t *stride) {
	struct wyo_shm_allocator_buffer *buffer = shm_buffer_from_buffer_shm_alloc(wlr_buffer);
	*data = buffer->data;
	*format = buffer->shm.format;
	*stride = buffer->shm.stride;
	return true;
}

static void shm_buffer_end_data_ptr_access_shm_alloc(struct wlr_buffer *wlr_buffer) {
	// This space is intentionally left blank
}

static const struct wlr_buffer_impl buffer_impl_shm_alloc = {
	.destroy = buffer_destroy_shm_alloc,
	.get_shm = buffer_get_shm_shm_alloc,
	.begin_data_ptr_access = shm_buffer_begin_data_ptr_access_shm_alloc,
	.end_data_ptr_access = shm_buffer_end_data_ptr_access_shm_alloc,
};

static struct wlr_buffer *allocator_create_buffer_shm_alloc(
		struct wlr_allocator *wlr_allocator, int width, int height,
		const struct wlr_drm_format *format) {
	const struct wlr_pixel_format_info *info =
		drm_get_pixel_format_info(format->format);
	if (info == NULL) {
		fprintf(stderr, "Unsupported pixel format 0x%"PRIX32, format->format);
		return NULL;
	}

	struct wyo_shm_allocator_buffer *buffer = calloc(1, sizeof(*buffer));
	if (buffer == NULL) {
		return NULL;
	}
	wyo_buffer_init(&buffer->base, &buffer_impl_shm_alloc, width, height);

	// TODO: consider using a single file for multiple buffers
	int stride = pixel_format_info_min_stride(info, width); // TODO: align?
	buffer->size = stride * height;
	buffer->shm.fd = allocate_shm_file(buffer->size);
	if (buffer->shm.fd < 0) {
		free(buffer);
		return NULL;
	}

	buffer->shm.format = format->format;
	buffer->shm.width = width;
	buffer->shm.height = height;
	buffer->shm.stride = stride;
	buffer->shm.offset = 0;

	buffer->data = mmap(NULL, buffer->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		buffer->shm.fd, 0);
	if (buffer->data == MAP_FAILED) {
		fprintf(stderr, "mmap failed");
		close(buffer->shm.fd);
		free(buffer);
		return NULL;
	}

	return &buffer->base;
}

static void allocator_destroy_shm_alloc(struct wlr_allocator *wlr_allocator) {
	free(wlr_allocator);
}

static const struct wlr_allocator_interface allocator_impl_shm_alloc = {
	.destroy = allocator_destroy_shm_alloc,
	.create_buffer = allocator_create_buffer_shm_alloc,
};

struct wlr_allocator *wyo_shm_allocator_create(void) {
	struct wlr_shm_allocator *allocator = calloc(1, sizeof(*allocator));
	if (allocator == NULL) {
		return NULL;
	}
	wyo_allocator_init(&allocator->base, &allocator_impl_shm_alloc,
		WLR_BUFFER_CAP_DATA_PTR | WLR_BUFFER_CAP_SHM);

	fprintf(stderr, "Created shm allocator");
	return &allocator->base;
}

static const struct wlr_buffer_impl buffer_impl_dumb;

static struct wlr_drm_dumb_buffer *drm_dumb_buffer_from_buffer_dumb(
		struct wlr_buffer *wlr_buf) {
	assert(wlr_buf->impl == &buffer_impl_dumb);
	struct wlr_drm_dumb_buffer *buf = wl_container_of(wlr_buf, buf, base);
	return buf;
}

static struct wlr_drm_dumb_buffer *create_buffer_dumb(
		struct wlr_drm_dumb_allocator *alloc, int width, int height,
		const struct wlr_drm_format *format) {
	if (!wyo_drm_format_has(format, DRM_FORMAT_MOD_INVALID) &&
			!wyo_drm_format_has(format, DRM_FORMAT_MOD_LINEAR)) {
		fprintf(stderr, "DRM dumb allocator only supports INVALID and "
			"LINEAR modifiers");
		return NULL;
	}

	const struct wlr_pixel_format_info *info =
		drm_get_pixel_format_info(format->format);
	if (info == NULL) {
		fprintf(stderr, "DRM format 0x%"PRIX32" not supported",
			format->format);
		return NULL;
	} else if (pixel_format_info_pixels_per_block(info) != 1) {
		fprintf(stderr, "Block formats are not supported");
		return NULL;
	}

	struct wlr_drm_dumb_buffer *buffer = calloc(1, sizeof(*buffer));
	if (buffer == NULL) {
		return NULL;
	}
	wyo_buffer_init(&buffer->base, &buffer_impl_dumb, width, height);
	wl_list_insert(&alloc->buffers, &buffer->link);

	buffer->drm_fd = alloc->drm_fd;

	uint32_t bpp = 8 * info->bytes_per_block;
	if (drmModeCreateDumbBuffer(alloc->drm_fd, width, height, bpp, 0,
			&buffer->handle, &buffer->stride, &buffer->size) != 0) {
		fprintf(stderr, "Failed to create DRM dumb buffer");
		goto create_destroy;
	}

	buffer->width = width;
	buffer->height = height;
	buffer->format = format->format;

	uint64_t offset;
	if (drmModeMapDumbBuffer(alloc->drm_fd, buffer->handle, &offset) != 0) {
		fprintf(stderr, "Failed to map DRM dumb buffer");
		goto create_destroy;
	}

	buffer->data = mmap(NULL, buffer->size, PROT_READ | PROT_WRITE, MAP_SHARED,
		alloc->drm_fd, offset);
	if (buffer->data == MAP_FAILED) {
		fprintf(stderr, "Failed to mmap DRM dumb buffer");
		goto create_destroy;
	}

	memset(buffer->data, 0, buffer->size);

	int prime_fd;
	if (drmPrimeHandleToFD(alloc->drm_fd, buffer->handle, DRM_CLOEXEC,
			&prime_fd) != 0) {
		fprintf(stderr, "Failed to get PRIME handle from GEM handle");
		goto create_destroy;
	}

	buffer->dmabuf = (struct wlr_dmabuf_attributes){
		.width = buffer->width,
		.height = buffer->height,
		.format = format->format,
		.modifier = DRM_FORMAT_MOD_LINEAR,
		.n_planes = 1,
		.offset[0] = 0,
		.stride[0] = buffer->stride,
		.fd[0] = prime_fd,
	};

	fprintf(stderr, "Allocated %"PRIu32"x%"PRIu32" DRM dumb buffer",
			buffer->width, buffer->height);

	return buffer;

create_destroy:
	wyo_buffer_drop(&buffer->base);
	return NULL;
}

static bool drm_dumb_buffer_begin_data_ptr_access_dumb(struct wlr_buffer *wlr_buffer,
		uint32_t flags, void **data, uint32_t *format, size_t *stride) {
	struct wlr_drm_dumb_buffer *buf = drm_dumb_buffer_from_buffer_dumb(wlr_buffer);
	*data = buf->data;
	*stride = buf->stride;
	*format = buf->format;
	return true;
}

static void drm_dumb_buffer_end_data_ptr_access_dumb(struct wlr_buffer *wlr_buffer) {
	// This space is intentionally left blank
}

static bool buffer_get_dmabuf_dumb(struct wlr_buffer *wlr_buffer,
		struct wlr_dmabuf_attributes *attribs) {
	struct wlr_drm_dumb_buffer *buf = drm_dumb_buffer_from_buffer_dumb(wlr_buffer);
	*attribs = buf->dmabuf;
	return true;
}

static void buffer_destroy_dumb(struct wlr_buffer *wlr_buffer) {
	struct wlr_drm_dumb_buffer *buf = drm_dumb_buffer_from_buffer_dumb(wlr_buffer);

	wyo_buffer_finish(wlr_buffer);

	if (buf->data) {
		munmap(buf->data, buf->size);
	}

	wyo_dmabuf_attributes_finish(&buf->dmabuf);

	if (buf->drm_fd >= 0) {
		if (drmModeDestroyDumbBuffer(buf->drm_fd, buf->handle) != 0) {
			fprintf(stderr, "Failed to destroy DRM dumb buffer");
		}
	}

	wl_list_remove(&buf->link);
	free(buf);
}

static const struct wlr_buffer_impl buffer_impl_dumb = {
	.destroy = buffer_destroy_dumb,
	.get_dmabuf = buffer_get_dmabuf_dumb,
	.begin_data_ptr_access = drm_dumb_buffer_begin_data_ptr_access_dumb,
	.end_data_ptr_access = drm_dumb_buffer_end_data_ptr_access_dumb,
};

static const struct wlr_allocator_interface allocator_impl_dumb;

static struct wlr_drm_dumb_allocator *drm_dumb_alloc_from_alloc_dumb(
		struct wlr_allocator *wlr_alloc) {
	assert(wlr_alloc->impl == &allocator_impl_dumb);
	struct wlr_drm_dumb_allocator *alloc = wl_container_of(wlr_alloc, alloc, base);
	return alloc;
}

static struct wlr_buffer *allocator_create_buffer_dumb(
		struct wlr_allocator *wlr_alloc, int width, int height,
		const struct wlr_drm_format *drm_format) {
	struct wlr_drm_dumb_allocator *alloc = drm_dumb_alloc_from_alloc_dumb(wlr_alloc);
	struct wlr_drm_dumb_buffer *buffer = create_buffer_dumb(alloc, width, height,
			drm_format);
	if (buffer == NULL) {
		return NULL;
	}
	return &buffer->base;
}

static void allocator_destroy_dumb(struct wlr_allocator *wlr_alloc) {
	struct wlr_drm_dumb_allocator *alloc = drm_dumb_alloc_from_alloc_dumb(wlr_alloc);

	struct wlr_drm_dumb_buffer *buf, *buf_tmp;
	wl_list_for_each_safe(buf, buf_tmp, &alloc->buffers, link) {
		buf->drm_fd = -1;
		wl_list_remove(&buf->link);
		wl_list_init(&buf->link);
	}

	close(alloc->drm_fd);
	free(alloc);
}

static const struct wlr_allocator_interface allocator_impl_dumb = {
	.create_buffer = allocator_create_buffer_dumb,
	.destroy = allocator_destroy_dumb,
};

struct wlr_allocator *wyo_drm_dumb_allocator_create(int drm_fd) {
	if (drmGetNodeTypeFromFd(drm_fd) != DRM_NODE_PRIMARY) {
		fprintf(stderr, "Cannot use DRM dumb buffers with non-primary DRM FD");
		return NULL;
	}

	uint64_t has_dumb = 0;
	if (drmGetCap(drm_fd, DRM_CAP_DUMB_BUFFER, &has_dumb) < 0) {
		fprintf(stderr, "Failed to get DRM capabilities");
		return NULL;
	}

	if (has_dumb == 0) {
		fprintf(stderr, "DRM dumb buffers not supported");
		return NULL;
	}

	struct wlr_drm_dumb_allocator *alloc = calloc(1, sizeof(*alloc));
	if (alloc == NULL) {
		return NULL;
	}
	wyo_allocator_init(&alloc->base, &allocator_impl_dumb,
		WLR_BUFFER_CAP_DATA_PTR | WLR_BUFFER_CAP_DMABUF);

	alloc->drm_fd = drm_fd;
	wl_list_init(&alloc->buffers);

	fprintf(stderr, "Created DRM dumb allocator");
	return &alloc->base;
}

#undef _POSIX_C_SOURCE

#include <drm_fourcc.h>
#include <fcntl.h>
#include <linux/udmabuf.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/util/log.h>


static bool buffer_get_shm_udmabuf(struct wlr_buffer *wlr_buffer, struct wlr_shm_attributes *shm) {
	struct wlr_udmabuf_buffer *buffer = wl_container_of(wlr_buffer, buffer, base);
	*shm = buffer->shm;
	return true;
}

static bool buffer_get_dmabuf_udmabuf(struct wlr_buffer *wlr_buffer, struct wlr_dmabuf_attributes *dmabuf) {
	struct wlr_udmabuf_buffer *buffer = wl_container_of(wlr_buffer, buffer, base);
	*dmabuf = buffer->dmabuf;
	return true;
}

static void buffer_destroy_udmabuf(struct wlr_buffer *wlr_buffer) {
	struct wlr_udmabuf_buffer *buffer = wl_container_of(wlr_buffer, buffer, base);
	wyo_buffer_finish(wlr_buffer);
	wyo_dmabuf_attributes_finish(&buffer->dmabuf);
	close(buffer->shm.fd);
	free(buffer);
}

static const struct wlr_buffer_impl buffer_impl_udmabuf = {
	.destroy = buffer_destroy_udmabuf,
	.get_shm = buffer_get_shm_udmabuf,
	.get_dmabuf = buffer_get_dmabuf_udmabuf,
};

static struct wlr_buffer *allocator_create_buffer_udmabuf(
		struct wlr_allocator *wlr_allocator, int width, int height,
		const struct wlr_drm_format *format) {
	struct wlr_udmabuf_allocator *allocator = wl_container_of(wlr_allocator, allocator, base);

	const struct wlr_pixel_format_info *info =
		drm_get_pixel_format_info(format->format);
	if (info == NULL) {
		fprintf(stderr, "Unsupported pixel format 0x%"PRIX32, format->format);
		return NULL;
	}

	long page_size = sysconf(_SC_PAGE_SIZE);
	if (page_size == -1) {
		fprintf(stderr, "Failed to query page size");
		return NULL;
	}

	struct wlr_udmabuf_buffer *buffer = calloc(1, sizeof(*buffer));
	if (buffer == NULL) {
		return NULL;
	}
	wyo_buffer_init(&buffer->base, &buffer_impl_udmabuf, width, height);

	// TODO: consider using a single file for multiple buffers
	int stride = pixel_format_info_min_stride(info, width); // TODO: align?
	size_t size = stride * height;
	if (size % page_size != 0) {
		size += page_size - (size % page_size);
	}

	int memfd = memfd_create("wlroots", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (memfd < 0) {
		fprintf(stderr, "memfd_create() failed");
		goto err_buffer;
	}

	if (ftruncate(memfd, size) < 0) {
		fprintf(stderr, "ftruncate() failed");
		goto err_memfd;
	}

	if (fcntl(memfd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK) < 0) {
		fprintf(stderr, "fcntl(F_ADD_SEALS) failed");
		goto err_memfd;
	}

	struct udmabuf_create udmabuf_create = {
		.memfd = memfd,
		.flags = UDMABUF_FLAGS_CLOEXEC,
		.offset = 0,
		.size = size,
	};
	int dmabuf_fd = ioctl(allocator->fd, UDMABUF_CREATE, &udmabuf_create);
	if (dmabuf_fd < 0) {
		fprintf(stderr, "ioctl(UDMABUF_CREATE) failed");
		goto err_memfd;
	}

	buffer->size = size;
	buffer->shm = (struct wlr_shm_attributes){
		.width = width,
		.height = height,
		.format = format->format,
		.offset = 0,
		.stride = stride,
		.fd = memfd,
	};
	buffer->dmabuf = (struct wlr_dmabuf_attributes){
		.width = width,
		.height = height,
		.format = format->format,
		.modifier = DRM_FORMAT_MOD_LINEAR,
		.n_planes = 1,
		.offset[0] = 0,
		.stride[0] = stride,
		.fd[0] = dmabuf_fd,
	};

	return &buffer->base;

err_memfd:
	close(memfd);
err_buffer:
	free(buffer);
	return NULL;
}

static void allocator_destroy_udmabuf(struct wlr_allocator *wlr_allocator) {
	struct wlr_udmabuf_allocator *allocator = wl_container_of(wlr_allocator, allocator, base);
	close(allocator->fd);
	free(allocator);
}

static const struct wlr_allocator_interface allocator_impl_udmabuf = {
	.destroy = allocator_destroy_udmabuf,
	.create_buffer = allocator_create_buffer_udmabuf,
};

struct wlr_allocator *wyo_udmabuf_allocator_create(void) {
	int fd = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "Failed to open /dev/udmabuf");
		return NULL;
	}

	struct wlr_udmabuf_allocator *allocator = calloc(1, sizeof(*allocator));
	if (allocator == NULL) {
		close(fd);
		return NULL;
	}
	wyo_allocator_init(&allocator->base, &allocator_impl_udmabuf,
		WLR_BUFFER_CAP_SHM | WLR_BUFFER_CAP_DMABUF);

	allocator->fd = fd;

	return &allocator->base;
}

#pragma GCC diagnostic pop

/* wl_shm, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

#undef _POSIX_C_SOURCE
#include <assert.h>
#include <drm_fourcc.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-server-protocol.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_shm.h>
#include <wlr/util/log.h>

#ifdef __STDC_NO_ATOMICS__
#error "C11 atomics are required"
#endif
#if ATOMIC_POINTER_LOCK_FREE == 0
#error "Lock-free C11 atomic pointers are required"
#endif

#define SHM_VERSION 2

struct wyo_shm_pool {
	struct wl_resource *resource; // may be NULL
	struct wlr_shm *shm;
	struct wl_list buffers; // wyo_shm_buffer.link
	int fd;
	struct wyo_shm_mapping *mapping;
};

/**
 * A mapped space to a client-owned file.
 *
 * Clients may resize pools via wl_shm_pool.resize, in which case we need to
 * re-map the FD with a larger size. However we might be at the same time still
 * accessing the old mapping (via wyo_buffer_begin_data_ptr_access()). We need
 * to keep the old mapping alive in that case.
 */
struct wyo_shm_mapping {
	void *data;
	size_t size;
	bool dropped; // false while a wyo_shm_pool references this mapping
};

struct wyo_shm_sigbus_data {
	struct wyo_shm_mapping *mapping;
	struct sigaction prev_action;
	struct wyo_shm_sigbus_data *_Atomic next;
};

struct wyo_wl_shm_buffer {
	struct wlr_buffer base;
	struct wyo_shm_pool *pool;
	uint32_t drm_format;
	int32_t stride;
	off_t offset;
	struct wl_list link; // wyo_shm_pool.buffers
	struct wl_resource *resource; // may be NULL

	struct wl_listener release;

	struct wyo_shm_sigbus_data sigbus_data_wlshm;
};

// Needs to be a lock-free atomic because it's accessed from a signal handler
static struct wyo_shm_sigbus_data *_Atomic sigbus_data_wlshm = NULL;

static const struct wl_buffer_interface wl_buffer_impl_wlshm;
static const struct wl_shm_pool_interface pool_impl_wlshm;
static const struct wl_shm_interface shm_impl_wlshm;

static bool buffer_resource_is_instance_wlshm(struct wl_resource *resource) {
	return wl_resource_instance_of(resource, &wl_buffer_interface,
		&wl_buffer_impl_wlshm);
}

static struct wyo_wl_shm_buffer *buffer_from_resource_wlshm(struct wl_resource *resource) {
	assert(buffer_resource_is_instance_wlshm(resource));
	return wl_resource_get_user_data(resource);
}

static struct wlr_buffer *buffer_base_from_resource_wlshm(struct wl_resource *resource) {
	return &buffer_from_resource_wlshm(resource)->base;
}

static struct wyo_shm_pool *pool_from_resource_wlshm(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wl_shm_pool_interface,
		&pool_impl_wlshm));
	return wl_resource_get_user_data(resource);
}

static struct wlr_shm *shm_from_resource_wlshm(struct wl_resource *resource) {
	assert(wl_resource_instance_of(resource, &wl_shm_interface, &shm_impl_wlshm));
	return wl_resource_get_user_data(resource);
}

static struct wyo_shm_mapping *mapping_create_wlshm(int fd, size_t size) {
	void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED) {
		fprintf(stderr, "mmap failed");
		return NULL;
	}

	struct wyo_shm_mapping *mapping = calloc(1, sizeof(*mapping));
	if (mapping == NULL) {
		munmap(data, size);
		return NULL;
	}

	mapping->data = data;
	mapping->size = size;
	return mapping;
}

static void mapping_consider_destroy_wlshm(struct wyo_shm_mapping *mapping) {
	if (!mapping->dropped) {
		return;
	}

	for (struct wyo_shm_sigbus_data *cur = sigbus_data_wlshm; cur != NULL; cur = cur->next) {
		if (cur->mapping == mapping) {
			return;
		}
	}

	munmap(mapping->data, mapping->size);
	free(mapping);
}

/**
 * Indicate that this mapping is no longer used by its wyo_shm_pool owner.
 *
 * May destroy the mapping.
 */
static void mapping_drop_wlshm(struct wyo_shm_mapping *mapping) {
	if (mapping == NULL) {
		return;
	}

	mapping->dropped = true;
	mapping_consider_destroy_wlshm(mapping);
}

static const struct wlr_buffer_resource_interface buffer_resource_interface_wlshm = {
	.name = "wl_shm",
	.is_instance = buffer_resource_is_instance_wlshm,
	.from_resource = buffer_base_from_resource_wlshm,
};

static void pool_consider_destroy_wlshm(struct wyo_shm_pool *pool);

static void buffer_destroy_wlshm(struct wlr_buffer *wlr_buffer) {
	struct wyo_wl_shm_buffer *buffer = wl_container_of(wlr_buffer, buffer, base);
	wl_list_remove(&buffer->release.link);

	wyo_buffer_finish(wlr_buffer);

	assert(buffer->resource == NULL);
	wl_list_remove(&buffer->link);
	pool_consider_destroy_wlshm(buffer->pool);
	free(buffer);
}

static bool buffer_get_shm_wlshm(struct wlr_buffer *wlr_buffer,
		struct wlr_shm_attributes *attrs) {
	struct wyo_wl_shm_buffer *buffer = wl_container_of(wlr_buffer, buffer, base);
	*attrs = (struct wlr_shm_attributes){
		.fd = buffer->pool->fd,
		.format = buffer->drm_format,
		.width = buffer->base.width,
		.height = buffer->base.height,
		.stride = buffer->stride,
		.offset = buffer->offset,
	};
	return true;
}

static void handle_sigbus_wlshm(int sig, siginfo_t *info, void *context) {
	assert(sigbus_data_wlshm != NULL);
	struct sigaction prev_action = sigbus_data_wlshm->prev_action;

	// Check whether the offending address is inside of the wl_shm_pool's mapped
	// space
	uintptr_t addr = (uintptr_t)info->si_addr;
	struct wyo_shm_mapping *mapping = NULL;
	for (struct wyo_shm_sigbus_data *data = sigbus_data_wlshm; data != NULL; data = data->next) {
		uintptr_t mapping_start = (uintptr_t)data->mapping->data;
		size_t mapping_size = data->mapping->size;
		if (addr >= mapping_start && addr < mapping_start + mapping_size) {
			mapping = data->mapping;
			break;
		}
	}
	if (mapping == NULL) {
		goto reraise;
	}

	// Replace the mapping with a new one which won't cause SIGBUS (instead, it
	// will read as zeroes). Technically mmap() isn't part of the
	// async-signal-safe functions...
	if (mmap(mapping->data, mapping->size, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0) == MAP_FAILED) {
		goto reraise;
	}

	return;

reraise:
	if (prev_action.sa_flags & SA_SIGINFO) {
		prev_action.sa_sigaction(sig, info, context);
	} else {
		prev_action.sa_handler(sig);
	}
}

static bool buffer_begin_data_ptr_access_wlshm(struct wlr_buffer *wlr_buffer,
		uint32_t flags, void **data, uint32_t *format, size_t *stride) {
	struct wyo_wl_shm_buffer *buffer = wl_container_of(wlr_buffer, buffer, base);

	if (!atomic_is_lock_free(&sigbus_data_wlshm)) {
		fprintf(stderr, "Lock-free atomic pointers are required");
		return false;
	}

	// Install a SIGBUS handler. SIGBUS is triggered if the client shrinks the
	// backing file, and then we try to access the mapping.
	struct sigaction prev_action;
	if (sigbus_data_wlshm == NULL) {
		struct sigaction new_action = {
			.sa_sigaction = handle_sigbus_wlshm,
			.sa_flags = SA_SIGINFO | SA_NODEFER,
		};
		if (sigaction(SIGBUS, &new_action, &prev_action) != 0) {
			fprintf(stderr, "sigaction failed");
			return false;
		}
	} else {
		prev_action = sigbus_data_wlshm->prev_action;
	}

	struct wyo_shm_mapping *mapping = buffer->pool->mapping;

	buffer->sigbus_data_wlshm = (struct wyo_shm_sigbus_data){
		.mapping = mapping,
		.prev_action = prev_action,
		.next = sigbus_data_wlshm,
	};
	sigbus_data_wlshm = &buffer->sigbus_data_wlshm;

	*data = (char *)mapping->data + buffer->offset;
	*format = buffer->drm_format;
	*stride = buffer->stride;
	return true;
}

static void buffer_end_data_ptr_access_wlshm(struct wlr_buffer *wlr_buffer) {
	struct wyo_wl_shm_buffer *buffer = wl_container_of(wlr_buffer, buffer, base);

	if (sigbus_data_wlshm == &buffer->sigbus_data_wlshm) {
		sigbus_data_wlshm = buffer->sigbus_data_wlshm.next;
	} else {
		for (struct wyo_shm_sigbus_data *cur = sigbus_data_wlshm; cur != NULL; cur = cur->next) {
			if (cur->next == &buffer->sigbus_data_wlshm) {
				cur->next = buffer->sigbus_data_wlshm.next;
				break;
			}
		}
	}

	if (sigbus_data_wlshm == NULL) {
		if (sigaction(SIGBUS, &buffer->sigbus_data_wlshm.prev_action, NULL) != 0) {
			fprintf(stderr, "sigaction failed");
		}
	}

	mapping_consider_destroy_wlshm(buffer->sigbus_data_wlshm.mapping);
}

static const struct wlr_buffer_impl buffer_impl_wlshm = {
	.destroy = buffer_destroy_wlshm,
	.get_shm = buffer_get_shm_wlshm,
	.begin_data_ptr_access = buffer_begin_data_ptr_access_wlshm,
	.end_data_ptr_access = buffer_end_data_ptr_access_wlshm,
};

static void destroy_resource_wlshm(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wl_buffer_interface wl_buffer_impl_wlshm = {
	.destroy = destroy_resource_wlshm,
};

static void buffer_handle_release_wlshm(struct wl_listener *listener, void *data) {
	struct wyo_wl_shm_buffer *buffer = wl_container_of(listener, buffer, release);
	if (buffer->resource != NULL) {
		wl_buffer_send_release(buffer->resource);
	}
}

static void buffer_handle_resource_destroy_wlshm(struct wl_resource *resource) {
	struct wyo_wl_shm_buffer *buffer = buffer_from_resource_wlshm(resource);
	buffer->resource = NULL;
	wyo_buffer_drop(&buffer->base);
}

static bool shm_has_format_wlshm(struct wlr_shm *shm, uint32_t shm_format);

static void pool_handle_create_buffer_wlshm(struct wl_client *client,
		struct wl_resource *pool_resource, uint32_t id, int32_t offset,
		int32_t width, int32_t height, int32_t stride, uint32_t shm_format) {
	struct wyo_shm_pool *pool = pool_from_resource_wlshm(pool_resource);

	// Convert to uint64_t to avoid integer overflow
	if (offset < 0 || width <= 0 || height <= 0 || stride < width ||
			offset + (uint64_t)stride * height > pool->mapping->size) {
		wl_resource_post_error(pool_resource, WL_SHM_ERROR_INVALID_STRIDE,
			"Invalid width, height or stride (%dx%d, %d)",
			width, height, stride);
		return;
	}

	if (!shm_has_format_wlshm(pool->shm, shm_format)) {
		wl_resource_post_error(pool_resource, WL_SHM_ERROR_INVALID_FORMAT,
			"Unsupported format");
		return;
	}

	uint32_t drm_format = convert_wl_shm_format_to_drm(shm_format);
	const struct wlr_pixel_format_info *format_info =
		drm_get_pixel_format_info(drm_format);
	if (format_info == NULL) {
		wl_resource_post_error(pool_resource, WL_SHM_ERROR_INVALID_FORMAT,
			"Unknown format");
		return;
	}
	if (!pixel_format_info_check_stride(format_info, stride, width)) {
		wl_resource_post_error(pool_resource, WL_SHM_ERROR_INVALID_STRIDE,
			"Invalid stride (%d)", stride);
		return;
	}

	struct wyo_wl_shm_buffer *buffer = calloc(1, sizeof(*buffer));
	if (buffer == NULL) {
		wl_resource_post_no_memory(pool_resource);
		return;
	}

	buffer->resource = wl_resource_create(client, &wl_buffer_interface, 1, id);
	if (buffer->resource == NULL) {
		free(buffer);
		wl_resource_post_no_memory(pool_resource);
		return;
	}

	buffer->pool = pool;
	buffer->offset = offset;
	buffer->stride = stride;
	buffer->drm_format = drm_format;
	wyo_buffer_init(&buffer->base, &buffer_impl_wlshm, width, height);
	wl_resource_set_implementation(buffer->resource,
		&wl_buffer_impl_wlshm, buffer, buffer_handle_resource_destroy_wlshm);

	wl_list_insert(&pool->buffers, &buffer->link);

	buffer->release.notify = buffer_handle_release_wlshm;
	wl_signal_add(&buffer->base.events.release, &buffer->release);
}

static void pool_handle_resize_wlshm(struct wl_client *client,
		struct wl_resource *pool_resource, int32_t size) {
	struct wyo_shm_pool *pool = pool_from_resource_wlshm(pool_resource);

	if (size <= 0 || (size_t)size < pool->mapping->size) {
		wl_resource_post_error(pool_resource, WL_SHM_ERROR_INVALID_STRIDE,
			"Shrinking a pool (%zu to %d) is forbidden",
			pool->mapping->size, size);
		return;
	}

	struct wyo_shm_mapping *mapping = mapping_create_wlshm(pool->fd, size);
	if (mapping == NULL) {
		wl_resource_post_error(pool_resource, WL_SHM_ERROR_INVALID_FD,
			"Failed to create memory mapping");
		return;
	}

	mapping_drop_wlshm(pool->mapping);
	pool->mapping = mapping;
}

static const struct wl_shm_pool_interface pool_impl_wlshm = {
	.create_buffer = pool_handle_create_buffer_wlshm,
	.destroy = destroy_resource_wlshm,
	.resize = pool_handle_resize_wlshm,
};

static void pool_consider_destroy_wlshm(struct wyo_shm_pool *pool) {
	if (pool->resource != NULL || !wl_list_empty(&pool->buffers)) {
		return;
	}

	mapping_drop_wlshm(pool->mapping);
	close(pool->fd);
	free(pool);
}

static void pool_handle_resource_destroy_wlshm(struct wl_resource *resource) {
	struct wyo_shm_pool *pool = pool_from_resource_wlshm(resource);
	pool->resource = NULL;
	pool_consider_destroy_wlshm(pool);
}

static void shm_handle_create_pool_wlshm(struct wl_client *client,
		struct wl_resource *shm_resource, uint32_t id, int fd, int32_t size) {
	struct wlr_shm *shm = shm_from_resource_wlshm(shm_resource);

	if (size <= 0) {
		wl_resource_post_error(shm_resource, WL_SHM_ERROR_INVALID_STRIDE,
			"Invalid size (%d)", size);
		goto error_fd;
	}

	struct wyo_shm_mapping *mapping = mapping_create_wlshm(fd, size);
	if (mapping == NULL) {
		wl_resource_post_error(shm_resource, WL_SHM_ERROR_INVALID_FD,
			"Failed to create memory mapping");
		goto error_fd;
	}

	struct wyo_shm_pool *pool = calloc(1, sizeof(*pool));
	if (pool == NULL) {
		wl_resource_post_no_memory(shm_resource);
		goto error_mapping;
	}

	uint32_t version = wl_resource_get_version(shm_resource);
	pool->resource =
		wl_resource_create(client, &wl_shm_pool_interface, version, id);
	if (pool->resource == NULL) {
		wl_resource_post_no_memory(shm_resource);
		goto error_pool;
	}
	wl_resource_set_implementation(pool->resource, &pool_impl_wlshm, pool,
		pool_handle_resource_destroy_wlshm);

	pool->mapping = mapping;
	pool->shm = shm;
	pool->fd = fd;
	wl_list_init(&pool->buffers);
	return;

error_pool:
	free(pool);
error_mapping:
	mapping_drop_wlshm(mapping);
error_fd:
	close(fd);
}

static void shm_handle_release_wlshm(struct wl_client *client,
		struct wl_resource *resource) {
	wl_resource_destroy(resource);
}

static const struct wl_shm_interface shm_impl_wlshm = {
	.create_pool = shm_handle_create_pool_wlshm,
	.release = shm_handle_release_wlshm,
};

static void shm_bind_wlshm(struct wl_client *client, void *data, uint32_t version,
		uint32_t id) {
	struct wlr_shm *shm = data;

	struct wl_resource *resource = wl_resource_create(client, &wl_shm_interface,
		version, id);
	if (resource == NULL) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &shm_impl_wlshm, shm, NULL);

	for (size_t i = 0; i < shm->formats_len; i++) {
		wl_shm_send_format(resource, shm->formats[i]);
	}
}

static void handle_display_destroy_wlshm(struct wl_listener *listener, void *data) {
	struct wlr_shm *shm = wl_container_of(listener, shm, display_destroy);
	wl_list_remove(&shm->display_destroy.link);
	wl_global_destroy(shm->global);
	free(shm->formats);
	free(shm);
}

struct wlr_shm *wyo_shm_create(struct wl_display *display, uint32_t version,
		const uint32_t *formats, size_t formats_len) {
	assert(version <= SHM_VERSION);

	// ARGB8888 and XRGB8888 must be supported per the wl_shm spec
	bool has_argb8888 = false, has_xrgb8888 = false;
	for (size_t i = 0; i < formats_len; i++) {
		switch (formats[i]) {
		case DRM_FORMAT_ARGB8888:
			has_argb8888 = true;
			break;
		case DRM_FORMAT_XRGB8888:
			has_xrgb8888 = true;
			break;
		}
	}
	assert(has_argb8888 && has_xrgb8888);

	struct wlr_shm *shm = calloc(1, sizeof(*shm));
	if (shm == NULL) {
		fprintf(stderr, "Allocation failed");
		return NULL;
	}

	shm->formats_len = formats_len;
	shm->formats = malloc(formats_len * sizeof(uint32_t));
	if (shm->formats == NULL) {
		fprintf(stderr, "Allocation failed");
		free(shm);
		return NULL;
	}
	for (size_t i = 0; i < formats_len; i++) {
		shm->formats[i] = convert_drm_format_to_wl_shm(formats[i]);
	}

	shm->global = wl_global_create(display, &wl_shm_interface, version,
		shm, shm_bind_wlshm);
	if (shm->global == NULL) {
		fprintf(stderr, "wl_global_create failed");
		free(shm->formats);
		free(shm);
		return NULL;
	}

	shm->display_destroy.notify = handle_display_destroy_wlshm;
	wl_display_add_destroy_listener(display, &shm->display_destroy);

	wyo_buffer_register_resource_interface(&buffer_resource_interface_wlshm);

	return shm;
}

struct wlr_shm *wyo_shm_create_with_renderer(struct wl_display *display,
		uint32_t version, struct wlr_renderer *renderer) {
	const struct wlr_drm_format_set *format_set =
		wyo_renderer_get_texture_formats(renderer, WLR_BUFFER_CAP_DATA_PTR);
	if (format_set == NULL || format_set->len == 0) {
		fprintf(stderr, "Failed to initialize wl_shm: "
			"cannot get renderer formats");
		return NULL;
	}

	size_t formats_len = format_set->len;
	uint32_t *formats = calloc(formats_len, sizeof(formats[0]));
	if (formats == NULL) {
		return NULL;
	}

	for (size_t i = 0; i < format_set->len; i++) {
		formats[i] = format_set->formats[i].format;
	}

	struct wlr_shm *shm = wyo_shm_create(display, version, formats, formats_len);
	free(formats);
	return shm;
}

static bool shm_has_format_wlshm(struct wlr_shm *shm, uint32_t shm_format) {
	for (size_t i = 0; i < shm->formats_len; i++) {
		if (shm->formats[i] == shm_format) {
			return true;
		}
	}
	return false;
}

#pragma GCC diagnostic pop

/* Pixman renderer, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

static const struct wlr_renderer_impl renderer_impl_pixman_r;

bool wyo_renderer_is_pixman(struct wlr_renderer *wlr_renderer) {
	return wlr_renderer->impl == &renderer_impl_pixman_r;
}

static struct wyo_pixman_renderer *get_renderer_pixman_r(
		struct wlr_renderer *wlr_renderer) {
	assert(wyo_renderer_is_pixman(wlr_renderer));
	struct wyo_pixman_renderer *renderer = wl_container_of(wlr_renderer, renderer, wlr_renderer);
	return renderer;
}

bool begin_pixman_data_ptr_access(struct wlr_buffer *wlr_buffer, pixman_image_t **image_ptr,
		uint32_t flags) {
	pixman_image_t *image = *image_ptr;

	void *data = NULL;
	uint32_t drm_format;
	size_t stride;
	if (!wyo_buffer_begin_data_ptr_access(wlr_buffer, flags,
			&data, &drm_format, &stride)) {
		return false;
	}

	// If the data pointer has changed, re-create the Pixman image. This can
	// happen if it's a client buffer and the wl_shm_pool has been resized.
	if (data != pixman_image_get_data(image)) {
		pixman_format_code_t format = get_pixman_format_from_drm(drm_format);
		assert(format != 0);

		pixman_image_t *new_image = pixman_image_create_bits_no_clear(format,
			wlr_buffer->width, wlr_buffer->height, data, stride);
		if (new_image == NULL) {
			wyo_buffer_end_data_ptr_access(wlr_buffer);
			return false;
		}

		pixman_image_unref(image);
		image = new_image;
	}

	*image_ptr = image;
	return true;
}

static struct wyo_pixman_buffer *get_buffer_pixman_r(
		struct wyo_pixman_renderer *renderer, struct wlr_buffer *wlr_buffer) {
	struct wyo_pixman_buffer *buffer;
	wl_list_for_each(buffer, &renderer->buffers, link) {
		if (buffer->buffer == wlr_buffer) {
			return buffer;
		}
	}
	return NULL;
}

static const struct wlr_texture_impl texture_impl_pixman_r;

bool wyo_texture_is_pixman(struct wlr_texture *texture) {
	return texture->impl == &texture_impl_pixman_r;
}

static struct wyo_pixman_texture *get_texture_pixman_r(
		struct wlr_texture *wlr_texture) {
	assert(wyo_texture_is_pixman(wlr_texture));
	struct wyo_pixman_texture *texture = wl_container_of(wlr_texture, texture, wlr_texture);
	return texture;
}

static void texture_destroy_pixman_r(struct wlr_texture *wlr_texture) {
	struct wyo_pixman_texture *texture = get_texture_pixman_r(wlr_texture);
	wl_list_remove(&texture->link);
	pixman_image_unref(texture->image);
	wyo_buffer_unlock(texture->buffer);
	free(texture->data);
	free(texture);
}

static bool texture_read_pixels_pixman_r(struct wlr_texture *wlr_texture,
		const struct wlr_texture_read_pixels_options *options) {
	struct wyo_pixman_texture *texture = get_texture_pixman_r(wlr_texture);

	struct wlr_box src;
	wyo_texture_read_pixels_options_get_src_box(options, wlr_texture, &src);

	pixman_format_code_t fmt = get_pixman_format_from_drm(options->format);
	if (fmt == 0) {
		fprintf(stderr, "Cannot read pixels: unsupported pixel format");
		return false;
	}

	void *p = wyo_texture_read_pixel_options_get_data(options);

	pixman_image_t *dst = pixman_image_create_bits_no_clear(fmt,
			src.width, src.height, p, options->stride);

	pixman_image_composite32(PIXMAN_OP_SRC, texture->image, NULL, dst,
			src.x, src.y, 0, 0, 0, 0, src.width, src.height);

	pixman_image_unref(dst);

	return true;
}

static uint32_t pixman_texture_preferred_read_format_pixman_r(struct wlr_texture *wlr_texture) {
	struct wyo_pixman_texture *texture = get_texture_pixman_r(wlr_texture);

	pixman_format_code_t pixman_format = pixman_image_get_format(texture->image);
	return get_drm_format_from_pixman(pixman_format);
}

static const struct wlr_texture_impl texture_impl_pixman_r = {
	.read_pixels = texture_read_pixels_pixman_r,
	.preferred_read_format = pixman_texture_preferred_read_format_pixman_r,
	.destroy = texture_destroy_pixman_r,
};

static void destroy_buffer_pixman_r(struct wyo_pixman_buffer *buffer) {
	wl_list_remove(&buffer->link);
	wl_list_remove(&buffer->buffer_destroy.link);

	pixman_image_unref(buffer->image);

	free(buffer);
}

static void handle_destroy_buffer_pixman_r(struct wl_listener *listener, void *data) {
	struct wyo_pixman_buffer *buffer =
		wl_container_of(listener, buffer, buffer_destroy);
	destroy_buffer_pixman_r(buffer);
}

static struct wyo_pixman_buffer *create_buffer_pixman_r(
		struct wyo_pixman_renderer *renderer, struct wlr_buffer *wlr_buffer) {
	struct wyo_pixman_buffer *buffer = calloc(1, sizeof(*buffer));
	if (buffer == NULL) {
		fprintf(stderr, "Allocation failed");
		return NULL;
	}
	buffer->buffer = wlr_buffer;
	buffer->renderer = renderer;

	void *data = NULL;
	uint32_t drm_format;
	size_t stride;
	if (!wyo_buffer_begin_data_ptr_access(wlr_buffer,
			WLR_BUFFER_DATA_PTR_ACCESS_READ | WLR_BUFFER_DATA_PTR_ACCESS_WRITE,
			&data, &drm_format, &stride)) {
		fprintf(stderr, "Failed to get buffer data");
		goto error_buffer;
	}
	wyo_buffer_end_data_ptr_access(wlr_buffer);

	pixman_format_code_t format = get_pixman_format_from_drm(drm_format);
	if (format == 0) {
		fprintf(stderr, "Unsupported pixman drm format 0x%"PRIX32,
				drm_format);
		goto error_buffer;
	}

	buffer->image = pixman_image_create_bits(format, wlr_buffer->width,
			wlr_buffer->height, data, stride);
	if (!buffer->image) {
		fprintf(stderr, "Failed to allocate pixman image");
		goto error_buffer;
	}

	buffer->buffer_destroy.notify = handle_destroy_buffer_pixman_r;
	wl_signal_add(&wlr_buffer->events.destroy, &buffer->buffer_destroy);

	wl_list_insert(&renderer->buffers, &buffer->link);

	fprintf(stderr, "Created pixman buffer %dx%d",
		wlr_buffer->width, wlr_buffer->height);

	return buffer;

error_buffer:
	free(buffer);
	return NULL;
}

static const struct wlr_drm_format_set *pixman_get_texture_formats_pixman_r(
		struct wlr_renderer *wlr_renderer, uint32_t buffer_caps) {
	struct wyo_pixman_renderer *renderer = get_renderer_pixman_r(wlr_renderer);
	if (buffer_caps & WLR_BUFFER_CAP_DATA_PTR) {
		return &renderer->drm_formats;
	} else {
		return NULL;
	}
}

static const struct wlr_drm_format_set *pixman_get_render_formats_pixman_r(
		struct wlr_renderer *wlr_renderer) {
	struct wyo_pixman_renderer *renderer = get_renderer_pixman_r(wlr_renderer);
	return &renderer->drm_formats;
}

static struct wyo_pixman_texture *pixman_texture_create_pixman_r(
		struct wyo_pixman_renderer *renderer, uint32_t drm_format,
		uint32_t width, uint32_t height) {
	struct wyo_pixman_texture *texture = calloc(1, sizeof(*texture));
	if (texture == NULL) {
		fprintf(stderr, "Failed to allocate pixman texture");
		return NULL;
	}

	wyo_texture_init(&texture->wlr_texture, &renderer->wlr_renderer,
		&texture_impl_pixman_r, width, height);

	texture->format_info = drm_get_pixel_format_info(drm_format);
	if (!texture->format_info) {
		fprintf(stderr, "Unsupported drm format 0x%"PRIX32, drm_format);
		free(texture);
		return NULL;
	}

	texture->format = get_pixman_format_from_drm(drm_format);
	if (texture->format == 0) {
		fprintf(stderr, "Unsupported pixman drm format 0x%"PRIX32,
				drm_format);
		free(texture);
		return NULL;
	}

	wl_list_insert(&renderer->textures, &texture->link);

	return texture;
}

static struct wlr_texture *pixman_texture_from_buffer_pixman_r(
		struct wlr_renderer *wlr_renderer, struct wlr_buffer *buffer) {
	struct wyo_pixman_renderer *renderer = get_renderer_pixman_r(wlr_renderer);

	void *data = NULL;
	uint32_t drm_format;
	size_t stride;
	if (!wyo_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ,
			&data, &drm_format, &stride)) {
		return NULL;
	}
	wyo_buffer_end_data_ptr_access(buffer);

	struct wyo_pixman_texture *texture = pixman_texture_create_pixman_r(renderer,
		drm_format, buffer->width, buffer->height);
	if (texture == NULL) {
		return NULL;
	}

	texture->image = pixman_image_create_bits_no_clear(texture->format,
		buffer->width, buffer->height, data, stride);
	if (!texture->image) {
		fprintf(stderr, "Failed to create pixman image");
		wl_list_remove(&texture->link);
		free(texture);
		return NULL;
	}

	texture->buffer = wyo_buffer_lock(buffer);

	return &texture->wlr_texture;
}

static void pixman_destroy_pixman_r(struct wlr_renderer *wlr_renderer) {
	struct wyo_pixman_renderer *renderer = get_renderer_pixman_r(wlr_renderer);

	struct wyo_pixman_buffer *buffer, *buffer_tmp;
	wl_list_for_each_safe(buffer, buffer_tmp, &renderer->buffers, link) {
		destroy_buffer_pixman_r(buffer);
	}

	struct wyo_pixman_texture *tex, *tex_tmp;
	wl_list_for_each_safe(tex, tex_tmp, &renderer->textures, link) {
		wyo_texture_destroy(&tex->wlr_texture);
	}

	wyo_drm_format_set_finish(&renderer->drm_formats);

	free(renderer);
}

static struct wlr_render_pass *pixman_begin_buffer_pass_pixman_r(struct wlr_renderer *wlr_renderer,
		struct wlr_buffer *wlr_buffer, const struct wlr_buffer_pass_options *options) {
	struct wyo_pixman_renderer *renderer = get_renderer_pixman_r(wlr_renderer);

	struct wyo_pixman_buffer *buffer = get_buffer_pixman_r(renderer, wlr_buffer);
	if (buffer == NULL) {
		buffer = create_buffer_pixman_r(renderer, wlr_buffer);
	}
	if (buffer == NULL) {
		return NULL;
	}

	struct wyo_pixman_render_pass *pass = begin_pixman_render_pass(buffer);
	if (pass == NULL) {
		return NULL;
	}
	return &pass->base;
}

static const struct wlr_renderer_impl renderer_impl_pixman_r = {
	.get_texture_formats = pixman_get_texture_formats_pixman_r,
	.get_render_formats = pixman_get_render_formats_pixman_r,
	.texture_from_buffer = pixman_texture_from_buffer_pixman_r,
	.destroy = pixman_destroy_pixman_r,
	.begin_buffer_pass = pixman_begin_buffer_pass_pixman_r,
};

struct wlr_renderer *wyo_pixman_renderer_create(void) {
	struct wyo_pixman_renderer *renderer = calloc(1, sizeof(*renderer));
	if (renderer == NULL) {
		return NULL;
	}

	fprintf(stderr, "Creating pixman renderer");
	wyo_renderer_init(&renderer->wlr_renderer, &renderer_impl_pixman_r, WLR_BUFFER_CAP_DATA_PTR);
	renderer->wlr_renderer.features.output_color_transform = false;
	wl_list_init(&renderer->buffers);
	wl_list_init(&renderer->textures);

	size_t len = 0;
	const uint32_t *formats = get_pixman_drm_formats(&len);

	for (size_t i = 0; i < len; ++i) {
		wyo_drm_format_set_add(&renderer->drm_formats, formats[i],
			DRM_FORMAT_MOD_INVALID);
		wyo_drm_format_set_add(&renderer->drm_formats, formats[i],
			DRM_FORMAT_MOD_LINEAR);
	}

	return &renderer->wlr_renderer;
}

pixman_image_t *wyo_pixman_renderer_get_buffer_image(
		struct wlr_renderer *wlr_renderer, struct wlr_buffer *wlr_buffer) {
	struct wyo_pixman_renderer *renderer = get_renderer_pixman_r(wlr_renderer);
	struct wyo_pixman_buffer *buffer = get_buffer_pixman_r(renderer, wlr_buffer);
	if (!buffer) {
		buffer = create_buffer_pixman_r(renderer, wlr_buffer);
	}
	if (!buffer) {
		return NULL;
	}
	return buffer->image;
}

pixman_image_t *wyo_pixman_texture_get_image(struct wlr_texture *wlr_texture) {
	struct wyo_pixman_texture *texture = get_texture_pixman_r(wlr_texture);
	return texture->image;
}

static const struct wlr_render_pass_impl render_pass_impl_pixman_p;

static struct wyo_pixman_render_pass *get_render_pass_pixman_p(struct wlr_render_pass *wlr_pass) {
	assert(wlr_pass->impl == &render_pass_impl_pixman_p);
	struct wyo_pixman_render_pass *pass = wl_container_of(wlr_pass, pass, base);
	return pass;
}

static struct wyo_pixman_texture *get_texture_pixman_p(struct wlr_texture *wlr_texture) {
	assert(wyo_texture_is_pixman(wlr_texture));
	struct wyo_pixman_texture *texture = wl_container_of(wlr_texture, texture, wlr_texture);
	return texture;
}

static bool render_pass_submit_pixman_p(struct wlr_render_pass *wlr_pass) {
	struct wyo_pixman_render_pass *pass = get_render_pass_pixman_p(wlr_pass);

	wyo_buffer_end_data_ptr_access(pass->buffer->buffer);
	wyo_buffer_unlock(pass->buffer->buffer);
	free(pass);

	return true;
}

static pixman_op_t get_pixman_blending_pixman_p(enum wlr_render_blend_mode mode) {
	switch (mode) {
	case WLR_RENDER_BLEND_MODE_PREMULTIPLIED:
		return PIXMAN_OP_OVER;
	case WLR_RENDER_BLEND_MODE_NONE:
		return PIXMAN_OP_SRC;
	}
	abort();
}

static void render_pass_add_texture_pixman_p(struct wlr_render_pass *wlr_pass,
		const struct wlr_render_texture_options *options) {
	struct wyo_pixman_render_pass *pass = get_render_pass_pixman_p(wlr_pass);
	struct wyo_pixman_texture *texture = get_texture_pixman_p(options->texture);
	struct wyo_pixman_buffer *buffer = pass->buffer;

	if (texture->buffer != NULL && !begin_pixman_data_ptr_access(texture->buffer,
			&texture->image, WLR_BUFFER_DATA_PTR_ACCESS_READ)) {
		return;
	}

	pixman_op_t op = get_pixman_blending_pixman_p(options->blend_mode);
	pixman_image_set_clip_region32(buffer->image, options->clip);

	struct wlr_fbox src_fbox;
	wlr_render_texture_options_get_src_box(options, &src_fbox);
	struct wlr_box src_box = {
		.x = roundf(src_fbox.x),
		.y = roundf(src_fbox.y),
		.width = roundf(src_fbox.width),
		.height = roundf(src_fbox.height),
	};

	struct wlr_box dst_box;
	wlr_render_texture_options_get_dst_box(options, &dst_box);

	pixman_image_t *mask = NULL;
	float alpha = wlr_render_texture_options_get_alpha(options);
	if (alpha != 1) {
		mask = pixman_image_create_solid_fill(&(struct pixman_color){
			.alpha = 0xFFFF * alpha,
		});
	}

	// Rotate the source size into destination coordinates
	struct wlr_box src_box_transformed;
	wyo_box_transform(&src_box_transformed, &src_box, options->transform,
		buffer->buffer->width, buffer->buffer->height);

	if (options->transform != WL_OUTPUT_TRANSFORM_NORMAL ||
			src_box_transformed.width != dst_box.width ||
			src_box_transformed.height != dst_box.height) {
		// Cosinus/sinus values are exact integers for enum wl_output_transform entries
		int tr_cos = 1, tr_sin = 0, tr_x = 0, tr_y = 0;
		switch (options->transform) {
		case WL_OUTPUT_TRANSFORM_NORMAL:
		case WL_OUTPUT_TRANSFORM_FLIPPED:
			break;
		case WL_OUTPUT_TRANSFORM_90:
		case WL_OUTPUT_TRANSFORM_FLIPPED_90:
			tr_cos = 0;
			tr_sin = 1;
			tr_y = src_box.width;
			break;
		case WL_OUTPUT_TRANSFORM_180:
		case WL_OUTPUT_TRANSFORM_FLIPPED_180:
			tr_cos = -1;
			tr_sin = 0;
			tr_x = src_box.width;
			tr_y = src_box.height;
			break;
		case WL_OUTPUT_TRANSFORM_270:
		case WL_OUTPUT_TRANSFORM_FLIPPED_270:
			tr_cos = 0;
			tr_sin = -1;
			tr_x = src_box.height;
			break;
		}

		// Pixman transforms are generally the opposite of what you expect because they
		// apply to the coordinate system rather than the image.  The comments here
		// refer to what happens to the image, so all the code between
		// pixman_transform_init_identity() and pixman_image_set_transform() is probably
		// best read backwards.  Also this means translations are in the opposite
		// direction, imagine them as moving the origin around rather than moving the
		// image.
		//
		// Beware that this doesn't work quite the same as wp_viewporter: We apply crop
		// before transform and scale, whereas it defines crop in post-transform-scale
		// coordinates.  But this only applies to internal wlroots code - the viewporter
		// extension code makes sure that to clients everything works as it should.

		struct pixman_transform transform;
		pixman_transform_init_identity(&transform);

		// Apply scaling to get to the dst_box size.  Because the scaling is applied last
		// it depends on the whether the rotation swapped width and height, which is why
		// we use src_box_transformed instead of src_box.
		pixman_transform_scale(&transform, NULL,
			pixman_double_to_fixed(src_box_transformed.width / (double)dst_box.width),
			pixman_double_to_fixed(src_box_transformed.height / (double)dst_box.height));

		// pixman rotates about the origin which again leaves everything outside of the
		// viewport.  Translate the result so that its new top-left corner is back at the
		// origin.
		pixman_transform_translate(&transform, NULL,
			-pixman_int_to_fixed(tr_x), -pixman_int_to_fixed(tr_y));

		// Apply the rotation
		pixman_transform_rotate(&transform, NULL,
			pixman_int_to_fixed(tr_cos), pixman_int_to_fixed(tr_sin));

		// Apply flip before rotation
		if (options->transform >= WL_OUTPUT_TRANSFORM_FLIPPED) {
			// The flip leaves everything left of the Y axis which is outside the
			// viewport. So translate everything back into the viewport.
			pixman_transform_translate(&transform, NULL,
				-pixman_int_to_fixed(src_box.width), pixman_int_to_fixed(0));
			// Flip by applying a scale of -1 to the X axis
			pixman_transform_scale(&transform, NULL,
				pixman_int_to_fixed(-1), pixman_int_to_fixed(1));
		}

		// Apply the translation for source crop so the origin is now at the top-left of
		// the region we're actually using.  Do this last so all the other transforms
		// apply on top of this.
		pixman_transform_translate(&transform, NULL,
			pixman_int_to_fixed(src_box.x), pixman_int_to_fixed(src_box.y));

		pixman_image_set_transform(texture->image, &transform);

		switch (options->filter_mode) {
		case WLR_SCALE_FILTER_BILINEAR:
			pixman_image_set_repeat(texture->image, PIXMAN_REPEAT_PAD);
			pixman_image_set_filter(texture->image, PIXMAN_FILTER_BILINEAR, NULL, 0);
			break;
		case WLR_SCALE_FILTER_NEAREST:
			pixman_image_set_filter(texture->image, PIXMAN_FILTER_NEAREST, NULL, 0);
			break;
		}

		// Now composite the result onto the pass buffer.  We specify a source origin of 0,0
		// because the x,y part of source crop is already done using the transform. The
		// width,height part of source crop is done here by the width and height we pass:
		// because of the scaling, cropping at the end by dst_box.{width,height} is
		// equivalent to if we cropped at the start by src_box.{width,height}.
		pixman_image_composite32(op, texture->image, mask, buffer->image,
			0, 0, // source x,y
			0, 0, // mask x,y
			dst_box.x, dst_box.y, // dest x,y
			dst_box.width, dst_box.height // composite width,height
		);

		pixman_image_set_transform(texture->image, NULL);
	} else {
		// No transforms or crop needed, just a straight blit from the source
		pixman_image_set_transform(texture->image, NULL);
		pixman_image_composite32(op, texture->image, mask, buffer->image,
			src_box.x, src_box.y, 0, 0, dst_box.x, dst_box.y,
			src_box.width, src_box.height);
	}

	pixman_image_set_clip_region32(buffer->image, NULL);

	if (texture->buffer != NULL) {
		wyo_buffer_end_data_ptr_access(texture->buffer);
	}

	if (mask != NULL) {
		pixman_image_unref(mask);
	}
}

static void render_pass_add_rect_pixman_p(struct wlr_render_pass *wlr_pass,
		const struct wlr_render_rect_options *options) {
	struct wyo_pixman_render_pass *pass = get_render_pass_pixman_p(wlr_pass);
	struct wyo_pixman_buffer *buffer = pass->buffer;
	struct wlr_box box;
	wlr_render_rect_options_get_box(options, pass->buffer->buffer, &box);

	pixman_op_t op = get_pixman_blending_pixman_p(options->color.a == 1 ?
		WLR_RENDER_BLEND_MODE_NONE : options->blend_mode);

	struct pixman_color color = {
		.red = options->color.r * 0xFFFF,
		.green = options->color.g * 0xFFFF,
		.blue = options->color.b * 0xFFFF,
		.alpha = options->color.a * 0xFFFF,
	};

	pixman_image_t *fill = pixman_image_create_solid_fill(&color);

	pixman_image_set_clip_region32(buffer->image, options->clip);
	pixman_image_composite32(op, fill, NULL, buffer->image,
		0, 0, 0, 0, box.x, box.y, box.width, box.height);
	pixman_image_set_clip_region32(buffer->image, NULL);

	pixman_image_unref(fill);
}

static const struct wlr_render_pass_impl render_pass_impl_pixman_p = {
	.submit = render_pass_submit_pixman_p,
	.add_texture = render_pass_add_texture_pixman_p,
	.add_rect = render_pass_add_rect_pixman_p,
};

struct wyo_pixman_render_pass *begin_pixman_render_pass(
		struct wyo_pixman_buffer *buffer) {
	struct wyo_pixman_render_pass *pass = calloc(1, sizeof(*pass));
	if (pass == NULL) {
		return NULL;
	}

	wyo_render_pass_init(&pass->base, &render_pass_impl_pixman_p);

	if (!begin_pixman_data_ptr_access(buffer->buffer, &buffer->image,
			WLR_BUFFER_DATA_PTR_ACCESS_READ | WLR_BUFFER_DATA_PTR_ACCESS_WRITE)) {
		free(pass);
		return NULL;
	}

	wyo_buffer_lock(buffer->buffer);
	pass->buffer = buffer;

	return pass;
}

static const struct wyo_pixman_pixel_format formats_pixman_pf[] = {
	{
		.drm_format = DRM_FORMAT_ARGB8888,
#if WLR_BIG_ENDIAN
		.pixman_format = PIXMAN_b8g8r8a8,
#else
		.pixman_format = PIXMAN_a8r8g8b8,
#endif
	},
	{
		.drm_format = DRM_FORMAT_XBGR8888,
#if WLR_BIG_ENDIAN
		.pixman_format = PIXMAN_r8g8b8x8,
#else
		.pixman_format = PIXMAN_x8b8g8r8,
#endif
	},
	{
		.drm_format = DRM_FORMAT_XRGB8888,
#if WLR_BIG_ENDIAN
		.pixman_format = PIXMAN_b8g8r8x8,
#else
		.pixman_format = PIXMAN_x8r8g8b8,
#endif
	},
	{
		.drm_format = DRM_FORMAT_ABGR8888,
#if WLR_BIG_ENDIAN
		.pixman_format = PIXMAN_r8g8b8a8,
#else
		.pixman_format = PIXMAN_a8b8g8r8,
#endif
	},
	{
		.drm_format = DRM_FORMAT_RGBA8888,
#if WLR_BIG_ENDIAN
		.pixman_format = PIXMAN_a8b8g8r8,
#else
		.pixman_format = PIXMAN_r8g8b8a8,
#endif
	},
	{
		.drm_format = DRM_FORMAT_RGBX8888,
#if WLR_BIG_ENDIAN
		.pixman_format = PIXMAN_x8b8g8r8,
#else
		.pixman_format = PIXMAN_r8g8b8x8,
#endif
	},
	{
		.drm_format = DRM_FORMAT_BGRA8888,
#if WLR_BIG_ENDIAN
		.pixman_format = PIXMAN_a8r8g8b8,
#else
		.pixman_format = PIXMAN_b8g8r8a8,
#endif
	},
	{
		.drm_format = DRM_FORMAT_BGRX8888,
#if WLR_BIG_ENDIAN
		.pixman_format = PIXMAN_x8r8g8b8,
#else
		.pixman_format = PIXMAN_b8g8r8x8,
#endif
	},
#if WLR_LITTLE_ENDIAN
	// Since DRM formats are always little-endian, they don't have an
	// equivalent on big-endian if their components are spanning across
	// multiple bytes.
	{
		.drm_format = DRM_FORMAT_RGB565,
		.pixman_format = PIXMAN_r5g6b5,
	},
	{
		.drm_format = DRM_FORMAT_BGR565,
		.pixman_format = PIXMAN_b5g6r5,
	},
	{
		.drm_format = DRM_FORMAT_ARGB2101010,
		.pixman_format = PIXMAN_a2r10g10b10,
	},
	{
		.drm_format = DRM_FORMAT_XRGB2101010,
		.pixman_format = PIXMAN_x2r10g10b10,
	},
	{
		.drm_format = DRM_FORMAT_ABGR2101010,
		.pixman_format = PIXMAN_a2b10g10r10,
	},
	{
		.drm_format = DRM_FORMAT_XBGR2101010,
		.pixman_format = PIXMAN_x2b10g10r10,
	},
	{
		.drm_format = DRM_FORMAT_ABGR16161616,
		.pixman_format = PIXMAN_a16b16g16r16,
	},
#endif
};

pixman_format_code_t get_pixman_format_from_drm(uint32_t fmt) {
	for (size_t i = 0; i < sizeof(formats_pixman_pf) / sizeof(*formats_pixman_pf); ++i) {
		if (formats_pixman_pf[i].drm_format == fmt) {
			return formats_pixman_pf[i].pixman_format;
		}
	}

	fprintf(stderr, "DRM format 0x%"PRIX32" has no pixman equivalent", fmt);
	return 0;
}

uint32_t get_drm_format_from_pixman(pixman_format_code_t fmt) {
	for (size_t i = 0; i < sizeof(formats_pixman_pf) / sizeof(*formats_pixman_pf); ++i) {
		if (formats_pixman_pf[i].pixman_format == fmt) {
			return formats_pixman_pf[i].drm_format;
		}
	}

	fprintf(stderr, "pixman format 0x%"PRIX32" has no drm equivalent", fmt);
	return DRM_FORMAT_INVALID;
}

const uint32_t *get_pixman_drm_formats(size_t *len) {
	static uint32_t drm_formats[sizeof(formats_pixman_pf) / sizeof(formats_pixman_pf[0])];
	*len = sizeof(formats_pixman_pf) / sizeof(formats_pixman_pf[0]);
	for (size_t i = 0; i < sizeof(formats_pixman_pf) / sizeof(formats_pixman_pf[0]); i++) {
		drm_formats[i] = formats_pixman_pf[i].drm_format;
	}
	return drm_formats;
}

#pragma GCC diagnostic pop

/* Color/syncobj converters and surface-state getters, ported in-tree from wlroots 0.20.2 (MIT). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

enum wlr_color_named_primaries wyo_color_manager_v1_primaries_to_wlr(enum wp_color_manager_v1_primaries primaries) {
	switch (primaries) {
	case WP_COLOR_MANAGER_V1_PRIMARIES_SRGB:
		return WLR_COLOR_NAMED_PRIMARIES_SRGB;
	case WP_COLOR_MANAGER_V1_PRIMARIES_BT2020:
		return WLR_COLOR_NAMED_PRIMARIES_BT2020;
	default:
		return WLR_COLOR_NAMED_PRIMARIES_SRGB;
	}
}

enum wlr_color_transfer_function wyo_color_manager_v1_transfer_function_to_wlr(enum wp_color_manager_v1_transfer_function tf) {
	switch (tf) {
	case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4:
		return WLR_COLOR_TRANSFER_FUNCTION_SRGB;
	case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ:
		return WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ;
	case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR:
		return WLR_COLOR_TRANSFER_FUNCTION_EXT_LINEAR;
	case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22:
		return WLR_COLOR_TRANSFER_FUNCTION_GAMMA22;
	case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886:
		return WLR_COLOR_TRANSFER_FUNCTION_BT1886;
	default:
		return WLR_COLOR_TRANSFER_FUNCTION_GAMMA22;
	}
}

enum wlr_color_encoding wyo_color_representation_v1_color_encoding_to_wlr(
		enum wp_color_representation_surface_v1_coefficients wp_val) {
	switch (wp_val) {
	case WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_IDENTITY:
		return WLR_COLOR_ENCODING_IDENTITY;
	case WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT709:
		return WLR_COLOR_ENCODING_BT709;
	case WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_FCC:
		return WLR_COLOR_ENCODING_FCC;
	case WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT601:
		return WLR_COLOR_ENCODING_BT601;
	case WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_SMPTE240:
		return WLR_COLOR_ENCODING_SMPTE240;
	case WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT2020:
		return WLR_COLOR_ENCODING_BT2020;
	case WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT2020_CL:
		return WLR_COLOR_ENCODING_BT2020_CL;
	case WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_ICTCP:
		return WLR_COLOR_ENCODING_ICTCP;
	}
	// Out-of-range client-supplied value: identity fallback.
	return WLR_COLOR_ENCODING_IDENTITY;
}

enum wlr_color_range wyo_color_representation_v1_color_range_to_wlr(
		enum wp_color_representation_surface_v1_range wp_val) {
	switch (wp_val) {
	case WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_LIMITED:
		return  WLR_COLOR_RANGE_LIMITED;
	case WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_FULL:
		return WLR_COLOR_RANGE_FULL;
	}
	return WLR_COLOR_RANGE_FULL;
}
/* The wyo_surface_get_image_description_v1_data() getter is implemented
 * with the color management protocol port in server.c. */
/* DMA-BUF attributes, ported in-tree from wlroots 0.20.2 (MIT). */
void wyo_dmabuf_attributes_finish(struct wlr_dmabuf_attributes *attribs) {
	for (int i = 0; i < attribs->n_planes; ++i) {
		close(attribs->fd[i]);
		attribs->fd[i] = -1;
	}
	attribs->n_planes = 0;
}
bool wyo_dmabuf_attributes_copy(struct wlr_dmabuf_attributes *dst, const struct wlr_dmabuf_attributes *src) {
	*dst = *src;
	int i;
	for (i = 0; i < src->n_planes; ++i) {
		dst->fd[i] = fcntl(src->fd[i], F_DUPFD_CLOEXEC, 0);
		if (dst->fd[i] < 0) {
			fprintf(stderr, "fcntl(F_DUPFD_CLOEXEC) failed");
			goto error;
		}
	}
	return true;
error:
	for (int j = 0; j < i; j++) {
		close(dst->fd[j]);
		dst->fd[j] = -1;
	}
	dst->n_planes = 0;
	return false;
}
/* Log verbosity: wlroots' log.c defaults to WLR_ERROR and is raised
 * by compositors; wyoWM logs via fprintf, so expose a simple level. */
enum wlr_log_importance wyo_log_get_verbosity(void) {
	const char *env = getenv("WYO_LOG_LEVEL");
	if (env && strcmp(env, "debug") == 0) return WLR_DEBUG;
	if (env && strcmp(env, "error") == 0) return WLR_ERROR;
	return WLR_INFO;
}

#pragma GCC diagnostic pop

/* Logging core used by the vendored wlroots headers' wlr_log macro. */
void _wlr_vlog(enum wlr_log_importance verbosity, const char *fmt, va_list args) {
	if (verbosity > wyo_log_get_verbosity()) return;
	const char *names[] = {"", "ERROR", "INFO", "DEBUG"};
	fprintf(stderr, "[%s] ", (verbosity >= 0 && verbosity < 4) ? names[verbosity] : "?");
	vfprintf(stderr, fmt, args);
	fprintf(stderr, "\n");
}
void _wlr_log(enum wlr_log_importance verbosity, const char *fmt, ...) {
	va_list args;
	va_start(args, fmt);
	_wlr_vlog(verbosity, fmt, args);
	va_end(args);
}
