#ifndef BLUR_H
#define BLUR_H

#include <stdbool.h>
#include <GLES2/gl2.h>

#define BLUR_MAX_TAPS 17

struct wyo_scene_node;

typedef struct BlurRect {
	int x;
	int y;
	int w;
	int h;
	float strength;
	int mode; /* 0=classic, 1=liquid (see Config BlurMode) */
	float corner_radius; /* liquid SDF radius in output px */
	/* Scene node whose stacking position this rect belongs to
	 * (view root tree or buffer node). Used by the post-blur
	 * ABOVE passes to avoid repainting below-stack content
	 * over the blur composite. */
	struct wyo_scene_node *node;
} BlurRect;

typedef struct BlurContext {
	GLuint copy_prog;
	GLuint blur_prog;
	GLuint liquid_prog;

	GLint liquid_u_sharp;
	GLint liquid_u_blur;
	GLint liquid_u_uv_rect;
	GLint liquid_u_rect_px;
	GLint liquid_u_alpha;
	GLint liquid_u_rim;
	GLint liquid_u_radius;

	GLint copy_u_tex;
	GLint copy_u_uv_rect;
	GLint copy_u_alpha;

	GLint blur_u_tex;
	GLint blur_u_texel;
	GLint blur_u_dir;
	GLint blur_u_weights;
	GLint blur_u_uv_rect;

	GLuint quad_vbo;

	GLuint tex_src;
	GLuint fbo_a;
	GLuint fbo_b;
	GLuint tex_a;
	GLuint tex_b;
	GLuint tex_small;
	GLuint fbo_small;

	int small_w;
	int small_h;

	int src_w;
	int src_h;
	int half_w;
	int half_h;

	float weights_table[BLUR_MAX_TAPS + 1][BLUR_MAX_TAPS];

	bool initialized;
} BlurContext;

bool blur_init(BlurContext *ctx, int radius);
void blur_fini(BlurContext *ctx);
bool blur_apply_full(BlurContext *ctx, GLuint src_fbo, GLuint dst_fbo, int w, int h, int radius);
/* Blur + optional liquid-glass edge refraction/highlight into dst.
 * rects are in output pixels; only the first num_rects entries are used.
 * mode: 0=classic copy, 1=liquid. Returns false on any failure. */
bool blur_apply_rects(BlurContext *ctx, GLuint src_fbo, GLuint dst_fbo, int w, int h,
	int radius, const BlurRect *rects, int num_rects, int mode);
bool blur_apply_rects_dstsize(BlurContext *ctx, GLuint src_fbo, GLuint dst_fbo, int w, int h,
	int dst_w, int dst_h, int radius, const BlurRect *rects, int num_rects, int mode);

#endif
