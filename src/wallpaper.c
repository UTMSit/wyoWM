#define _GNU_SOURCE
#include "wallpaper.h"
#include "output.h"
#include "server.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <drm_fourcc.h>
#include <dlfcn.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/render/pass.h>
#include "render.h"
#include <wlr/types/wlr_buffer.h>


/* GdkPixbuf is only needed to decode a wallpaper image. Load it lazily
 * so GLib/GIO/GObject stay out of RSS for sessions with no wallpaper
 * (and are never unloaded afterwards: GObject types are process-global
 * once registered, so the handle intentionally leaks). */
typedef struct _GdkPixbuf GdkPixbuf;
/* Opaque GError: we only pass pointers through to libgdk_pixbuf/libglib;
 * the message field is read via the documented first member. */
struct _GError {
    const char *message;
    int domain;
    int code;
};
typedef struct _GError GError;
typedef unsigned char guchar;

typedef GdkPixbuf *(*gdk_pixbuf_new_from_file_fn)(const char *, GError **);
typedef GdkPixbuf *(*gdk_pixbuf_add_alpha_fn)(GdkPixbuf *, int, int, int, int);
typedef void (*g_object_unref_fn)(void *);
typedef void (*g_error_free_fn)(GError *);
typedef int (*gdk_pixbuf_get_n_channels_fn)(GdkPixbuf *);
typedef int (*gdk_pixbuf_get_width_fn)(GdkPixbuf *);
typedef int (*gdk_pixbuf_get_height_fn)(GdkPixbuf *);
typedef int (*gdk_pixbuf_get_rowstride_fn)(GdkPixbuf *);
typedef const guchar *(*gdk_pixbuf_get_pixels_fn)(GdkPixbuf *);

typedef struct {
    gdk_pixbuf_new_from_file_fn new_from_file;
    gdk_pixbuf_add_alpha_fn add_alpha;
    g_object_unref_fn object_unref;
    g_error_free_fn error_free;
    gdk_pixbuf_get_n_channels_fn get_n_channels;
    gdk_pixbuf_get_width_fn get_width;
    gdk_pixbuf_get_height_fn get_height;
    gdk_pixbuf_get_rowstride_fn get_rowstride;
    gdk_pixbuf_get_pixels_fn get_pixels;
} PixbufApi;

static PixbufApi pixbuf_api;
static int pixbuf_api_tried;
static int pixbuf_api_failed;

static void *pixbuf_sym(void *handle, const char *name) {
    return dlsym(handle, name);
}

static const PixbufApi *load_pixbuf_api(void) {
    if (pixbuf_api_tried) {
        return pixbuf_api_failed ? NULL : &pixbuf_api;
    }
    pixbuf_api_tried = 1;

    static const char *const sonames[] = {
        "libgdk_pixbuf-2.0.so.0",
        "libgdk_pixbuf-2.0.so",
        NULL,
    };
    void *handle = NULL;
    for (int i = 0; sonames[i] && !handle; i++) {
        handle = dlopen(sonames[i], RTLD_LAZY | RTLD_LOCAL);
    }
    if (!handle) {
        fprintf(stderr, "wyoWM: wallpaper: libgdk_pixbuf-2.0 not available: %s\n",
                dlerror() ? dlerror() : "unknown dlopen error");
        pixbuf_api_failed = 1;
        return NULL;
    }
    /* Intentionally leak handle: GObject types unload unsafely. */

#define LOAD_PIXBUF_SYM(field, name) \
    pixbuf_api.field = (typeof(pixbuf_api.field))pixbuf_sym(handle, name)
    LOAD_PIXBUF_SYM(new_from_file, "gdk_pixbuf_new_from_file");
    LOAD_PIXBUF_SYM(add_alpha, "gdk_pixbuf_add_alpha");
    LOAD_PIXBUF_SYM(object_unref, "g_object_unref");
    LOAD_PIXBUF_SYM(error_free, "g_error_free");
    LOAD_PIXBUF_SYM(get_n_channels, "gdk_pixbuf_get_n_channels");
    LOAD_PIXBUF_SYM(get_width, "gdk_pixbuf_get_width");
    LOAD_PIXBUF_SYM(get_height, "gdk_pixbuf_get_height");
    LOAD_PIXBUF_SYM(get_rowstride, "gdk_pixbuf_get_rowstride");
    LOAD_PIXBUF_SYM(get_pixels, "gdk_pixbuf_get_pixels");
#undef LOAD_PIXBUF_SYM

    if (!pixbuf_api.new_from_file || !pixbuf_api.add_alpha ||
        !pixbuf_api.object_unref || !pixbuf_api.error_free ||
        !pixbuf_api.get_n_channels || !pixbuf_api.get_width ||
        !pixbuf_api.get_height || !pixbuf_api.get_rowstride ||
        !pixbuf_api.get_pixels) {
        fprintf(stderr, "wyoWM: wallpaper: libgdk_pixbuf-2.0 missing required symbols\n");
        pixbuf_api_failed = 1;
        return NULL;
    }
    return &pixbuf_api;
}

bool wallpaper_load_file(
    struct wlr_renderer *renderer,
    struct wlr_allocator *allocator,
    const char *path,
    struct wlr_buffer **buffer,
    int *width,
    int *height
) {
    if (!renderer || !allocator || !path || !*path || !buffer) return false;

    const PixbufApi *api = load_pixbuf_api();
    if (!api) return false;

    GError *load_error = NULL;
    GdkPixbuf *pixbuf = api->new_from_file(path, &load_error);
    if (!pixbuf) {
        fprintf(stderr, "wyoWM: wallpaper: cannot load %s: %s\n", path,
                (load_error && load_error->message) ? load_error->message : "unknown");
        if (load_error) api->error_free(load_error);
        return false;
    }

    GdkPixbuf *source = pixbuf;
    GdkPixbuf *alpha = NULL;
    if (api->get_n_channels(pixbuf) < 4) {
        alpha = api->add_alpha(pixbuf, 0, 0, 0, 0);
        if (!alpha) { api->object_unref(pixbuf); return false; }
        source = alpha;
    }

    int w = api->get_width(source);
    int h = api->get_height(source);
    if (w <= 0 || h <= 0) {
        if (alpha) api->object_unref(alpha);
        api->object_unref(pixbuf);
        return false;
    }

    int src_stride = api->get_rowstride(source);
    const guchar *src = api->get_pixels(source);

    size_t stride = (size_t)w * 4;
    size_t pixel_size = stride * (size_t)h;
    uint8_t *pixels = malloc(pixel_size);
    if (!pixels) {
        if (alpha) api->object_unref(alpha);
        api->object_unref(pixbuf);
        return false;
    }

    for (int y = 0; y < h; y++) {
        const guchar *src_row = src + (size_t)y * (size_t)src_stride;
        uint8_t *dst_row = pixels + (size_t)y * stride;
        for (int x = 0; x < w; x++) {
            const guchar *px = src_row + (size_t)x * 4;
            uint8_t *dst = dst_row + (size_t)x * 4;
            dst[0] = px[2];
            dst[1] = px[1];
            dst[2] = px[0];
            dst[3] = px[3];
        }
    }

    struct wlr_texture *texture = wyo_texture_from_pixels(
        renderer, DRM_FORMAT_ARGB8888, (uint32_t)stride, (uint32_t)w, (uint32_t)h, pixels
    );
    free(pixels);
    if (alpha) api->object_unref(alpha);
    api->object_unref(pixbuf);

    if (!texture) {
        fprintf(stderr, "wyoWM: wallpaper: wyo_texture_from_pixels failed\n");
        return false;
    }

    const struct wlr_drm_format_set *formats = wyo_renderer_get_texture_formats(renderer, WLR_BUFFER_CAP_DATA_PTR);
    if (!formats) {
        formats = wyo_renderer_get_texture_formats(renderer, 0);
    }

    struct wlr_buffer *buf = NULL;
    if (formats) {
        const struct wlr_drm_format *format = wyo_drm_format_set_get(formats, DRM_FORMAT_ARGB8888);
        if (!format) format = wyo_drm_format_set_get(formats, DRM_FORMAT_XRGB8888);
        if (format) {
            buf = wyo_allocator_create_buffer(allocator, w, h, format);
        }
    }

    if (!buf) {
        fprintf(stderr, "wyoWM: wallpaper: wyo_allocator_create_buffer failed\n");
        wyo_texture_destroy(texture);
        return false;
    }

    wyo_buffer_lock(buf);
    struct wlr_buffer_pass_options opts = {0};
    struct wlr_render_pass *pass = wyo_renderer_begin_buffer_pass(renderer, buf, &opts);
    if (pass) {
        struct wlr_render_texture_options tex_opts = {0};
        tex_opts.texture = texture;
        wyo_render_pass_add_texture(pass, &tex_opts);
        wyo_render_pass_submit(pass);
    } else {
        fprintf(stderr, "wyoWM: wallpaper: wyo_renderer_begin_buffer_pass failed\n");
    }
    wyo_buffer_unlock(buf);

    (void)wyo_buffer_lock(buf);

    wyo_texture_destroy(texture);

    *buffer = buf;
    if (width) *width = w;
    if (height) *height = h;
    return true;
}

void wallpaper_configure_output(Output *output) {
	if (!output) return;
	Server *server = output->server;
	if (!server->wallpaper_buffer || server->wallpaper_width <= 0 || server->wallpaper_height <= 0) {
		if (output->wallpaper) {
			wyo_scene_node_destroy(&output->wallpaper->node);
			output->wallpaper = NULL;
			output->wallpaper_buffer = NULL;
		}
		return;
	}
	if (output->wallpaper && output->wallpaper_buffer != server->wallpaper_buffer) {
		wyo_scene_node_destroy(&output->wallpaper->node);
		output->wallpaper = NULL;
		output->wallpaper_buffer = NULL;
	}
	if (!output->wallpaper) {
		output->wallpaper = wyo_scene_buffer_create(server->scene_tree, server->wallpaper_buffer);
		if (!output->wallpaper) return;
		output->wallpaper_buffer = server->wallpaper_buffer;
		wyo_scene_node_lower_to_bottom(&output->wallpaper->node);
	}
	int tex_w = server->wallpaper_width;
	int tex_h = server->wallpaper_height;
	int out_w = output->width;
	int out_h = output->height;
	if (out_w <= 0 || out_h <= 0) return;
	WallpaperMode mode = server->config.wallpaper_mode;
	if (mode == WALLPAPER_MODE_TILE) mode = WALLPAPER_MODE_FILL;
	if (mode == WALLPAPER_MODE_STRETCH) {
		wyo_scene_node_set_position(&output->wallpaper->node, output->x, output->y);
		wyo_scene_buffer_set_source_box(output->wallpaper, NULL);
		wyo_scene_buffer_set_dest_size(output->wallpaper, out_w, out_h);
		return;
	}
	if (mode == WALLPAPER_MODE_FILL) {
		double scale_x = (double)out_w / (double)tex_w;
		double scale_y = (double)out_h / (double)tex_h;
		double scale = scale_x > scale_y ? scale_x : scale_y;
		double src_w = (double)out_w / scale;
		double src_h = (double)out_h / scale;
		double src_x = ((double)tex_w - src_w) / 2.0;
		double src_y = ((double)tex_h - src_h) / 2.0;
		struct wlr_fbox box = { .x = src_x, .y = src_y, .width = src_w, .height = src_h };
		wyo_scene_node_set_position(&output->wallpaper->node, output->x, output->y);
		wyo_scene_buffer_set_source_box(output->wallpaper, &box);
		wyo_scene_buffer_set_dest_size(output->wallpaper, out_w, out_h);
		return;
	}
	if (mode == WALLPAPER_MODE_FIT) {
		double scale_x = (double)out_w / (double)tex_w;
		double scale_y = (double)out_h / (double)tex_h;
		double scale = scale_x < scale_y ? scale_x : scale_y;
		int dest_w = (int)((double)tex_w * scale);
		int dest_h = (int)((double)tex_h * scale);
		int x = output->x + (out_w - dest_w) / 2;
		int y = output->y + (out_h - dest_h) / 2;
		wyo_scene_node_set_position(&output->wallpaper->node, x, y);
		wyo_scene_buffer_set_source_box(output->wallpaper, NULL);
		wyo_scene_buffer_set_dest_size(output->wallpaper, dest_w, dest_h);
		return;
	}
	int x = output->x + (out_w - tex_w) / 2;
	int y = output->y + (out_h - tex_h) / 2;
	wyo_scene_node_set_position(&output->wallpaper->node, x, y);
	wyo_scene_buffer_set_source_box(output->wallpaper, NULL);
	wyo_scene_buffer_set_dest_size(output->wallpaper, tex_w, tex_h);
}
