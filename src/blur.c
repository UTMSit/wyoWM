#include "blur.h"
#include <stdlib.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static const char *VERT_SRC =
	"attribute vec2 a_pos;\n"
	"uniform vec4 u_uv_rect;\n"
	"varying vec2 v_uv;\n"
	"void main() {\n"
	"    v_uv = u_uv_rect.xy + (a_pos * 0.5 + 0.5) * u_uv_rect.zw;\n"
	"    gl_Position = vec4(a_pos, 0.0, 1.0);\n"
	"}\n";

/* Liquid vertex shader: same math as VERT_SRC but with explicit
 * matching precision qualifiers (Mesa is strict about vertex/fragment
 * uniform precision matching for the shared u_uv_rect uniform). */
static const char *LIQUID_VERT_SRC =
	"attribute vec2 a_pos;\n"
	"varying mediump vec2 v_uv;\n"
	"void main() {\n"
	"    v_uv = a_pos * 0.5 + 0.5;\n"
	"    gl_Position = vec4(a_pos, 0.0, 1.0);\n"
	"}\n";

static const char *COPY_FRAG_SRC =
	"precision mediump float;\n"
	"varying vec2 v_uv;\n"
	"uniform sampler2D u_tex;\n"
	"uniform float u_alpha;\n"
	"void main() {\n"
	"    vec4 c = texture2D(u_tex, v_uv);\n"
	"    gl_FragColor = vec4(c.rgb * u_alpha, c.a * u_alpha);\n"
	"}\n";

static const char *BLUR_FRAG_SRC =
	"precision mediump float;\n"
	"varying vec2 v_uv;\n"
	"uniform sampler2D u_tex;\n"
	"uniform vec2 u_texel;\n"
	"uniform vec2 u_dir;\n"
	"uniform float u_weights[17];\n"
	"void main() {\n"
	"    vec4 sum = texture2D(u_tex, v_uv) * u_weights[0];\n"
	"    for (int i = 1; i <= 16; i++) {\n"
	"        vec2 off = u_dir * u_texel * float(i);\n"
	"        sum += texture2D(u_tex, v_uv + off) * u_weights[i];\n"
	"        sum += texture2D(u_tex, v_uv - off) * u_weights[i];\n"
	"    }\n"
	"    gl_FragColor = sum;\n"
	"}\n";

/* Liquid glass: classic blur plus refraction/light in a bevel band
 * at the rect edge (the thick glass-slab edge of Apple's Liquid
 * Glass). The SDF distance d is <=0 inside, 0 at the border: the
 * bevel weight is clamp(1 + d/bevel, 0, 1), so it is 0 in the flat
 * centre (backdrop perfectly registered to the screen, as in
 * classic blur) and 1 only at the border. Towards the border the
 * backdrop sample is displaced along the edge normal (features
 * bend/compress at the edge), channels split slightly, and a
 * directional rim light/shadow pair sells glass thickness:
 * bright on the light side (top-left), darker opposite. Offsets
 * are in output PIXELS, converted to each texture's UV space per
 * axis. u_rim gates the effect (0 for classic rects sharing a
 * liquid frame, 1 for liquid rects). */
static const char *LIQUID_FRAG_SRC =
	"precision mediump float;\n"
	"varying mediump vec2 v_uv;\n"
	"uniform sampler2D u_sharp;\n"
	"uniform sampler2D u_blur;\n"
	"uniform mediump vec4 u_uv_rect;\n"
	"uniform mediump vec2 u_rect_px;\n"
	"uniform mediump float u_alpha;\n"
	"uniform mediump float u_rim;\n"
	"uniform mediump float u_radius;\n"
	"float sd_round_box(vec2 p, vec2 b, float r) {\n"
	"    vec2 q = abs(p) - b + vec2(r);\n"
	"    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;\n"
	"}\n"
	"void main() {\n"
	"    mediump vec2 uv = u_uv_rect.xy + v_uv * u_uv_rect.zw;\n"
	"    mediump vec2 half_size = u_rect_px * 0.5;\n"
	"    mediump vec2 p = (v_uv - 0.5) * u_rect_px;\n"
	"    mediump float radius = clamp(u_radius, 0.0, min(half_size.x, half_size.y));\n"
	"    mediump float d = sd_round_box(p, half_size, radius);\n"
	"    /* Bevel band: weight 0 in the flat centre (d <= -bevel),\n"
	"     * 1 at the border (d >= 0). NOTE the sign: 1 + d/bevel.\n"
	"     * (-d/bevel was the old bug: full effect in the centre,\n"
	"     * producing diamond facets and counter-moving blur.) */\n"
	"    mediump float t = clamp(1.0 + d / 28.0, 0.0, 1.0) * u_rim;\n"
	"    mediump float wgt = t * t * (3.0 - 2.0 * t);\n"
	"    /* SDF gradient = outward edge normal. v_uv.y is DOWN-\n"
	"     * positive on screen, and texture V is likewise down-\n"
	"     * positive on screen (verified with a debug-normal\n"
	"     * capture: nrm=(0,-1) at the screen top). The caller\n"
	"     * flips only the base V for registration; gradient and\n"
	"     * displacement share the same axis, so no flip needed\n"
	"     * there - but light direction below must use y-down\n"
	"     * coordinates (screen-top light = -y in shader space). */\n"
	"    mediump float eps = 1.5;\n"
	"    mediump float dl = sd_round_box(p - vec2(eps, 0.0), half_size, radius);\n"
	"    mediump float dr = sd_round_box(p + vec2(eps, 0.0), half_size, radius);\n"
	"    mediump float dd = sd_round_box(p - vec2(0.0, eps), half_size, radius);\n"
	"    mediump float du = sd_round_box(p + vec2(0.0, eps), half_size, radius);\n"
	"    mediump vec2 nrm = normalize(vec2(dr - dl, du - dd) + vec2(1e-4));\n"
	"    /* Pixel offsets -> UV (per axis: rect UV span / rect px). */\n"
	"    vec2 px_uv = vec2(u_uv_rect.z / max(u_rect_px.x, 1.0),\n"
	"                      u_uv_rect.w / max(u_rect_px.y, 1.0));\n"
	"    /* Refraction: sample displaced along the normal by up to\n"
	"     * 14px at the border. Negative (inward sample) makes\n"
	"     * backdrop features appear shifted outward at the edge -\n"
	"     * the glass bevel. Sign verified in sandbox. */\n"
	"    mediump float refr_px = -14.0 * wgt;\n"
	"    vec2 buv = uv + nrm * refr_px * px_uv;\n"
	"    /* Chromatic dispersion: ~2px channel split at the border. */\n"
	"    vec2 doff = nrm * (2.0 * wgt) * px_uv;\n"
	"    vec3 blurred = vec3(\n"
	"        texture2D(u_blur, buv + doff).r,\n"
	"        texture2D(u_blur, buv).g,\n"
	"        texture2D(u_blur, buv - doff).b);\n"
	"    vec3 sharp = texture2D(u_sharp, uv).rgb;\n"
	"    /* Rim light/shadow pair (light from screen top-left; in\n"
	"     * shader space Y is down-positive, so the light vector\n"
	"     * is (-x, -y)): bright on the light side, darker\n"
	"     * opposite - glass thickness. */\n"
	"    mediump vec2 ldir = normalize(vec2(-0.55, -0.835));\n"
	"    mediump float hi = pow(clamp(dot(nrm, ldir), 0.0, 1.0), 2.0);\n"
	"    mediump float lo = pow(clamp(dot(nrm, -ldir), 0.0, 1.0), 2.0);\n"
	"    vec3 col = blurred + vec3(wgt * (0.16 * hi - 0.10 * lo));\n"
	"    col = mix(sharp, col, u_alpha);\n"
	"    gl_FragColor = vec4(col, 1.0);\n"
	"}\n";

static GLuint compile_shader(GLenum type, const char *src) {
	GLuint shader = glCreateShader(type);
	glShaderSource(shader, 1, &src, NULL);
	glCompileShader(shader);

	GLint ok = 0;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[1024];
		glGetShaderInfoLog(shader, sizeof(log), NULL, log);
		fprintf(stderr, "wyoWM blur: shader error: %s\n", log);
		glDeleteShader(shader);
		return 0;
	}

	return shader;
}

static GLuint link_program(GLuint vert, GLuint frag) {
	GLuint prog = glCreateProgram();
	glAttachShader(prog, vert);
	glAttachShader(prog, frag);
	glBindAttribLocation(prog, 0, "a_pos");
	glLinkProgram(prog);

	GLint ok = 0;
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[1024];
		glGetProgramInfoLog(prog, sizeof(log), NULL, log);
		fprintf(stderr, "wyoWM blur: link error: %s\n", log);
		glDeleteProgram(prog);
		return 0;
	}

	glDetachShader(prog, vert);
	glDetachShader(prog, frag);
	return prog;
}

static void compute_weights(float *weights, int radius) {
	if (radius < 1) {
		radius = 1;
	}
	if (radius > BLUR_MAX_TAPS) {
		radius = BLUR_MAX_TAPS;
	}

	float sigma = (float)radius / 2.0f;
	if (sigma < 0.5f) {
		sigma = 0.5f;
	}

	float sum = 0.0f;
	for (int i = 0; i < BLUR_MAX_TAPS; i++) {
		if (i <= radius) {
			float x = (float)i;
			weights[i] = expf(-(x * x) / (2.0f * sigma * sigma));
		} else {
			weights[i] = 0.0f;
		}
		sum += (i == 0) ? weights[i] : 2.0f * weights[i];
	}

	if (sum > 0.0f) {
		for (int i = 0; i < BLUR_MAX_TAPS; i++) {
			weights[i] /= sum;
		}
	}
}

static void compute_weights_table(BlurContext *ctx) {
	memset(ctx->weights_table, 0, sizeof(ctx->weights_table));
	ctx->weights_table[0][0] = 1.0f;

	for (int r = 1; r <= BLUR_MAX_TAPS; r++) {
		compute_weights(ctx->weights_table[r], r);
	}
}

static void create_texture(GLuint *tex, int w, int h) {
	glGenTextures(1, tex);
	glBindTexture(GL_TEXTURE_2D, *tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glBindTexture(GL_TEXTURE_2D, 0);
}

static void attach_fbo(GLuint *fbo, GLuint tex) {
	glGenFramebuffers(1, fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, *fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

static void ensure_sizes(BlurContext *ctx, int w, int h, int hw, int hh) {
	if (ctx->src_w != w || ctx->src_h != h) {
		if (ctx->tex_src) {
			glDeleteTextures(1, &ctx->tex_src);
		}
		ctx->tex_src = 0;
		ctx->src_w = w;
		ctx->src_h = h;
		create_texture(&ctx->tex_src, w, h);
	}

	if (ctx->half_w != hw || ctx->half_h != hh) {
		if (ctx->tex_a) {
			glDeleteTextures(1, &ctx->tex_a);
		}
		if (ctx->tex_b) {
			glDeleteTextures(1, &ctx->tex_b);
		}
		if (ctx->fbo_a) {
			glDeleteFramebuffers(1, &ctx->fbo_a);
		}
		if (ctx->fbo_b) {
			glDeleteFramebuffers(1, &ctx->fbo_b);
		}

		ctx->tex_a = 0;
		ctx->tex_b = 0;
		ctx->fbo_a = 0;
		ctx->fbo_b = 0;
		ctx->half_w = hw;
		ctx->half_h = hh;

		create_texture(&ctx->tex_a, hw, hh);
		create_texture(&ctx->tex_b, hw, hh);
		attach_fbo(&ctx->fbo_a, ctx->tex_a);
		attach_fbo(&ctx->fbo_b, ctx->tex_b);
	}
}

static void draw_quad(void) {
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glDisableVertexAttribArray(0);
}

bool blur_init(BlurContext *ctx, int radius) {
	(void)radius;

	if (!ctx) {
		return false;
	}

	memset(ctx, 0, sizeof(*ctx));
	compute_weights_table(ctx);

	GLuint vert = compile_shader(GL_VERTEX_SHADER, VERT_SRC);
	GLuint copy_frag = compile_shader(GL_FRAGMENT_SHADER, COPY_FRAG_SRC);
	GLuint blur_frag = compile_shader(GL_FRAGMENT_SHADER, BLUR_FRAG_SRC);
	GLuint liquid_frag = compile_shader(GL_FRAGMENT_SHADER, LIQUID_FRAG_SRC);
	GLuint liquid_vert = compile_shader(GL_VERTEX_SHADER, LIQUID_VERT_SRC);

	if (!vert || !copy_frag || !blur_frag || !liquid_frag || !liquid_vert) {
		if (vert) {
			glDeleteShader(vert);
		}
		if (copy_frag) {
			glDeleteShader(copy_frag);
		}
		if (blur_frag) {
			glDeleteShader(blur_frag);
		}
		if (liquid_frag) {
			glDeleteShader(liquid_frag);
		}
		if (liquid_vert) {
			glDeleteShader(liquid_vert);
		}
		return false;
	}

	ctx->copy_prog = link_program(vert, copy_frag);
	ctx->blur_prog = link_program(vert, blur_frag);
	ctx->liquid_prog = link_program(liquid_vert, liquid_frag);

	glDeleteShader(vert);
	glDeleteShader(copy_frag);
	glDeleteShader(blur_frag);
	glDeleteShader(liquid_frag);
	glDeleteShader(liquid_vert);

	if (!ctx->copy_prog || !ctx->blur_prog || !ctx->liquid_prog) {
		blur_fini(ctx);
		return false;
	}

	ctx->copy_u_tex = glGetUniformLocation(ctx->copy_prog, "u_tex");
	ctx->copy_u_uv_rect = glGetUniformLocation(ctx->copy_prog, "u_uv_rect");
	ctx->copy_u_alpha = glGetUniformLocation(ctx->copy_prog, "u_alpha");

	ctx->blur_u_tex = glGetUniformLocation(ctx->blur_prog, "u_tex");
	ctx->blur_u_texel = glGetUniformLocation(ctx->blur_prog, "u_texel");
	ctx->blur_u_dir = glGetUniformLocation(ctx->blur_prog, "u_dir");
	ctx->blur_u_uv_rect = glGetUniformLocation(ctx->blur_prog, "u_uv_rect");
	ctx->liquid_u_sharp = glGetUniformLocation(ctx->liquid_prog, "u_sharp");
	ctx->liquid_u_blur = glGetUniformLocation(ctx->liquid_prog, "u_blur");
	ctx->liquid_u_uv_rect = glGetUniformLocation(ctx->liquid_prog, "u_uv_rect");
	ctx->liquid_u_rect_px = glGetUniformLocation(ctx->liquid_prog, "u_rect_px");
	ctx->liquid_u_alpha = glGetUniformLocation(ctx->liquid_prog, "u_alpha");
	ctx->liquid_u_rim = glGetUniformLocation(ctx->liquid_prog, "u_rim");
	ctx->liquid_u_radius = glGetUniformLocation(ctx->liquid_prog, "u_radius");

	ctx->blur_u_weights = glGetUniformLocation(ctx->blur_prog, "u_weights[0]");

	if (ctx->blur_u_weights < 0) {
		ctx->blur_u_weights = glGetUniformLocation(ctx->blur_prog, "u_weights");
	}

	if (ctx->blur_u_weights < 0 || ctx->copy_u_alpha < 0) {
		fprintf(stderr, "wyoWM blur: uniform not found\n");
		blur_fini(ctx);
		return false;
	}

	static const float quad[] = {
		-1.0f, -1.0f,
		 1.0f, -1.0f,
		-1.0f,  1.0f,
		 1.0f,  1.0f
	};

	glGenBuffers(1, &ctx->quad_vbo);
	glBindBuffer(GL_ARRAY_BUFFER, ctx->quad_vbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
	glBindBuffer(GL_ARRAY_BUFFER, 0);

	ctx->initialized = true;
	fprintf(stderr, "wyoWM: blur initialized\n");
	return true;
}

void blur_fini(BlurContext *ctx) {
	if (!ctx) {
		return;
	}

	if (ctx->copy_prog) {
		glDeleteProgram(ctx->copy_prog);
	}
	if (ctx->blur_prog) {
		glDeleteProgram(ctx->blur_prog);
	}
	if (ctx->liquid_prog) {
		glDeleteProgram(ctx->liquid_prog);
	}
	if (ctx->quad_vbo) {
		glDeleteBuffers(1, &ctx->quad_vbo);
	}
	if (ctx->tex_src) {
		glDeleteTextures(1, &ctx->tex_src);
	}
	if (ctx->tex_a) {
		glDeleteTextures(1, &ctx->tex_a);
	}
	if (ctx->tex_b) {
		glDeleteTextures(1, &ctx->tex_b);
	}
	if (ctx->fbo_a) {
		glDeleteFramebuffers(1, &ctx->fbo_a);
	}
	if (ctx->fbo_b) {
		glDeleteFramebuffers(1, &ctx->fbo_b);
	}
	if (ctx->tex_small) {
		glDeleteTextures(1, &ctx->tex_small);
	}
	if (ctx->fbo_small) {
		glDeleteFramebuffers(1, &ctx->fbo_small);
	}

	memset(ctx, 0, sizeof(*ctx));
}

bool blur_apply_full(BlurContext *ctx, GLuint src_fbo, GLuint dst_fbo, int w, int h, int radius) {
	if (!ctx || !ctx->initialized) {
		return false;
	}
	if (!src_fbo || !dst_fbo) {
		return false;
	}
	if (w <= 0 || h <= 0) {
		return false;
	}

	if (radius < 1) {
		radius = 1;
	}
	if (radius > BLUR_MAX_TAPS) {
		radius = BLUR_MAX_TAPS;
	}

	int hw = (w + 1) / 2;
	int hh = (h + 1) / 2;
	if (hw < 1) {
		hw = 1;
	}
	if (hh < 1) {
		hh = 1;
	}

	ensure_sizes(ctx, w, h, hw, hh);

	GLint old_fbo = 0;
	GLint old_viewport[4] = {0};
	GLboolean old_blend = GL_FALSE;
	GLboolean old_scissor = GL_FALSE;

	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old_fbo);
	glGetIntegerv(GL_VIEWPORT, old_viewport);
	old_blend = glIsEnabled(GL_BLEND);
	old_scissor = glIsEnabled(GL_SCISSOR_TEST);

	glDisable(GL_BLEND);
	glDisable(GL_SCISSOR_TEST);
	glBindBuffer(GL_ARRAY_BUFFER, ctx->quad_vbo);
	glActiveTexture(GL_TEXTURE0);

	glBindFramebuffer(GL_FRAMEBUFFER, src_fbo);
	glBindTexture(GL_TEXTURE_2D, ctx->tex_src);
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);

	glUseProgram(ctx->copy_prog);
	glUniform1i(ctx->copy_u_tex, 0);
	glUniform1f(ctx->copy_u_alpha, 1.0f);
	glUniform4f(ctx->copy_u_uv_rect, 0.0f, 0.0f, 1.0f, 1.0f);

	glBindFramebuffer(GL_FRAMEBUFFER, ctx->fbo_a);
	glViewport(0, 0, hw, hh);
	glBindTexture(GL_TEXTURE_2D, ctx->tex_src);
	draw_quad();

	int half_radius = radius / 2;
	if (half_radius < 1) {
		half_radius = 1;
	}
	if (half_radius > BLUR_MAX_TAPS) {
		half_radius = BLUR_MAX_TAPS;
	}

	const float *weights = ctx->weights_table[half_radius];

	glUseProgram(ctx->blur_prog);
	glUniform1i(ctx->blur_u_tex, 0);
	glUniform1fv(ctx->blur_u_weights, BLUR_MAX_TAPS, weights);
	glUniform4f(ctx->blur_u_uv_rect, 0.0f, 0.0f, 1.0f, 1.0f);
	glUniform2f(ctx->blur_u_texel, 1.0f / (float)hw, 1.0f / (float)hh);

	glBindFramebuffer(GL_FRAMEBUFFER, ctx->fbo_b);
	glViewport(0, 0, hw, hh);
	glBindTexture(GL_TEXTURE_2D, ctx->tex_a);
	glUniform2f(ctx->blur_u_dir, 1.0f, 0.0f);
	draw_quad();

	glBindFramebuffer(GL_FRAMEBUFFER, ctx->fbo_a);
	glViewport(0, 0, hw, hh);
	glBindTexture(GL_TEXTURE_2D, ctx->tex_b);
	glUniform2f(ctx->blur_u_dir, 0.0f, 1.0f);
	draw_quad();

	glUseProgram(ctx->copy_prog);
	glUniform1i(ctx->copy_u_tex, 0);
	glUniform1f(ctx->copy_u_alpha, 1.0f);
	glUniform4f(ctx->copy_u_uv_rect, 0.0f, 0.0f, 1.0f, 1.0f);

	glBindFramebuffer(GL_FRAMEBUFFER, dst_fbo);
	glViewport(0, 0, w, h);
	glBindTexture(GL_TEXTURE_2D, ctx->tex_a);
	draw_quad();

	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindTexture(GL_TEXTURE_2D, 0);

	if (old_blend) {
		glEnable(GL_BLEND);
	}
	if (old_scissor) {
		glEnable(GL_SCISSOR_TEST);
	}

	glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)old_fbo);
	glViewport(old_viewport[0], old_viewport[1], old_viewport[2], old_viewport[3]);

	return true;
}

/* Ensure the quarter-res blurred backdrop texture/FBO exists. */
static void ensure_small(BlurContext *ctx, int w, int h) {
	int sw = (w + 3) / 4, sh = (h + 3) / 4;
	if (sw < 1) sw = 1;
	if (sh < 1) sh = 1;
	if (ctx->small_w == sw && ctx->small_h == sh) {
		return;
	}
	if (ctx->tex_small) {
		glDeleteTextures(1, &ctx->tex_small);
	}
	if (ctx->fbo_small) {
		glDeleteFramebuffers(1, &ctx->fbo_small);
	}
	ctx->tex_small = 0;
	ctx->fbo_small = 0;
	ctx->small_w = sw;
	ctx->small_h = sh;
	create_texture(&ctx->tex_small, sw, sh);
	attach_fbo(&ctx->fbo_small, ctx->tex_small);
}

bool blur_apply_rects(BlurContext *ctx, GLuint src_fbo, GLuint dst_fbo, int w, int h,
		int radius, const BlurRect *rects, int num_rects, int mode) {
	return blur_apply_rects_dstsize(ctx, src_fbo, dst_fbo, w, h, w, h,
		radius, rects, num_rects, mode);
}

bool blur_apply_rects_dstsize(BlurContext *ctx, GLuint src_fbo, GLuint dst_fbo, int w, int h,
		int dst_w, int dst_h, int radius, const BlurRect *rects, int num_rects, int mode) {
	if (!ctx || !ctx->initialized || !src_fbo || !dst_fbo || w <= 0 || h <= 0) {
		return false;
	}
	if (radius < 1) radius = 1;
	if (radius > BLUR_MAX_TAPS) radius = BLUR_MAX_TAPS;

	int hw = (w + 1) / 2, hh = (h + 1) / 2;
	if (hw < 1) hw = 1;
	if (hh < 1) hh = 1;
	ensure_sizes(ctx, w, h, hw, hh);
	ensure_small(ctx, w, h);

	GLint old_fbo = 0;
	GLint old_viewport[4] = {0};
	GLboolean old_blend = GL_FALSE, old_scissor = GL_FALSE;
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old_fbo);
	glGetIntegerv(GL_VIEWPORT, old_viewport);
	old_blend = glIsEnabled(GL_BLEND);
	old_scissor = glIsEnabled(GL_SCISSOR_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_SCISSOR_TEST);
	glBindBuffer(GL_ARRAY_BUFFER, ctx->quad_vbo);
	glActiveTexture(GL_TEXTURE0);

	/* Copy sharp backdrop into tex_src. */
	glBindFramebuffer(GL_FRAMEBUFFER, src_fbo);
	glBindTexture(GL_TEXTURE_2D, ctx->tex_src);
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);

	/* Downsample to half res (copy shader samples tex_src). */
	glUseProgram(ctx->copy_prog);
	glUniform1i(ctx->copy_u_tex, 0);
	glUniform1f(ctx->copy_u_alpha, 1.0f);
	glUniform4f(ctx->copy_u_uv_rect, 0.0f, 0.0f, 1.0f, 1.0f);
	glBindFramebuffer(GL_FRAMEBUFFER, ctx->fbo_a);
	glViewport(0, 0, hw, hh);
	glBindTexture(GL_TEXTURE_2D, ctx->tex_src);
	draw_quad();

	int half_radius = radius / 2;
	if (half_radius < 1) half_radius = 1;
	const float *weights = ctx->weights_table[half_radius];
	glUseProgram(ctx->blur_prog);
	glUniform1i(ctx->blur_u_tex, 0);
	glUniform1fv(ctx->blur_u_weights, BLUR_MAX_TAPS, weights);
	glUniform2f(ctx->blur_u_texel, 1.0f / (float)hw, 1.0f / (float)hh);
	glUniform4f(ctx->blur_u_uv_rect, 0.0f, 0.0f, 1.0f, 1.0f);

	glBindFramebuffer(GL_FRAMEBUFFER, ctx->fbo_b);
	glViewport(0, 0, hw, hh);
	glBindTexture(GL_TEXTURE_2D, ctx->tex_a);
	glUniform2f(ctx->blur_u_dir, 1.0f, 0.0f);
	draw_quad();

	glBindFramebuffer(GL_FRAMEBUFFER, ctx->fbo_a);
	glViewport(0, 0, hw, hh);
	glBindTexture(GL_TEXTURE_2D, ctx->tex_b);
	glUniform2f(ctx->blur_u_dir, 0.0f, 1.0f);
	draw_quad();

	/* Quarter-res blurred copy: the overlay is low-frequency, so
	 * storing it at w/4 x h/4 (16x fewer pixels than full-res)
	 * barely changes look while cutting VRAM/scratch cost. */
	glUseProgram(ctx->copy_prog);
	glUniform1i(ctx->copy_u_tex, 0);
	glUniform1f(ctx->copy_u_alpha, 1.0f);
	glUniform4f(ctx->copy_u_uv_rect, 0.0f, 0.0f, 1.0f, 1.0f);
	glBindFramebuffer(GL_FRAMEBUFFER, ctx->fbo_small);
	glViewport(0, 0, ctx->small_w, ctx->small_h);
	glBindTexture(GL_TEXTURE_2D, ctx->tex_a);
	draw_quad();

	/* Composite into dst: sharp everywhere, blurred inside rects. */
	glUseProgram(ctx->copy_prog);
	glUniform1i(ctx->copy_u_tex, 0);
	glUniform1f(ctx->copy_u_alpha, 1.0f);
	glUniform4f(ctx->copy_u_uv_rect, 0.0f, 0.0f, 1.0f, 1.0f);
	glBindFramebuffer(GL_FRAMEBUFFER, dst_fbo);
	glViewport(0, 0, dst_w, dst_h);
	if (mode == 0) {
		/* Classic: dst gets the quarter-res blurred image upsampled
		 * (linear filter smooths it). Caller then blends rects from
		 * this buffer with alpha=strength over the sharp base. */
		glBindTexture(GL_TEXTURE_2D, ctx->tex_small);
	} else {
		glBindTexture(GL_TEXTURE_2D, ctx->tex_src);
	}
	draw_quad();

	if (mode == 1 && ctx->liquid_prog) {
		glUseProgram(ctx->liquid_prog);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, ctx->tex_src);
		glUniform1i(ctx->liquid_u_sharp, 0);
		glActiveTexture(GL_TEXTURE1);
		glBindTexture(GL_TEXTURE_2D, ctx->tex_small);
		glUniform1i(ctx->liquid_u_blur, 1);
		glActiveTexture(GL_TEXTURE0);
		int any_liquid = 0;
		for (int i = 0; i < num_rects; i++) {
			if (rects[i].mode == 1 && rects[i].w > 0 && rects[i].h > 0) { any_liquid = 1; break; }
		}
		if (any_liquid) {
			for (int i = 0; i < num_rects; i++) {
				const BlurRect *r = &rects[i];
				if (r->w <= 0 || r->h <= 0) continue;
				/* Only liquid rects get refraction/rim here; classic
				 * rects in this frame get a plain strength mix so the
				 * FBO is correct for every rect the caller draws. */
				bool liquid = (r->mode == 1);
				float alpha = r->strength;
				if (alpha <= 0.0f) continue;
				if (alpha > 1.0f) alpha = 1.0f;
				glUniform1f(ctx->liquid_u_alpha, alpha);
				glUniform1f(ctx->liquid_u_rim, liquid ? 1.0f : 0.0f);
				/* Rect-local UVs: vertex shader maps quad to
				 * [0,1]^2; shader offsets into output uv. Texture V
				 * is bottom-up (GL FBO origin), while r->y is
				 * top-down output coords, so the base V must be
				 * flipped: 1-(y+h)/H. (Was r->y/H before, which
				 * mirrored liquid blur vertically.) */
				glUniform4f(ctx->liquid_u_uv_rect,
					(float)r->x / (float)w,
					1.0f - (float)(r->y + r->h) / (float)h,
					(float)r->w / (float)w, (float)r->h / (float)h);
				glUniform2f(ctx->liquid_u_rect_px, (float)r->w, (float)r->h);
				if (ctx->liquid_u_radius >= 0) {
					glUniform1f(ctx->liquid_u_radius, r->corner_radius);
				}
				/* Viewport+scissor in GL coords (origin bottom-left):
				 * output y is top-down, so flip. */
				int gy = h - (r->y + r->h);
				glViewport(r->x, gy, r->w, r->h);
				glEnable(GL_SCISSOR_TEST);
				glScissor(r->x, gy, r->w, r->h);
				draw_quad();
			}
			glDisable(GL_SCISSOR_TEST);
			glViewport(0, 0, w, h);
		}
		(void)mode;
	}
	/* Classic rects (mode 0) still composited by the caller from
	 * the quarter-res texture via the existing render pass; the
	 * liquid pass above only handles mode==1 rects. When mode==0
	 * this function is used purely to produce the blurred buffer. */

	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindTexture(GL_TEXTURE_2D, 0);
	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, 0);
	glActiveTexture(GL_TEXTURE0);
	if (old_blend) glEnable(GL_BLEND);
	if (old_scissor) glEnable(GL_SCISSOR_TEST);
	glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)old_fbo);
	glViewport(old_viewport[0], old_viewport[1], old_viewport[2], old_viewport[3]);
	return true;
}
