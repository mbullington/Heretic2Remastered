#include "ref_soft_local.h"
#include "Vector.h"
#include "Matrix.h"
#include "turbsin.h"

#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

refdef_t sw_refdef;
sw_model_t *sw_world_model;

static vec3_t view_forward;
static vec3_t view_right;
static vec3_t view_up;
static float projection_x;
static float projection_y;
// View-space frustum side planes as x/z and y/z ratio bounds for the actual
// screen rectangle, with per-plane normalization factors for sphere tests:
// inside iff kx0*z <= x <= kx1*z and ky0*z <= y <= ky1*z (z > 0).
static float frustum_kx0, frustum_kx1, frustum_ky0, frustum_ky1;
static float frustum_nx0, frustum_nx1, frustum_ny0, frustum_ny1;
// Per-frame lightstyle fixed-point cache: style rgb -> *128 ints computed on
// first use of each style per frame instead of per face referencing it.
#define SW_STYLE_COUNT 256
static int sw_style_fixed[SW_STYLE_COUNT][3];
static unsigned sw_style_stamp[SW_STYLE_COUNT];
static unsigned sw_style_ver[SW_STYLE_COUNT];
static unsigned sw_style_ver_seq = 1;
static unsigned sw_style_frame;
static qboolean sw_spans_enabled_frame = true;

#define SW_SHADEDOT_QUANT 16
extern float r_avertexnormal_dots[SW_SHADEDOT_QUANT][256];

typedef struct screen_vertex_s {
	float x;
	float y;
	float inverse_z;
	float s_over_z;
	float t_over_z;
	float light_s_over_z;
	float light_t_over_z;
} screen_vertex_t;

static int little_ushort(const ushort value)
{
	return (int)(ushort)LittleShort((short)value);
}

static int read_little_int(const byte *source)
{
	int value;
	memcpy(&value, source, sizeof(value));
	return LittleLong(value);
}

static float dot3(const vec3_t a, const vec3_t b)
{
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

// Fast x87 float->int helpers: avoid per-cast fnstcw/fldcw truncation stalls
// and external libm ceilf/floorf calls on hot scanlines.
static inline int sw_lrint(const float x)
{
	return (int)__builtin_lrintf(x);
}

static inline int sw_ceil_int(const float x)
{
	const int i = sw_lrint(x);
	return i + ((float)i < x ? 1 : 0);
}

static inline int sw_floor_int(const float x)
{
	const int i = sw_lrint(x);
	return i - ((float)i > x ? 1 : 0);
}

static inline float sw_clampf(const float v, const float lo, const float hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

static inline uint32_t sw_depth_key(const float w)
{
	if (w <= 0.0f)
		return 0u;
	if (w >= 1.0f)
		return 2147480000u;
	return (uint32_t)sw_lrint(w * SW_DEPTH_SCALE);
}

static qboolean sw_sprite_no_depth_test;
// Bench attribution for shared triangle code: 0=other, 1=flex model, 2=sprite.
static int sw_bench_tri_category;
static qboolean normalize_checked(vec3_t vector);
static void sw_tile_update(void);
static void draw_flex_triangle(const vec3_t points[3], const float uv[3][2], const float colors[3][4],
	const sw_image_t *image, const qboolean depth_write, const qboolean additive);
byte sw_flex5lut[513][32];
static byte sw_flex6lut[513][64];
uint16_t sw_flex5r_hi[513][32];
uint16_t sw_flex6g_mid[513][64];
uint32_t sw_rgb565_unpack[65536];
static qboolean sw_flexlut_ready;
static void sw_flex_lut_init(void);

static void setup_view(const refdef_t *fd)
{
	if (++sw_style_frame == 0)
	{
		memset(sw_style_stamp, 0, sizeof(sw_style_stamp));
		sw_style_frame = 1;
	}
	{
		static cvar_t *sw_spans_cvar;
		if (sw_spans_cvar == NULL)
			sw_spans_cvar = sw_ri.Cvar_Get("r_swspans", "1", 0);
		sw_spans_enabled_frame = (sw_spans_cvar != NULL && sw_spans_cvar->value != 0.0f && !sw_dbg_nospan);
	}
	AngleVectors(fd->viewangles, view_forward, view_right, view_up);
	static int cached_width = -1, cached_height = -1;
	static float cached_fov_x, cached_fov_y;
	if (fd->width != cached_width || fd->height != cached_height ||
		fd->fov_x != cached_fov_x || fd->fov_y != cached_fov_y)
	{
		projection_x = fd->width * 0.5f / tanf(fd->fov_x * (float)M_PI / 360.0f);
		projection_y = fd->height * 0.5f / tanf(fd->fov_y * (float)M_PI / 360.0f);
		cached_width = fd->width;
		cached_height = fd->height;
		cached_fov_x = fd->fov_x;
		cached_fov_y = fd->fov_y;
	}
	// project(): sx = fd->x + width/2 + x*projection_x/z over [0, sw_width],
	// sy = fd->y + height/2 - y*projection_y/z over [0, sw_height].
	const float center_x = fd->x + fd->width * 0.5f;
	const float center_y = fd->y + fd->height * 0.5f;
	frustum_kx0 = -center_x / projection_x;
	frustum_kx1 = ((float)sw_width - center_x) / projection_x;
	frustum_ky0 = (center_y - (float)sw_height) / projection_y;
	frustum_ky1 = center_y / projection_y;
	frustum_nx0 = sqrtf(1.0f + frustum_kx0 * frustum_kx0);
	frustum_nx1 = sqrtf(1.0f + frustum_kx1 * frustum_kx1);
	frustum_ny0 = sqrtf(1.0f + frustum_ky0 * frustum_ky0);
	frustum_ny1 = sqrtf(1.0f + frustum_ky1 * frustum_ky1);
}

static sw_vertex_t world_to_view(const vec3_t point, const float s, const float t)
{
	vec3_t delta = {
		point[0] - sw_refdef.vieworg[0],
		point[1] - sw_refdef.vieworg[1],
		point[2] - sw_refdef.vieworg[2]
	};
	sw_vertex_t output;
	output.x = dot3(delta, view_right);
	output.y = dot3(delta, view_up);
	output.z = dot3(delta, view_forward);
	output.s = s;
	output.t = t;
	output.light_s = s;
	output.light_t = t;
	return output;
}

// True iff the world-space sphere lies fully outside the view frustum
// (near plane or any side plane). Conservative in the keep direction.
static qboolean sphere_outside_frustum(const vec3_t center, float radius)
{
	const float dx = center[0] - sw_refdef.vieworg[0];
	const float dy = center[1] - sw_refdef.vieworg[1];
	const float dz = center[2] - sw_refdef.vieworg[2];
	// Epsilon keeps the test conservative under float rounding of the
	// center/delta chain: a grazing sphere is kept, never culled.
	radius += 0.05f;
	const float vz = dx * view_forward[0] + dy * view_forward[1] + dz * view_forward[2];
	if (vz + radius < SW_NEAR_CLIP)
		return true;
	const float vx = dx * view_right[0] + dy * view_right[1] + dz * view_right[2];
	if (vx - frustum_kx1 * vz > radius * frustum_nx1 ||
		frustum_kx0 * vz - vx > radius * frustum_nx0)
		return true;
	const float vy = dx * view_up[0] + dy * view_up[1] + dz * view_up[2];
	return vy - frustum_ky1 * vz > radius * frustum_ny1 ||
		frustum_ky0 * vz - vy > radius * frustum_ny0;
}

static int clip_near(const sw_vertex_t *input, const int input_count, sw_vertex_t *output)
{
	// Common cases first: wholly inside copies through, wholly behind the
	// near plane emits nothing. Only straddling polygons pay the general loop.
	int inside_count = 0;
	for (int i = 0; i < input_count; ++i)
		inside_count += input[i].z >= SW_NEAR_CLIP;
	if (inside_count == input_count)
	{
		memcpy(output, input, sizeof(*input) * (size_t)input_count);
		return input_count;
	}
	if (inside_count == 0)
		return 0;
	int output_count = 0;
	sw_vertex_t previous = input[input_count - 1];
	for (int i = 0; i < input_count; ++i)
	{
		const sw_vertex_t current = input[i];
		const qboolean current_inside = current.z >= SW_NEAR_CLIP;
		const qboolean previous_inside = previous.z >= SW_NEAR_CLIP;
		if (current_inside != previous_inside)
		{
			const float fraction = (SW_NEAR_CLIP - previous.z) / (current.z - previous.z);
			sw_vertex_t intersection;
			intersection.x = previous.x + (current.x - previous.x) * fraction;
			intersection.y = previous.y + (current.y - previous.y) * fraction;
			intersection.z = SW_NEAR_CLIP;
			intersection.s = previous.s + (current.s - previous.s) * fraction;
			intersection.t = previous.t + (current.t - previous.t) * fraction;
			intersection.light_s = previous.light_s + (current.light_s - previous.light_s) * fraction;
			intersection.light_t = previous.light_t + (current.light_t - previous.light_t) * fraction;
			output[output_count++] = intersection;
		}
		if (current_inside)
			output[output_count++] = current;
		previous = current;
	}
	return output_count;
}

static screen_vertex_t project(const sw_vertex_t vertex)
{
	const float inverse_z = 1.0f / vertex.z;
	screen_vertex_t output;
	output.x = sw_refdef.x + sw_refdef.width * 0.5f + vertex.x * projection_x * inverse_z;
	output.y = sw_refdef.y + sw_refdef.height * 0.5f - vertex.y * projection_y * inverse_z;
	output.inverse_z = inverse_z;
	output.s_over_z = vertex.s * inverse_z;
	output.t_over_z = vertex.t * inverse_z;
	output.light_s_over_z = vertex.light_s * inverse_z;
	output.light_t_over_z = vertex.light_t * inverse_z;
	return output;
}

static float edge(const screen_vertex_t a, const screen_vertex_t b, const float x, const float y)
{
	return (x - a.x) * (b.y - a.y) - (y - a.y) * (b.x - a.x);
}

static uint16_t modulate(const uint16_t color, const float red, const float green, const float blue,
	const float alpha, byte *out_alpha)
{
	// 565 colorkey: source 0x0000 is fully transparent; anything else has
	// alpha 255, so the out alpha collapses to (255 * alpha) or zero.
	if (color == 0)
	{
		*out_alpha = 0;
		return 0;
	}
	*out_alpha = (byte)ClampI((int)(255.0f * alpha), 0, 255);
	return SW_RGB565(
		ClampI((int)(((color >> 8) & 0xF8u) * red), 0, 255),
		ClampI((int)(((color >> 3) & 0xFCu) * green), 0, 255),
		ClampI((int)(((color << 3) & 0xF8u) * blue), 0, 255));
}

static void lightmap_color(const sw_bsp_t *bsp, const dface_t *face, const float s, const float t,
	const float texture_min_s, const float texture_min_t, const int light_width, const int light_height,
	float *red, float *green, float *blue)
{
	*red = *green = *blue = 1.0f;
	if (face == NULL)
		return;
	const int light_offset = LittleLong(face->lightofs);
	if (light_offset < 0 || bsp->lighting_length == 0)
		return;
	const int light_x = ClampI((int)((s - texture_min_s) / 16.0f), 0, light_width - 1);
	const int light_y = ClampI((int)((t - texture_min_t) / 16.0f), 0, light_height - 1);
	const size_t layer_size = (size_t)light_width * (size_t)light_height * 3;
	float sum[3] = { 0.0f, 0.0f, 0.0f };
	qboolean sampled = false;
	for (int style = 0; style < MAXLIGHTMAPS && face->styles[style] != 255; ++style)
	{
		const size_t offset = (size_t)light_offset + (size_t)style * layer_size +
			((size_t)light_y * (size_t)light_width + (size_t)light_x) * 3;
		if (offset + 3 > (size_t)bsp->lighting_length)
			break;
		const int style_index = face->styles[style];
		const lightstyle_t *lightstyle = sw_refdef.lightstyles != NULL ? &sw_refdef.lightstyles[style_index] : NULL;
		sum[0] += bsp->lighting[offset] / 255.0f * (lightstyle != NULL ? lightstyle->rgb[0] : 1.0f);
		sum[1] += bsp->lighting[offset + 1] / 255.0f * (lightstyle != NULL ? lightstyle->rgb[1] : 1.0f);
		sum[2] += bsp->lighting[offset + 2] / 255.0f * (lightstyle != NULL ? lightstyle->rgb[2] : 1.0f);
		sampled = true;
	}
	if (sampled)
	{
		*red = min(2.0f, sum[0]);
		*green = min(2.0f, sum[1]);
		*blue = min(2.0f, sum[2]);
	}
}

static qboolean screen_vertex_valid(const screen_vertex_t vertex)
{
	return isfinite(vertex.x) && isfinite(vertex.y) && isfinite(vertex.inverse_z) &&
		fabsf(vertex.x) <= 10000000.0f && fabsf(vertex.y) <= 10000000.0f;
}

// ---------------------------------------------------------------------------
// Span engine: convex-polygon scan conversion with 16-pixel subdivided affine
// texture stepping (Quake2-style), integer fixed-point inner loops, and the
// inverse-z depth convention. Replaces per-pixel barycentric division.

#define SW_SPAN_STEP 32
// World faces: 32px subdivision quantum halves the FDIV+FIST-heavy block
// prologue count (~11.4K/frame); perspective linearization drift stays inside
// the documented 2-LSB budget (gate-verified).
#define SW_WORLD_SPAN_STEP 128
#define SW_LIGHT_CACHE_MAX 64
// Dense build scratch (lw x lh) and the band-packed working buffer (lw+2 x lh+2).
static uint32_t sw_face_light_dense[SW_LIGHT_CACHE_MAX * SW_LIGHT_CACHE_MAX];
static uint32_t sw_face_light_cache[(SW_LIGHT_CACHE_MAX + 2) * (SW_LIGHT_CACHE_MAX + 2)];

// Reciprocal table replaces the per-block integer divide of the span stepping
// code ((u1-u0)*65536/len) with one float multiply: an fdiv is ~39 cycles on a
// 486/Pentium and is worth hundreds of cycles per triangle on small spans.
#define SW_INV_WIDTH_MAX 320
static float sw_inv_width[SW_INV_WIDTH_MAX + 1];
static void sw_init_inv_width(void)
{
	if (sw_inv_width[1] != 0.0f)
		return;
	sw_inv_width[1] = 1.0f;
	for (int i = 2; i <= SW_INV_WIDTH_MAX; ++i)
		sw_inv_width[i] = 1.0f / (float)i;
}
#define SW_INV_WIDTH(len) ((len) <= SW_INV_WIDTH_MAX ? sw_inv_width[len] : 1.0f / (float)(len))

// Pack face lighting into 10-bit-per-channel fixed point ([0..512], 256 == 1.0)
// once per face per frame instead of running the style loop per pixel.

// Persistent per-face caches: the lightstyle table rarely changes between
// frames, so rebuilding every miniature every frame costs thousands of integer
// divides for nothing. Samples persist per face index and are invalidated only
// when the lightstyle rgb values actually change.
typedef struct sw_face_light_store_s {
	int light_width;
	int light_height;
	uint32_t *samples;
	unsigned generation;
	unsigned light_stamp;
	unsigned single_style_ver;
	int num_styles;
	byte styles[MAXLIGHTMAPS];
	int style_fixed[MAXLIGHTMAPS][3];
} sw_face_light_store_t;
static sw_face_light_store_t *sw_face_light_stores;
static int sw_face_light_store_count;
static unsigned sw_face_light_generation;
static unsigned sw_face_light_stamp_seq;
static const void *sw_face_light_world;

// Quake-style pre-lit mipmapped RGB565 surface cache: builds each visible
// (face, mip, image, light_stamp) once into a power-of-two strided RGB565
// tile (stride in {16,32,64,128,256}), eliminating all per-pixel lightmap
// stepping, shade-row lookups, and texture-wrap masking from the world loop.
#define SW_SURFCACHE_BYTES (12u * 1024u * 1024u)
typedef struct sw_surf_entry_s {
	uint16_t *pixels;
	const sw_image_t *image;
	unsigned cache_gen;
	unsigned light_stamp;
	short surf_w;
	short surf_h;
	byte stride_shift;
} sw_surf_entry_t;

typedef struct sw_face_surf_s {
	sw_surf_entry_t mips[SW_MIP_LEVELS];
} sw_face_surf_t;

static byte *sw_surfcache_pool;
static size_t sw_surfcache_used;
static unsigned sw_surfcache_gen = 1;
static sw_face_surf_t *sw_face_surfs;
static int sw_face_surf_count;

static void sw_surfcache_reset(void)
{
	sw_surfcache_used = 0;
	if (++sw_surfcache_gen == 0)
	{
		if (sw_face_surfs != NULL && sw_face_surf_count > 0)
			memset(sw_face_surfs, 0, sizeof(*sw_face_surfs) * (size_t)sw_face_surf_count);
		sw_surfcache_gen = 1;
	}
}

static uint16_t *sw_surfcache_alloc(const size_t bytes)
{
	const size_t aligned = (bytes + 15u) & ~(size_t)15u;
	if (aligned > SW_SURFCACHE_BYTES)
		return NULL;
	if (sw_surfcache_pool == NULL)
	{
		sw_surfcache_pool = malloc(SW_SURFCACHE_BYTES);
		if (sw_surfcache_pool == NULL)
			return NULL;
	}
	if (sw_surfcache_used + aligned > SW_SURFCACHE_BYTES)
		sw_surfcache_reset();
	uint16_t *out = (uint16_t *)(sw_surfcache_pool + sw_surfcache_used);
	sw_surfcache_used += aligned;
	return out;
}

// Pack the dense lw x lh miniature into a (lw+2) x (lh+2) band with
// edge-extended rows and columns. Spans can then index light cells without
// any per-pixel clamping (sub-texel overshoot never exceeds one cell).
static void band_pack_light(const uint32_t *dense, const int lw, const int lh, uint32_t *band)
{
	const int bw = lw + 2;
	for (int r = 0; r < lh; ++r)
		memcpy(band + (r + 1) * bw + 1, dense + r * lw, sizeof(uint32_t) * (size_t)lw);
	for (int r = 1; r <= lh; ++r)
	{
		band[r * bw] = band[r * bw + 1];
		band[r * bw + lw + 1] = band[r * bw + lw];
	}
	memcpy(band, band + bw, sizeof(uint32_t) * (size_t)bw);
	memcpy(band + (lh + 1) * bw, band + lh * bw, sizeof(uint32_t) * (size_t)bw);
}

// E22/ideas#22: shade-row LUTs for the pow2 FTB lane. span_modulate3's per
// channel min(31,(c5*l)>>8) / min(63,(c6*l)>>8) over the full (channel,light)
// domain is 96KB of tables, but the working set per cell = 3 rows of 32/64
// bytes: hot. Built once, row pointers refreshed at light-class moves.
// min(q,(c*l)>>8) per entry == span_modulate3's exact form (E19c-verified
// nested-floor identity), bit-identical by construction.
static byte sw_mul5shade[1024][32];
static byte sw_mul6shade[1024][64];
static uint16_t sw_mul5r_hi[256][32];
static uint16_t sw_mul6g_mid[256][64];
// Bits-below masks for the fused block kernel's per-word valid masks.
// (non-static: only the asm kernel references it, so the compiler must emit it)
uint32_t sw_lowmask_tab[33];
static qboolean sw_shade_ready;
static void sw_shade_init(void)
{
	sw_shade_ready = true;
	for (int k = 0; k <= 32; ++k)
		sw_lowmask_tab[k] = (k == 32) ? 0xFFFFFFFFu : ((1u << k) - 1u);
	for (int l = 0; l < 1024; ++l)
		for (int c = 0; c < 64; ++c)
		{
			const unsigned v = ((unsigned)c * (unsigned)l) >> 8;
			if (c < 32)
				sw_mul5shade[l][c] = (byte)min(v, 31u);
			sw_mul6shade[l][c] = (byte)min(v, 63u);
		}
	for (int lq = 0; lq < 256; ++lq)
	{
		const int l = lq << 2;
		for (int c = 0; c < 32; ++c)
			sw_mul5r_hi[lq][c] = (uint16_t)((unsigned)sw_mul5shade[l][c] << 11);
		for (int c = 0; c < 64; ++c)
			sw_mul6g_mid[lq][c] = (uint16_t)((unsigned)sw_mul6shade[l][c] << 5);
	}
}

// span_modulate with the light channels pre-unpacked (avoids re-extracting
// them per pixel; the caller keeps them in registers per light cell).
static inline uint16_t span_modulate3(const uint16_t texel, const unsigned lr, const unsigned lg,
	const unsigned lb)
{
	// E19c/ideas#19(c): the 8-bit expansion cancels algebraically. With
	// r5 = texel>>11, old R = min(255,(r5*lr)>>5)>>3 == min(31,(r5*lr)>>8)
	// (nested floor(floor(x/32)/8) = floor(x/256) for x <= 31713; clamp classes
	// agree at both ends). Green/blue identically. Bit-identical output, six
	// fewer ops per px. The 128KB product-LUT form stays CLOSED (run #5).
	unsigned r = (((texel >> 11) & 31u) * lr) >> 8;
	unsigned g = (((texel >> 5) & 63u) * lg) >> 8;
	unsigned b = ((texel & 31u) * lb) >> 8;
	if (r > 31u) r = 31u;
	if (g > 63u) g = 63u;
	if (b > 31u) b = 31u;
	return (uint16_t)((r << 11) | (g << 5) | b);
}

static inline unsigned sw_style_refresh(const int style_index)
{
	if (sw_style_stamp[style_index] != sw_style_frame)
	{
		const lightstyle_t *lightstyle = sw_refdef.lightstyles != NULL ? &sw_refdef.lightstyles[style_index] : NULL;
		const int r = lightstyle != NULL ? sw_lrint(lightstyle->rgb[0] * 128.0f) : 128;
		const int g = lightstyle != NULL ? sw_lrint(lightstyle->rgb[1] * 128.0f) : 128;
		const int b = lightstyle != NULL ? sw_lrint(lightstyle->rgb[2] * 128.0f) : 128;
		if (sw_style_ver[style_index] == 0 ||
			sw_style_fixed[style_index][0] != r ||
			sw_style_fixed[style_index][1] != g ||
			sw_style_fixed[style_index][2] != b)
		{
			sw_style_fixed[style_index][0] = r;
			sw_style_fixed[style_index][1] = g;
			sw_style_fixed[style_index][2] = b;
			if (++sw_style_ver_seq == 0)
				sw_style_ver_seq = 1;
			sw_style_ver[style_index] = sw_style_ver_seq;
		}
		sw_style_stamp[style_index] = sw_style_frame;
	}
	return sw_style_ver[style_index];
}

// Style factors (style * 128, fixed point) plus the style layer indexes a
// face references. Doubles as the per-face rebuild signature for the
// cross-frame light store: a face is rebuilt only when its own styles
// changed, so torch flicker no longer invalidates the whole pool.
static int face_style_signature(const dface_t *face, int style_fixed[MAXLIGHTMAPS][3],
	byte styles[MAXLIGHTMAPS])
{
	int num_styles = 0;
	for (int style = 0; style < MAXLIGHTMAPS && face->styles[style] != 255; ++style)
	{
		const int style_index = face->styles[style];
		(void)sw_style_refresh(style_index);
		style_fixed[num_styles][0] = sw_style_fixed[style_index][0];
		style_fixed[num_styles][1] = sw_style_fixed[style_index][1];
		style_fixed[num_styles][2] = sw_style_fixed[style_index][2];
		styles[num_styles] = face->styles[style];
		++num_styles;
	}
	return num_styles;
}

static qboolean build_face_light(const sw_bsp_t *bsp, const dface_t *face, const int light_width,
	const int light_height, uint32_t *target)
{
	if (face == NULL)
	{
		const uint32_t white = (256u << 20) | (256u << 10) | 256u;
		const int count = light_width * light_height > 0 ? light_width * light_height : SW_LIGHT_CACHE_MAX * SW_LIGHT_CACHE_MAX;
		for (int i = 0; i < count; ++i)
			target[i] = white;
		return true;
	}
	if (light_width > SW_LIGHT_CACHE_MAX || light_height > SW_LIGHT_CACHE_MAX)
		return false;
	const int light_offset = LittleLong(face->lightofs);
	if (light_offset < 0 || bsp->lighting_length == 0)
	{
		const uint32_t white = (256u << 20) | (256u << 10) | 256u;
		for (int i = 0; i < light_width * light_height; ++i)
			target[i] = white;
		return true;
	}
	const size_t layer_size = (size_t)light_width * (size_t)light_height * 3;
	byte styles[MAXLIGHTMAPS];
	int style_fixed[MAXLIGHTMAPS][3];
	const int num_styles = face_style_signature(face, style_fixed, styles);
	if (num_styles == 0)
	{
		const uint32_t white = (256u << 20) | (256u << 10) | 256u;
		for (int i = 0; i < light_width * light_height; ++i)
			target[i] = white;
		return true;
	}
	const long sample_count = light_width * light_height;
	for (int sample = 0; sample < sample_count; ++sample)
	{
		long acc_r = 0, acc_g = 0, acc_b = 0;
		for (int style = 0; style < num_styles; ++style)
		{
			const size_t offset = (size_t)light_offset + (size_t)style * layer_size + (size_t)sample * 3;
			if (offset + 3 > (size_t)bsp->lighting_length)
				break;
			acc_r += bsp->lighting[offset] * (long)style_fixed[style][0];
			acc_g += bsp->lighting[offset + 1] * (long)style_fixed[style][1];
			acc_b += bsp->lighting[offset + 2] * (long)style_fixed[style][2];
		}
		// acc units: byte * (style * 128); target units: light * 256 clamped to [0..512]
		// L = acc*2/255 approximated with a reciprocal multiply: (acc*2+127)*0x8081>>23
		const long r = min(512, ((acc_r * 2 + 127) * 257) >> 16);
		const long g = min(512, ((acc_g * 2 + 127) * 257) >> 16);
		const long b = min(512, ((acc_b * 2 + 127) * 257) >> 16);
		target[sample] = (uint32_t)r << 20 | (uint32_t)g << 10 | (uint32_t)b;
	}
	return true;
}

static inline uint16_t span_modulate(const uint16_t texel, const uint32_t light_packed)
{
	unsigned r = ((((texel >> 8) & 0xF8u) * ((light_packed >> 20) & 1023u)) + 128u) >> 8;
	unsigned g = ((((texel >> 3) & 0xFCu) * ((light_packed >> 10) & 1023u)) + 128u) >> 8;
	unsigned b = ((((texel << 3) & 0xF8u) * (light_packed & 1023u)) + 128u) >> 8;
	if (r > 255u) r = 255u;
	if (g > 255u) g = 255u;
	if (b > 255u) b = 255u;
	return (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

// E59b S-buffer coverage mask: one bit per pixel, set when a world pixel
// accepts. Because world faces draw front-to-back (BSP plane order = depth
// order for disjoint convex content), a set bit MEANS 'the z-buffer value
// here is >= this candidate key' — so the mask test is bit-exactly the
// z-test outcome, and the world loop never reads zb at all. zb writes stay
// for entities/warp/sky. Alpha-test faces take the per-px lane instead.
#define SW_COVER_WORDS 20 // 640 px max / 32
extern uint32_t sw_covermask[480][SW_COVER_WORDS];

// The coverage mask is only equivalent to a z-test while the static world is
// emitted in strict front-to-back BSP order. Brush entities do not satisfy
// that invariant.
static qboolean sw_world_ftb_mask_active;
static qboolean sw_brush_span_active;
static qboolean project_point(const vec3_t point, int *x, int *y, float *depth);

#define SW_WORLD_SHADE_SLOTS 4096
typedef struct sw_world_shade_slot_s {
	const sw_image_t *image;
	uint32_t light;
	uint16_t row[256];
} sw_world_shade_slot_t;

static sw_world_shade_slot_t sw_world_shade_cache[SW_WORLD_SHADE_SLOTS];
static uint16_t sw_world_shade_scratch[256];
static const sw_image_t *sw_world_shade_image;

static void sw_world_build_shade_row(uint16_t row[256], const sw_image_t *image, const uint32_t qlight)
{
	if (!sw_shade_ready)
		sw_shade_init();
	const uint16_t *const r_hi = sw_mul5r_hi[(qlight >> 22) & 255u];
	const uint16_t *const g_mid = sw_mul6g_mid[(qlight >> 12) & 255u];
	const byte *const mul5b = sw_mul5shade[qlight & 1023u];
	const uint16_t *const pal = image->pal565;
	for (int i = 0; i < 256; ++i)
	{
		const uint16_t texel = pal[i];
		row[i] = (uint16_t)(r_hi[(texel >> 11) & 31u] |
			g_mid[(texel >> 5) & 63u] | mul5b[texel & 31u]);
	}
}

static byte sw_world_shade_rr[SW_WORLD_SHADE_SLOTS / 4];

static const uint16_t *sw_world_shade_probe(const uint32_t light)
{
	const uint32_t qlight = light & ~((3u << 20) | (3u << 10) | 3u);
	const unsigned set = (unsigned)(((uintptr_t)sw_world_shade_image >> 4) ^
		((uintptr_t)sw_world_shade_image >> 13) ^ (qlight >> 2) ^ (qlight >> 16)) & ((SW_WORLD_SHADE_SLOTS / 4) - 1);
	const unsigned base = set << 2;
	for (int way = 0; way < 4; ++way)
	{
		sw_world_shade_slot_t *const entry = &sw_world_shade_cache[base + (unsigned)way];
		if (entry->image == sw_world_shade_image && entry->light == qlight)
		{
			++sw_stats.bench_world_shade_hits;
			return entry->row;
		}
	}
	return NULL;
}

const uint16_t *sw_world_shade_row(const uint32_t light)
{
	// 4-way set-associative cache (1024 sets x 4 ways) with step-4 light
	// quantization (129 levels/channel, 4x finer than RGB565's 5-6-5 bits).
	const uint32_t qlight = light & ~((3u << 20) | (3u << 10) | 3u);
	const unsigned set = (unsigned)(((uintptr_t)sw_world_shade_image >> 4) ^
		((uintptr_t)sw_world_shade_image >> 13) ^ (qlight >> 2) ^ (qlight >> 16)) & ((SW_WORLD_SHADE_SLOTS / 4) - 1);
	const unsigned base = set << 2;
	int empty = -1;
	for (int way = 0; way < 4; ++way)
	{
		sw_world_shade_slot_t *const entry = &sw_world_shade_cache[base + (unsigned)way];
		if (entry->image == sw_world_shade_image && entry->light == qlight)
		{
			++sw_stats.bench_world_shade_hits;
			return entry->row;
		}
		if (entry->image == NULL && empty < 0)
			empty = way;
	}
	const int victim = empty >= 0 ? empty : (int)(sw_world_shade_rr[set]++ & 3u);
	sw_world_shade_slot_t *const entry = &sw_world_shade_cache[base + (unsigned)victim];
	entry->image = sw_world_shade_image;
	entry->light = qlight;
	sw_world_build_shade_row(entry->row, sw_world_shade_image, qlight);
	++sw_stats.bench_world_shade_misses;
	++sw_stats.bench_world_shade_builds;
	return entry->row;
}

extern void sw_surf_blit_rect_pmmx(uint16_t *dst, const byte *src, const uint16_t *shade_row,
	int dst_stride_bytes, int src_stride_bytes, int h, int w_quads);

__asm__(
	".intel_syntax noprefix\n"
	".p2align 4\n"
	".globl _sw_surf_blit_rect_pmmx\n"
	"_sw_surf_blit_rect_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"mov edi, DWORD PTR [esp+20]\n" /* dst */
	"mov esi, DWORD PTR [esp+24]\n" /* src */
	"mov ebx, DWORD PTR [esp+28]\n" /* shade_row */
	"mov ebp, DWORD PTR [esp+40]\n" /* h */
	"mov eax, DWORD PTR [esp+44]\n" /* w_quads */
	"cmp eax, 4\n"
	"je sw_sb_row16\n"
	"cmp eax, 2\n"
	"je sw_sb_row8\n"
	"sw_sb_row4:\n"
	"mov eax, DWORD PTR [esi+0]\n"
	"movzx ecx, al\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+0], dx\n"
	"movzx ecx, ah\n"
	"shr eax, 16\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+2], dx\n"
	"movzx ecx, al\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+4], dx\n"
	"movzx ecx, ah\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+6], dx\n"
	"add edi, DWORD PTR [esp+32]\n"
	"add esi, DWORD PTR [esp+36]\n"
	"dec ebp\n"
	"jnz sw_sb_row4\n"
	"jmp sw_sb_done\n"
	".p2align 4\n"
	"sw_sb_row8:\n"
	"mov eax, DWORD PTR [esi+0]\n"
	"movzx ecx, al\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+0], dx\n"
	"movzx ecx, ah\n"
	"shr eax, 16\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+2], dx\n"
	"movzx ecx, al\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+4], dx\n"
	"movzx ecx, ah\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+6], dx\n"
	"mov eax, DWORD PTR [esi+4]\n"
	"movzx ecx, al\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+8], dx\n"
	"movzx ecx, ah\n"
	"shr eax, 16\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+10], dx\n"
	"movzx ecx, al\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+12], dx\n"
	"movzx ecx, ah\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+14], dx\n"
	"add edi, DWORD PTR [esp+32]\n"
	"add esi, DWORD PTR [esp+36]\n"
	"dec ebp\n"
	"jnz sw_sb_row8\n"
	"jmp sw_sb_done\n"
	".p2align 4\n"
	"sw_sb_row16:\n"
	"mov eax, DWORD PTR [esi+0]\n"
	"movzx ecx, al\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+0], dx\n"
	"movzx ecx, ah\n"
	"shr eax, 16\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+2], dx\n"
	"movzx ecx, al\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+4], dx\n"
	"movzx ecx, ah\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+6], dx\n"
	"mov eax, DWORD PTR [esi+4]\n"
	"movzx ecx, al\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+8], dx\n"
	"movzx ecx, ah\n"
	"shr eax, 16\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+10], dx\n"
	"movzx ecx, al\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+12], dx\n"
	"movzx ecx, ah\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+14], dx\n"
	"mov eax, DWORD PTR [esi+8]\n"
	"movzx ecx, al\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+16], dx\n"
	"movzx ecx, ah\n"
	"shr eax, 16\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+18], dx\n"
	"movzx ecx, al\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+20], dx\n"
	"movzx ecx, ah\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+22], dx\n"
	"mov eax, DWORD PTR [esi+12]\n"
	"movzx ecx, al\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+24], dx\n"
	"movzx ecx, ah\n"
	"shr eax, 16\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+26], dx\n"
	"movzx ecx, al\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+28], dx\n"
	"movzx ecx, ah\n"
	"mov dx, WORD PTR [ebx+ecx*2]\n"
	"mov WORD PTR [edi+30], dx\n"
	"add edi, DWORD PTR [esp+32]\n"
	"add esi, DWORD PTR [esp+36]\n"
	"dec ebp\n"
	"jnz sw_sb_row16\n"
	"sw_sb_done:\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".att_syntax prefix\n");

void SW_WorldShadeCacheReset(void)
{
	memset(sw_world_shade_cache, 0, sizeof(sw_world_shade_cache));
	memset(sw_world_shade_rr, 0, sizeof(sw_world_shade_rr));
	sw_world_shade_image = NULL;
	sw_surfcache_reset();
}

static sw_surf_entry_t *sw_get_face_surface(const int face_index, const int mip,
	const sw_image_t *image, const uint32_t *light_cache, const unsigned light_stamp,
	const int light_min_s, const int light_min_t, const int light_width, const int light_height)
{
	if (face_index < 0 || mip < 0 || mip >= image->num_mips || image->mip_src8[mip] == NULL)
		return NULL;
	const int cell_sz = 16 >> mip;
	const int surf_w = light_width * cell_sz;
	const int surf_h = light_height * cell_sz;
	if (surf_w < 1 || surf_h < 1 || surf_w > 256 || surf_h > 256)
		return NULL;
	if (face_index >= sw_face_surf_count)
	{
		const int new_count = max(face_index + 1, sw_face_surf_count * 2);
		sw_face_surf_t *grown = realloc(sw_face_surfs, sizeof(*sw_face_surfs) * (size_t)new_count);
		if (grown == NULL)
			return NULL;
		memset(grown + sw_face_surf_count, 0, sizeof(*grown) * (size_t)(new_count - sw_face_surf_count));
		sw_face_surfs = grown;
		sw_face_surf_count = new_count;
	}
	sw_surf_entry_t *entry = &sw_face_surfs[face_index].mips[mip];
	if (entry->cache_gen == sw_surfcache_gen && entry->image == image &&
		entry->light_stamp == light_stamp && entry->pixels != NULL)
		return entry;
	int shift = 4;
	while ((1 << shift) < surf_w && shift < 8)
		++shift;
	const int stride = 1 << shift;
	uint16_t *pixels = NULL;
	if (entry->cache_gen == sw_surfcache_gen && entry->pixels != NULL &&
		entry->surf_w == surf_w && entry->surf_h == surf_h && entry->stride_shift == (byte)shift)
		pixels = entry->pixels;
	else
	{
		pixels = sw_surfcache_alloc((size_t)surf_h * (size_t)stride * sizeof(uint16_t));
		if (pixels == NULL)
			return NULL;
	}
	if (!sw_shade_ready)
		sw_shade_init();
	sw_world_shade_image = image;
	const byte *const src = image->mip_src8[mip];
	const int mw = image->mip_width[mip];
	const int mh = image->mip_height[mip];
	const int mmask_w = mw - 1;
	const int mmask_h = mh - 1;
	const int base_tx = light_min_s >> mip;
	const int base_ty = light_min_t >> mip;
	const int light_stride = light_width + 2;
	const uint16_t *const pal = image->pal565;
	const int stride_bytes = stride * 2;
	if (cell_sz >= 8)
	{
		const int w_quads = cell_sz >> 2;
		uint32_t prev_qlight = 0xFFFFFFFFu;
		const uint16_t *shade_row = NULL;
		for (int ct = 0; ct < light_height; ++ct)
		{
			const uint32_t *const lrow = light_cache + (ct + 1) * light_stride + 1;
			const int dst_y0 = ct * cell_sz;
			const int ty0 = base_ty + dst_y0;
			const int ty_start = ty0 & mmask_h;
			const int h1 = ty_start + cell_sz <= mh ? cell_sz : (mh - ty_start);
			const int h2 = cell_sz - h1;
			for (int cs = 0; cs < light_width; ++cs)
			{
				const uint32_t qlight = lrow[cs] & ~((3u << 20) | (3u << 10) | 3u);
				if (qlight != prev_qlight)
				{
					prev_qlight = qlight;
					shade_row = sw_world_shade_row(qlight);
				}
				const int dst_x0 = cs * cell_sz;
				const int tx0 = base_tx + dst_x0;
				const int tx_start = tx0 & mmask_w;
				if (tx_start + cell_sz <= mw)
				{
					uint16_t *const dst0 = pixels + dst_y0 * stride + dst_x0;
					sw_surf_blit_rect_pmmx(dst0, src + ty_start * mw + tx_start, shade_row,
						stride_bytes, mw, h1, w_quads);
					if (h2 > 0)
						sw_surf_blit_rect_pmmx(dst0 + h1 * stride, src + tx_start, shade_row,
							stride_bytes, mw, h2, w_quads);
				}
				else
				{
					for (int ly = 0; ly < cell_sz; ++ly)
					{
						const byte *const srow = src + ((ty0 + ly) & mmask_h) * mw;
						uint16_t *const drow = pixels + (dst_y0 + ly) * stride + dst_x0;
						for (int lx = 0; lx < cell_sz; ++lx)
							drow[lx] = shade_row[srow[(tx0 + lx) & mmask_w]];
					}
				}
			}
		}
	}
	else
	{
		// For mip 2..3 (cell_sz = 4, 2 -> 16, 4 texels/cell): use a cached
		// shade row if already hot (zero cache pollution), else shade directly.
		for (int ct = 0; ct < light_height; ++ct)
		{
			const uint32_t *const lrow = light_cache + (ct + 1) * light_stride + 1;
			const int dst_y0 = ct * cell_sz;
			const int ty0 = base_ty + dst_y0;
			const int ty_start = ty0 & mmask_h;
			const int h1 = ty_start + cell_sz <= mh ? cell_sz : (mh - ty_start);
			const int h2 = cell_sz - h1;
			for (int cs = 0; cs < light_width; ++cs)
			{
				const uint32_t light = lrow[cs];
				const int dst_x0 = cs * cell_sz;
				const int tx0 = base_tx + dst_x0;
				const int tx_start = tx0 & mmask_w;
				if (cell_sz == 4 && tx_start + 4 <= mw)
				{
					const uint16_t *const cached_row = sw_world_shade_probe(light);
					if (cached_row != NULL)
					{
						uint16_t *const dst0 = pixels + dst_y0 * stride + dst_x0;
						sw_surf_blit_rect_pmmx(dst0, src + ty_start * mw + tx_start, cached_row,
							stride_bytes, mw, h1, 1);
						if (h2 > 0)
							sw_surf_blit_rect_pmmx(dst0 + h1 * stride, src + tx_start, cached_row,
								stride_bytes, mw, h2, 1);
						continue;
					}
				}
				const uint16_t *const r_hi = sw_mul5r_hi[(light >> 22) & 255u];
				const uint16_t *const g_mid = sw_mul6g_mid[(light >> 12) & 255u];
				const byte *const mul5b = sw_mul5shade[light & 1023u];
				for (int ly = 0; ly < cell_sz; ++ly)
				{
					const byte *const srow = src + ((ty0 + ly) & mmask_h) * mw;
					uint16_t *const drow = pixels + (dst_y0 + ly) * stride + dst_x0;
					for (int lx = 0; lx < cell_sz; ++lx)
					{
						const uint16_t texel = pal[srow[(tx0 + lx) & mmask_w]];
						drow[lx] = (uint16_t)(r_hi[(texel >> 11) & 31u] |
							g_mid[(texel >> 5) & 63u] | mul5b[texel & 31u]);
					}
				}
			}
		}
	}
	entry->pixels = pixels;
	entry->image = image;
	entry->cache_gen = sw_surfcache_gen;
	entry->light_stamp = light_stamp;
	entry->surf_w = (short)surf_w;
	entry->surf_h = (short)surf_h;
	entry->stride_shift = (byte)shift;
	return entry;
}

static int sw_tag_face_paint_count;
static int sw_tag_face_paint_last;

typedef struct sw_world_paint_ctx_s {
	uint16_t *fb;
	uint32_t *zb;
	const uint16_t *pixels;
	const uint32_t *light_cache;
	const byte *mul5base;
	const byte *mul6base;
	const byte *mul5r;
	const byte *mul6g;
	const byte *mul5b;
	int texture_width;
	int mask_w;
	int mask_h;
	int light_stride;
	int run;
	int iu;
	int it;
	int ils;
	int ilt;
	int iu_step;
	int it_step;
	int ils_step;
	int ilt_step;
	uint32_t ikey;
	int ikey_step;
	int light_prev_idx;
	unsigned mag;
	unsigned accepted;
} sw_world_paint_ctx_t;

typedef char sw_world_paint_ctx_size_check[sizeof(sw_world_paint_ctx_t) == 108 ? 1 : -1];
typedef char sw_world_paint_ctx_iu_check[offsetof(sw_world_paint_ctx_t, iu) == 56 ? 1 : -1];
typedef char sw_world_paint_ctx_key_check[offsetof(sw_world_paint_ctx_t, ikey) == 88 ? 1 : -1];

/* Block-level fused m8 kernel context: one call paints an entire world
 * block (covermask-driven run walking, gap stepping, per-run light cells).
 * iu/it are maintained in registers inside the kernel; ils/ilt/ikey step
 * from this context. light_prev_idx/shade_row carry across blocks of a
 * face (reset per face by draw_face_spans; shade rows are deterministic
 * per (image, light) so carrying is output-exact). */
typedef struct {
	uint16_t *fb;              /*  0: fb_row + x0 */
	uint32_t *zb;              /*  4: zb_row + x0 */
	const byte *src8;          /*  8 */
	const uint32_t *light_cache; /* 12 */
	uint32_t *cw;              /* 16: &sw_covermask[y][x0 >> 5] */
	int width;                 /* 20 */
	int mask_w;                /* 24 */
	int mask_h;                /* 28 */
	int light_stride;          /* 32 */
	int n;                     /* 36: block pixels */
	int x0_shift;              /* 40: x0 & 31 */
	int iu;                    /* 44 */
	int it;                    /* 48 */
	int ils;                   /* 52 */
	int ilt;                   /* 56 */
	int iu_step;               /* 60 */
	int it_step;               /* 64 */
	int ils_step;              /* 68 */
	int ilt_step;              /* 72 */
	uint32_t ikey;             /* 76 */
	int ikey_step;             /* 80 */
	int light_prev_idx;        /* 84: cached light cell, -1 forces resolve */
	const uint16_t *shade_row; /* 88: current shade row */
	unsigned depth_writes;     /* 92: out */
} sw_world_blk_ctx_t;

typedef char sw_world_blk_ctx_size_check[sizeof(sw_world_blk_ctx_t) == 96 ? 1 : -1];
typedef char sw_world_blk_ctx_iu_check[offsetof(sw_world_blk_ctx_t, iu) == 44 ? 1 : -1];
typedef char sw_world_blk_ctx_key_check[offsetof(sw_world_blk_ctx_t, ikey) == 76 ? 1 : -1];

static sw_world_paint_ctx_t sw_world_paint_ctx;
static sw_world_blk_ctx_t sw_world_blk_ctx;
extern void sw_world_paint_run_pmmx(void);
extern void sw_world_paint_m8_run_pmmx(void);
extern void sw_world_paint_m8_block_pmmx(void);
extern void sw_world_paint_zrun_pmmx(void);
extern uint32_t *sw_world_patch_sites[8];
extern uint32_t *sw_world_blk_patch_sites[8];

__asm__(
	".intel_syntax noprefix\n"
	".align 16\n"
	".globl _sw_world_paint_run_pmmx\n"
	"_sw_world_paint_run_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"mov edi, DWORD PTR [_sw_world_paint_ctx+0]\n"
	"mov esi, DWORD PTR [_sw_world_paint_ctx+4]\n"
	"mov ebp, DWORD PTR [_sw_world_paint_ctx+88]\n"
	".globl _sw_world_kernel_px_prefix\n"
	"_sw_world_kernel_px_prefix:\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+60]\n"
	"sar eax, 16\n"
	".byte 0x25\n"
	".Lsw_patch_mask_h: .long 0x12345678\n"
	".byte 0x69, 0xc0\n"
	".Lsw_patch_width: .long 0x12345678\n"
	"mov ecx, DWORD PTR [_sw_world_paint_ctx+56]\n"
	"sar ecx, 16\n"
	".byte 0x81, 0xe1\n"
	".Lsw_patch_mask_w: .long 0x12345678\n"
	"add eax, ecx\n"
	".byte 0x0f, 0xb7, 0x1c, 0x45\n"
	".Lsw_patch_pixels: .long 0x12345678\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+68]\n"
	"shr eax, 20\n"
	"imul eax, DWORD PTR [_sw_world_paint_ctx+48]\n"
	"mov ecx, DWORD PTR [_sw_world_paint_ctx+64]\n"
	"shr ecx, 20\n"
	"add eax, ecx\n"
	"cmp eax, DWORD PTR [_sw_world_paint_ctx+96]\n"
	"jne _sw_world_kernel_light_reload\n"
	"jmp _sw_world_kernel_shade_store\n"
	".globl _sw_world_kernel_light_reload\n"
	"_sw_world_kernel_light_reload:\n"
	"mov DWORD PTR [_sw_world_paint_ctx+96], eax\n"
	"mov edx, DWORD PTR [_sw_world_paint_ctx+12]\n"
	"mov edx, DWORD PTR [edx+eax*4]\n"
	"mov eax, edx\n"
	"shr eax, 20\n"
	"and eax, 1023\n"
	"shl eax, 5\n"
	"add eax, DWORD PTR [_sw_world_paint_ctx+16]\n"
	"mov DWORD PTR [_sw_world_paint_ctx+24], eax\n"
	"mov eax, edx\n"
	"shr eax, 10\n"
	"and eax, 1023\n"
	"shl eax, 6\n"
	"add eax, DWORD PTR [_sw_world_paint_ctx+20]\n"
	"mov DWORD PTR [_sw_world_paint_ctx+28], eax\n"
	"and edx, 1023\n"
	"shl edx, 5\n"
	"add edx, DWORD PTR [_sw_world_paint_ctx+16]\n"
	"mov DWORD PTR [_sw_world_paint_ctx+32], edx\n"
	".globl _sw_world_kernel_shade_store\n"
	"_sw_world_kernel_shade_store:\n"
	"mov eax, ebx\n"
	"shr eax, 5\n"
	"and eax, 63\n"
	"mov edx, DWORD PTR [_sw_world_paint_ctx+28]\n"
	"movzx ecx, BYTE PTR [edx+eax]\n"
	"shl ecx, 5\n"
	"mov eax, ebx\n"
	"shr eax, 11\n"
	"mov edx, DWORD PTR [_sw_world_paint_ctx+24]\n"
	"movzx eax, BYTE PTR [edx+eax]\n"
	"shl eax, 11\n"
	"or ecx, eax\n"
	"and ebx, 31\n"
	"mov edx, DWORD PTR [_sw_world_paint_ctx+32]\n"
	"movzx eax, BYTE PTR [edx+ebx]\n"
	"or eax, ecx\n"
	"xor edx, edx\n"
	"cmp ax, 0xf81f\n"
	"sete dl\n"
	"add DWORD PTR [_sw_world_paint_ctx+100], edx\n"
	"mov WORD PTR [edi], ax\n"
	"mov DWORD PTR [esi], ebp\n"
	".globl _sw_world_kernel_advance\n"
	"_sw_world_kernel_advance:\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+72]\n"
	"add DWORD PTR [_sw_world_paint_ctx+56], eax\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+76]\n"
	"add DWORD PTR [_sw_world_paint_ctx+60], eax\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+80]\n"
	"add DWORD PTR [_sw_world_paint_ctx+64], eax\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+84]\n"
	"add DWORD PTR [_sw_world_paint_ctx+68], eax\n"
	"add ebp, DWORD PTR [_sw_world_paint_ctx+92]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [_sw_world_paint_ctx+52]\n"
	"jnz _sw_world_kernel_px_prefix\n"
	".globl _sw_world_kernel_end\n"
	"_sw_world_kernel_end:\n"
	"mov DWORD PTR [_sw_world_paint_ctx+88], ebp\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".align 16\n"
	".globl _sw_world_paint_m8_run_pmmx\n"
	"_sw_world_paint_m8_run_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"mov edi, DWORD PTR [_sw_world_paint_ctx+0]\n"
	"mov esi, DWORD PTR [_sw_world_paint_ctx+4]\n"
	"mov ebp, DWORD PTR [_sw_world_paint_ctx+88]\n"
	"_sw_world_m8kernel_px_prefix:\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+60]\n"
	"sar eax, 16\n"
	".byte 0x25\n"
	".Lsw_m8_patch_mask_h: .long 0x12345678\n"
	".byte 0x69, 0xc0\n"
	".Lsw_m8_patch_width: .long 0x12345678\n"
	"mov ecx, DWORD PTR [_sw_world_paint_ctx+56]\n"
	"sar ecx, 16\n"
	".byte 0x81, 0xe1\n"
	".Lsw_m8_patch_mask_w: .long 0x12345678\n"
	"add eax, ecx\n"
	".byte 0x0f, 0xb6, 0x1c, 0x05\n"
	".Lsw_m8_patch_pixels: .long 0x12345678\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+68]\n"
	"shr eax, 20\n"
	"imul eax, DWORD PTR [_sw_world_paint_ctx+48]\n"
	"mov ecx, DWORD PTR [_sw_world_paint_ctx+64]\n"
	"shr ecx, 20\n"
	"add eax, ecx\n"
	"cmp eax, DWORD PTR [_sw_world_paint_ctx+96]\n"
	"je _sw_world_m8kernel_shade_store\n"
	"mov DWORD PTR [_sw_world_paint_ctx+96], eax\n"
	"mov edx, DWORD PTR [_sw_world_paint_ctx+12]\n"
	"mov edx, DWORD PTR [edx+eax*4]\n"
	"push edx\n"
	"call _sw_world_shade_row\n"
	"add esp, 4\n"
	"mov DWORD PTR [_sw_world_paint_ctx+24], eax\n"
	"_sw_world_m8kernel_shade_store:\n"
	"mov edx, DWORD PTR [_sw_world_paint_ctx+24]\n"
	"movzx eax, WORD PTR [edx+ebx*2]\n"
	"xor edx, edx\n"
	"cmp ax, 0xf81f\n"
	"sete dl\n"
	"add DWORD PTR [_sw_world_paint_ctx+100], edx\n"
	"mov WORD PTR [edi], ax\n"
	"mov DWORD PTR [esi], ebp\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+72]\n"
	"add DWORD PTR [_sw_world_paint_ctx+56], eax\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+76]\n"
	"add DWORD PTR [_sw_world_paint_ctx+60], eax\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+80]\n"
	"add DWORD PTR [_sw_world_paint_ctx+64], eax\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+84]\n"
	"add DWORD PTR [_sw_world_paint_ctx+68], eax\n"
	"add ebp, DWORD PTR [_sw_world_paint_ctx+92]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [_sw_world_paint_ctx+52]\n"
	"jnz _sw_world_m8kernel_px_prefix\n"
	"mov DWORD PTR [_sw_world_paint_ctx+88], ebp\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".align 16\n"
	".globl _sw_world_paint_zrun_pmmx\n"
	"_sw_world_paint_zrun_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"mov edi, DWORD PTR [_sw_world_paint_ctx+0]\n"
	"mov esi, DWORD PTR [_sw_world_paint_ctx+4]\n"
	"mov ebp, DWORD PTR [_sw_world_paint_ctx+88]\n"
	"_sw_world_zkernel_px_prefix:\n"
	"cmp ebp, DWORD PTR [esi]\n"
	"jb _sw_world_zkernel_advance\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+60]\n"
	"sar eax, 16\n"
	"and eax, DWORD PTR [_sw_world_paint_ctx+44]\n"
	"imul eax, DWORD PTR [_sw_world_paint_ctx+36]\n"
	"mov ecx, DWORD PTR [_sw_world_paint_ctx+56]\n"
	"sar ecx, 16\n"
	"and ecx, DWORD PTR [_sw_world_paint_ctx+40]\n"
	"add eax, ecx\n"
	"mov edx, DWORD PTR [_sw_world_paint_ctx+8]\n"
	"movzx ebx, WORD PTR [edx+eax*2]\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+68]\n"
	"shr eax, 20\n"
	"imul eax, DWORD PTR [_sw_world_paint_ctx+48]\n"
	"mov ecx, DWORD PTR [_sw_world_paint_ctx+64]\n"
	"shr ecx, 20\n"
	"add eax, ecx\n"
	"cmp eax, DWORD PTR [_sw_world_paint_ctx+96]\n"
	"je _sw_world_zkernel_shade_store\n"
	"mov DWORD PTR [_sw_world_paint_ctx+96], eax\n"
	"mov edx, DWORD PTR [_sw_world_paint_ctx+12]\n"
	"mov edx, DWORD PTR [edx+eax*4]\n"
	"mov eax, edx\n"
	"shr eax, 20\n"
	"and eax, 1023\n"
	"shl eax, 5\n"
	"add eax, DWORD PTR [_sw_world_paint_ctx+16]\n"
	"mov DWORD PTR [_sw_world_paint_ctx+24], eax\n"
	"mov eax, edx\n"
	"shr eax, 10\n"
	"and eax, 1023\n"
	"shl eax, 6\n"
	"add eax, DWORD PTR [_sw_world_paint_ctx+20]\n"
	"mov DWORD PTR [_sw_world_paint_ctx+28], eax\n"
	"and edx, 1023\n"
	"shl edx, 5\n"
	"add edx, DWORD PTR [_sw_world_paint_ctx+16]\n"
	"mov DWORD PTR [_sw_world_paint_ctx+32], edx\n"
	"_sw_world_zkernel_shade_store:\n"
	"mov eax, ebx\n"
	"shr eax, 5\n"
	"and eax, 63\n"
	"mov edx, DWORD PTR [_sw_world_paint_ctx+28]\n"
	"movzx ecx, BYTE PTR [edx+eax]\n"
	"shl ecx, 5\n"
	"mov eax, ebx\n"
	"shr eax, 11\n"
	"mov edx, DWORD PTR [_sw_world_paint_ctx+24]\n"
	"movzx eax, BYTE PTR [edx+eax]\n"
	"shl eax, 11\n"
	"or ecx, eax\n"
	"and ebx, 31\n"
	"mov edx, DWORD PTR [_sw_world_paint_ctx+32]\n"
	"movzx eax, BYTE PTR [edx+ebx]\n"
	"or eax, ecx\n"
	"test ax, ax\n"
	"jz _sw_world_zkernel_advance\n"
	"xor edx, edx\n"
	"cmp ax, 0xf81f\n"
	"sete dl\n"
	"add DWORD PTR [_sw_world_paint_ctx+100], edx\n"
	"mov WORD PTR [edi], ax\n"
	"mov DWORD PTR [esi], ebp\n"
	"inc DWORD PTR [_sw_world_paint_ctx+104]\n"
	"_sw_world_zkernel_advance:\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+72]\n"
	"add DWORD PTR [_sw_world_paint_ctx+56], eax\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+76]\n"
	"add DWORD PTR [_sw_world_paint_ctx+60], eax\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+80]\n"
	"add DWORD PTR [_sw_world_paint_ctx+64], eax\n"
	"mov eax, DWORD PTR [_sw_world_paint_ctx+84]\n"
	"add DWORD PTR [_sw_world_paint_ctx+68], eax\n"
	"add ebp, DWORD PTR [_sw_world_paint_ctx+92]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [_sw_world_paint_ctx+52]\n"
	"jnz _sw_world_zkernel_px_prefix\n"
	"mov DWORD PTR [_sw_world_paint_ctx+88], ebp\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".data\n"
	".align 4\n"
	".globl _sw_world_patch_sites\n"
	"_sw_world_patch_sites:\n"
	".long .Lsw_patch_mask_h, .Lsw_patch_width, .Lsw_patch_mask_w, .Lsw_patch_pixels\n"
	".long .Lsw_m8_patch_mask_h, .Lsw_m8_patch_width, .Lsw_m8_patch_mask_w, .Lsw_m8_patch_pixels\n"
	".text\n"
	".att_syntax prefix\n");

__asm__(
	".intel_syntax noprefix\n"
	".align 16\n"
	".globl _sw_world_paint_m8_block_pmmx\n"
	"_sw_world_paint_m8_block_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"sub esp, 48\n"
	"mov edi, DWORD PTR [_sw_world_blk_ctx+0]\n"   /* fb */
	"mov esi, DWORD PTR [_sw_world_blk_ctx+4]\n"   /* zb */
	"mov ebx, DWORD PTR [_sw_world_blk_ctx+88]\n"  /* shade_row */
	"mov ebp, DWORD PTR [_sw_world_blk_ctx+76]\n"  /* ikey */
	"mov ecx, DWORD PTR [_sw_world_blk_ctx+44]\n"  /* iu */
	"mov eax, DWORD PTR [_sw_world_blk_ctx+48]\n"  /* it */
	"mov edx, DWORD PTR [_sw_world_blk_ctx+36]\n"
	"mov DWORD PTR [esp+0], edx\n"                 /* n_cur */
	"mov edx, DWORD PTR [_sw_world_blk_ctx+40]\n"
	"mov DWORD PTR [esp+4], edx\n"                 /* wp */
	"mov edx, DWORD PTR [_sw_world_blk_ctx+16]\n"
	"mov DWORD PTR [esp+20], edx\n"                /* cw cursor */
	"mov DWORD PTR [esp+36], 0\n"                  /* cur_off */
	"sw_blk_word_loop:\n"
	"cmp DWORD PTR [esp+0], 0\n"
	"je sw_blk_done\n"
	"mov edx, 32\n"
	"sub edx, DWORD PTR [esp+4]\n"
	"cmp edx, DWORD PTR [esp+0]\n"
	"jle sw_blk_have_wlen\n"
	"mov edx, DWORD PTR [esp+0]\n"
	"sw_blk_have_wlen:\n"
	"mov DWORD PTR [esp+32], edx\n"                /* wlen */
	"add edx, DWORD PTR [esp+4]\n"                 /* wp+wlen */
	"mov DWORD PTR [esp+28], edx\n"
	"mov edx, DWORD PTR [esp+4]\n"
	"mov edx, DWORD PTR [_sw_lowmask_tab+edx*4]\n"
	"not edx\n"
	"mov DWORD PTR [esp+24], edx\n"                /* ~lowmask[wp] */
	"mov edx, DWORD PTR [esp+28]\n"
	"mov edx, DWORD PTR [_sw_lowmask_tab+edx*4]\n"
	"and edx, DWORD PTR [esp+24]\n"
	"mov DWORD PTR [esp+12], edx\n"                /* valid */
	"mov edx, DWORD PTR [esp+20]\n"
	"mov edx, DWORD PTR [edx]\n"                   /* word */
	"not edx\n"
	"and edx, DWORD PTR [esp+12]\n"
	"mov DWORD PTR [esp+8], edx\n"                 /* em */
	"mov DWORD PTR [esp+40], ebp\n"                /* spill ikey */
	"mov ebp, DWORD PTR [esp+12]\n"                /* valid */
	"mov edx, DWORD PTR [esp+20]\n"
	"or DWORD PTR [edx], ebp\n"                    /* cw |= valid */
	"mov ebp, DWORD PTR [esp+40]\n"                /* restore ikey */
	"cmp DWORD PTR [esp+8], 0\n"
	"je sw_blk_trailing_gap\n"
	"sw_blk_run_loop:\n"
	"mov edx, DWORD PTR [esp+8]\n"
	"bsf edx, edx\n"                               /* s */
	"mov DWORD PTR [esp+24], edx\n"
	"mov edx, DWORD PTR [esp+8]\n"
	"neg edx\n"
	"and edx, DWORD PTR [esp+8]\n"                 /* lo */
	"add DWORD PTR [esp+8], edx\n"                 /* em += lo */
	"jz sw_blk_run_len32\n"
	"bsf edx, DWORD PTR [esp+8]\n"
	"sub edx, DWORD PTR [esp+24]\n"
	"mov DWORD PTR [esp+16], edx\n"                /* L */
	"mov edx, DWORD PTR [esp+8]\n"
	"dec edx\n"
	"and DWORD PTR [esp+8], edx\n"                 /* em &= em-1: drop terminator */
	"jmp sw_blk_run_gap\n"
	"sw_blk_run_len32:\n"
	"mov edx, 32\n"
	"sub edx, DWORD PTR [esp+24]\n"
	"mov DWORD PTR [esp+16], edx\n"
	"sw_blk_run_gap:\n"
	"mov edx, DWORD PTR [esp+24]\n"                /* s */
	"sub edx, DWORD PTR [esp+4]\n"                 /* -wp */
	"sub edx, DWORD PTR [esp+36]\n"                /* -cur_off = gap */
	"test edx, edx\n"
	"jz sw_blk_light_check\n"
	"mov DWORD PTR [esp+28], edx\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+60]\n"
	"imul edx, DWORD PTR [esp+28]\n"
	"add ecx, edx\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+64]\n"
	"imul edx, DWORD PTR [esp+28]\n"
	"add eax, edx\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+68]\n"
	"imul edx, DWORD PTR [esp+28]\n"
	"add DWORD PTR [_sw_world_blk_ctx+52], edx\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+72]\n"
	"imul edx, DWORD PTR [esp+28]\n"
	"add DWORD PTR [_sw_world_blk_ctx+56], edx\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+80]\n"
	"imul edx, DWORD PTR [esp+28]\n"
	"add ebp, edx\n"
	"mov edx, DWORD PTR [esp+28]\n"
	"add edx, edx\n"
	"lea edi, DWORD PTR [edi+edx]\n"
	"lea esi, DWORD PTR [esi+edx*2]\n"
	"mov edx, DWORD PTR [esp+28]\n"
	"add DWORD PTR [esp+36], edx\n"
	"sw_blk_light_check:\n"
	"mov edx, DWORD PTR [esp+16]\n"
	"dec edx\n"
	"mov DWORD PTR [esp+24], edx\n"                /* L-1 */
	"mov edx, DWORD PTR [_sw_world_blk_ctx+56]\n"  /* ilt */
	"shr edx, 20\n"
	"mov DWORD PTR [esp+28], edx\n"                /* ct0 */
	"mov edx, DWORD PTR [_sw_world_blk_ctx+52]\n"  /* ils */
	"shr edx, 20\n"
	"mov DWORD PTR [esp+44], edx\n"                /* cs0 */
	"mov edx, DWORD PTR [_sw_world_blk_ctx+72]\n"  /* ilt_step */
	"imul edx, DWORD PTR [esp+24]\n"
	"add edx, DWORD PTR [_sw_world_blk_ctx+56]\n"
	"shr edx, 20\n"
	"cmp edx, DWORD PTR [esp+28]\n"
	"jne sw_blk_slow_run\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+68]\n"  /* ils_step */
	"imul edx, DWORD PTR [esp+24]\n"
	"add edx, DWORD PTR [_sw_world_blk_ctx+52]\n"
	"shr edx, 20\n"
	"cmp edx, DWORD PTR [esp+44]\n"
	"jne sw_blk_slow_run\n"
	"mov edx, DWORD PTR [esp+28]\n"
	"imul edx, DWORD PTR [_sw_world_blk_ctx+32]\n"
	"add edx, DWORD PTR [esp+44]\n"                /* lidx0 */
	"cmp edx, DWORD PTR [_sw_world_blk_ctx+84]\n"
	"je sw_blk_paint\n"
	"mov DWORD PTR [_sw_world_blk_ctx+84], edx\n"
	"mov DWORD PTR [_sw_world_blk_ctx+44], ecx\n"  /* spill iu */
	"mov DWORD PTR [_sw_world_blk_ctx+48], eax\n"  /* spill it */
	"add edx, edx\n"
	"add edx, edx\n"
	"add edx, DWORD PTR [_sw_world_blk_ctx+12]\n"
	"mov edx, DWORD PTR [edx]\n"
	"push edx\n"
	"call _sw_world_shade_row\n"
	"add esp, 4\n"
	"mov ebx, eax\n"
	"mov DWORD PTR [_sw_world_blk_ctx+88], eax\n"
	"mov ecx, DWORD PTR [_sw_world_blk_ctx+44]\n"
	"mov eax, DWORD PTR [_sw_world_blk_ctx+48]\n"
	"sw_blk_paint:\n"
	"sw_blk_px_loop:\n"
	"mov edx, eax\n"
	"sar edx, 16\n"
	".byte 0x81, 0xe2\n"
	".Lsw_blk_patch_mask_h: .long 0x12345678\n"
	".byte 0x69, 0xd2\n"
	".Lsw_blk_patch_width: .long 0x12345678\n"
	"mov DWORD PTR [esp+44], edx\n"
	"mov edx, ecx\n"
	"sar edx, 16\n"
	".byte 0x81, 0xe2\n"
	".Lsw_blk_patch_mask_w: .long 0x12345678\n"
	"add edx, DWORD PTR [esp+44]\n"
	".byte 0x0f, 0xb6, 0x14, 0x15\n"
	".Lsw_blk_patch_pixels: .long 0x12345678\n"
	"movzx edx, WORD PTR [ebx+edx*2]\n"
	"mov WORD PTR [edi], dx\n"
	"mov DWORD PTR [esi], ebp\n"
	"add ecx, DWORD PTR [_sw_world_blk_ctx+60]\n"
	"add eax, DWORD PTR [_sw_world_blk_ctx+64]\n"
	"add ebp, DWORD PTR [_sw_world_blk_ctx+80]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [esp+16]\n"
	"jnz sw_blk_px_loop\n"
	"sw_blk_run_tail:\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+68]\n"
	"imul edx, DWORD PTR [esp+24]\n"
	"add edx, DWORD PTR [_sw_world_blk_ctx+68]\n"
	"add DWORD PTR [_sw_world_blk_ctx+52], edx\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+72]\n"
	"imul edx, DWORD PTR [esp+24]\n"
	"add edx, DWORD PTR [_sw_world_blk_ctx+72]\n"
	"add DWORD PTR [_sw_world_blk_ctx+56], edx\n"
	"sw_blk_run_common:\n"
	"mov edx, DWORD PTR [esp+24]\n"
	"inc edx\n"
	"add DWORD PTR [_sw_world_blk_ctx+92], edx\n"
	"add DWORD PTR [esp+36], edx\n"
	"cmp DWORD PTR [esp+8], 0\n"
	"jne sw_blk_run_loop\n"
	"sw_blk_trailing_gap:\n"
	"mov edx, DWORD PTR [esp+32]\n"
	"sub edx, DWORD PTR [esp+36]\n"
	"test edx, edx\n"
	"jz sw_blk_word_end\n"
	"mov DWORD PTR [esp+28], edx\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+60]\n"
	"imul edx, DWORD PTR [esp+28]\n"
	"add ecx, edx\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+64]\n"
	"imul edx, DWORD PTR [esp+28]\n"
	"add eax, edx\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+68]\n"
	"imul edx, DWORD PTR [esp+28]\n"
	"add DWORD PTR [_sw_world_blk_ctx+52], edx\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+72]\n"
	"imul edx, DWORD PTR [esp+28]\n"
	"add DWORD PTR [_sw_world_blk_ctx+56], edx\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+80]\n"
	"imul edx, DWORD PTR [esp+28]\n"
	"add ebp, edx\n"
	"mov edx, DWORD PTR [esp+28]\n"
	"add edx, edx\n"
	"lea edi, DWORD PTR [edi+edx]\n"
	"lea esi, DWORD PTR [esi+edx*2]\n"
	"sw_blk_word_end:\n"
	"mov edx, DWORD PTR [esp+32]\n"
	"sub DWORD PTR [esp+0], edx\n"
	"mov DWORD PTR [esp+4], 0\n"
	"add DWORD PTR [esp+20], 4\n"
	"mov DWORD PTR [esp+36], 0\n"
	"jmp sw_blk_word_loop\n"
	"sw_blk_slow_run:\n"
	"sw_blk_slow_px:\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+56]\n"
	"shr edx, 20\n"
	"imul edx, DWORD PTR [_sw_world_blk_ctx+32]\n"
	"mov DWORD PTR [esp+28], edx\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+52]\n"
	"shr edx, 20\n"
	"add edx, DWORD PTR [esp+28]\n"
	"cmp edx, DWORD PTR [_sw_world_blk_ctx+84]\n"
	"je sw_blk_slow_paint\n"
	"mov DWORD PTR [_sw_world_blk_ctx+84], edx\n"
	"mov DWORD PTR [_sw_world_blk_ctx+44], ecx\n"
	"mov DWORD PTR [_sw_world_blk_ctx+48], eax\n"
	"add edx, edx\n"
	"add edx, edx\n"
	"add edx, DWORD PTR [_sw_world_blk_ctx+12]\n"
	"mov edx, DWORD PTR [edx]\n"
	"push edx\n"
	"call _sw_world_shade_row\n"
	"add esp, 4\n"
	"mov ebx, eax\n"
	"mov DWORD PTR [_sw_world_blk_ctx+88], eax\n"
	"mov ecx, DWORD PTR [_sw_world_blk_ctx+44]\n"
	"mov eax, DWORD PTR [_sw_world_blk_ctx+48]\n"
	"sw_blk_slow_paint:\n"
	"mov edx, eax\n"
	"sar edx, 16\n"
	".byte 0x81, 0xe2\n"
	".Lsw_blkS_patch_mask_h: .long 0x12345678\n"
	".byte 0x69, 0xd2\n"
	".Lsw_blkS_patch_width: .long 0x12345678\n"
	"mov DWORD PTR [esp+44], edx\n"
	"mov edx, ecx\n"
	"sar edx, 16\n"
	".byte 0x81, 0xe2\n"
	".Lsw_blkS_patch_mask_w: .long 0x12345678\n"
	"add edx, DWORD PTR [esp+44]\n"
	".byte 0x0f, 0xb6, 0x14, 0x15\n"
	".Lsw_blkS_patch_pixels: .long 0x12345678\n"
	"movzx edx, WORD PTR [ebx+edx*2]\n"
	"mov WORD PTR [edi], dx\n"
	"mov DWORD PTR [esi], ebp\n"
	"add ecx, DWORD PTR [_sw_world_blk_ctx+60]\n"
	"add eax, DWORD PTR [_sw_world_blk_ctx+64]\n"
	"add ebp, DWORD PTR [_sw_world_blk_ctx+80]\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+68]\n"
	"add DWORD PTR [_sw_world_blk_ctx+52], edx\n"
	"mov edx, DWORD PTR [_sw_world_blk_ctx+72]\n"
	"add DWORD PTR [_sw_world_blk_ctx+56], edx\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [esp+16]\n"
	"jnz sw_blk_slow_px\n"
	"jmp sw_blk_run_common\n"
	"sw_blk_done:\n"
	"mov DWORD PTR [_sw_world_blk_ctx+44], ecx\n"
	"mov DWORD PTR [_sw_world_blk_ctx+48], eax\n"
	"mov DWORD PTR [_sw_world_blk_ctx+76], ebp\n"
	"add esp, 48\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".data\n"
	".align 4\n"
	".globl _sw_world_blk_patch_sites\n"
	"_sw_world_blk_patch_sites:\n"
	".long .Lsw_blk_patch_mask_h, .Lsw_blk_patch_width, .Lsw_blk_patch_mask_w, .Lsw_blk_patch_pixels\n"
	".long .Lsw_blkS_patch_mask_h, .Lsw_blkS_patch_width, .Lsw_blkS_patch_mask_w, .Lsw_blkS_patch_pixels\n"
	".text\n"
	".att_syntax prefix\n");

static void sw_world_patch_material(const uint16_t *pixels, const byte *src8,
	const int width, const int mask_w, const int mask_h)
{
	static const uint16_t *patched_pixels;
	static const byte *patched_src8;
	static int patched_width, patched_mask_w, patched_mask_h;
	if (patched_pixels == pixels && patched_src8 == src8 && patched_width == width &&
		patched_mask_w == mask_w && patched_mask_h == mask_h)
		return;
	*(volatile uint32_t *)sw_world_patch_sites[0] = (uint32_t)mask_h;
	*(volatile uint32_t *)sw_world_patch_sites[1] = (uint32_t)width;
	*(volatile uint32_t *)sw_world_patch_sites[2] = (uint32_t)mask_w;
	*(volatile uint32_t *)sw_world_patch_sites[3] = (uint32_t)(uintptr_t)pixels;
	*(volatile uint32_t *)sw_world_patch_sites[4] = (uint32_t)mask_h;
	*(volatile uint32_t *)sw_world_patch_sites[5] = (uint32_t)width;
	*(volatile uint32_t *)sw_world_patch_sites[6] = (uint32_t)mask_w;
	*(volatile uint32_t *)sw_world_patch_sites[7] = (uint32_t)(uintptr_t)src8;
	for (int lane = 0; lane < 2; ++lane)
	{
		*(volatile uint32_t *)sw_world_blk_patch_sites[lane * 4 + 0] = (uint32_t)mask_h;
		*(volatile uint32_t *)sw_world_blk_patch_sites[lane * 4 + 1] = (uint32_t)width;
		*(volatile uint32_t *)sw_world_blk_patch_sites[lane * 4 + 2] = (uint32_t)mask_w;
		*(volatile uint32_t *)sw_world_blk_patch_sites[lane * 4 + 3] = (uint32_t)(uintptr_t)src8;
	}
	patched_pixels = pixels;
	patched_src8 = src8;
	patched_width = width;
	patched_mask_w = mask_w;
	patched_mask_h = mask_h;
	__asm__ volatile("jmp 1f\n1:" ::: "memory");
}

/* Pre-lit RGB565 surface block kernel: walks the covermask (coalescing
 * uncovered words into one x4-unrolled run), steps 8.24 v and S.(32-S) u
 * with shld addressing (stride = 1<<S), zero per-pixel lighting or wrapping. */
typedef struct {
	uint16_t *fb;          /*  0 */
	uint32_t *zb;          /*  4 */
	uint32_t *cw;          /*  8 */
	int n;                 /* 12 */
	int x0_shift;          /* 16 */
	uint32_t iu;           /* 20 */
	uint32_t iv;           /* 24 */
	int iu_step;           /* 28 */
	int iv_step;           /* 32 */
	uint32_t ikey;         /* 36 */
	int ikey_step;         /* 40 */
	unsigned depth_writes; /* 44 */
} sw_world_surf_ctx_t;

typedef char sw_world_surf_ctx_size_check[sizeof(sw_world_surf_ctx_t) == 48 ? 1 : -1];
typedef char sw_world_surf_ctx_iu_check[offsetof(sw_world_surf_ctx_t, iu) == 20 ? 1 : -1];
typedef char sw_world_surf_ctx_key_check[offsetof(sw_world_surf_ctx_t, ikey) == 36 ? 1 : -1];
typedef char sw_world_surf_ctx_dw_check[offsetof(sw_world_surf_ctx_t, depth_writes) == 44 ? 1 : -1];

typedef struct {
	uint16_t *fb_row;      /*   0 */
	uint32_t *zb_row;      /*   4 */
	uint32_t *cw_row;      /*   8 */
	int rows;              /*  12 */
	int left_ix;           /*  16 */
	int left_istep;        /*  20 */
	int right_ix;          /*  24 */
	int right_istep;       /*  28 */
	float base_uz;         /*  32 */
	float base_vz;         /*  36 */
	float base_w;          /*  40 */
	float guz_x;           /*  44 */
	float gvz_x;           /*  48 */
	float gw_x;            /*  52 */
	float guz_y;           /*  56 */
	float gvz_y;           /*  60 */
	float gw_y;            /*  64 */
	int max_u_fp;          /*  68 */
	int max_v_fp;          /*  72 */
	int u_lshift;          /*  76 */
	int fb_stride;         /*  80 */
	int zb_stride;         /*  84 */
	int width_m1;          /*  88 */
	int row_idx;           /*  92 */
	unsigned total_writes; /*  96 */
	unsigned total_pixels; /* 100 */
	unsigned total_blocks; /* 104 */
	int bailed;            /* 108 */
} sw_world_surf_phase_ctx_t;

typedef char sw_wsp_ctx_size_check[sizeof(sw_world_surf_phase_ctx_t) == 112 ? 1 : -1];
typedef char sw_wsp_ctx_base_check[offsetof(sw_world_surf_phase_ctx_t, base_uz) == 32 ? 1 : -1];
typedef char sw_wsp_ctx_maxu_check[offsetof(sw_world_surf_phase_ctx_t, max_u_fp) == 68 ? 1 : -1];
typedef char sw_wsp_ctx_ridx_check[offsetof(sw_world_surf_phase_ctx_t, row_idx) == 92 ? 1 : -1];
typedef char sw_wsp_ctx_bail_check[offsetof(sw_world_surf_phase_ctx_t, bailed) == 108 ? 1 : -1];
typedef char sw_wsp_cover_stride_check[sizeof(sw_covermask[0]) == 80 ? 1 : -1];

static const float sw_depth_scale_f __attribute__((used)) = SW_DEPTH_SCALE;
static const uint32_t sw_inv_rcp30[129] __attribute__((used)) = {
	0u, 1073741824u, 536870912u, 357913941u, 268435456u, 214748364u, 178956970u, 153391689u,
	134217728u, 119304647u, 107374182u, 97612893u, 89478485u, 82595524u, 76695844u, 71582788u,
	67108864u, 63161283u, 59652323u, 56512727u, 53687091u, 51130563u, 48806446u, 46684427u,
	44739242u, 42949672u, 41297762u, 39768215u, 38347922u, 37025580u, 35791394u, 34636833u,
	33554432u, 32537631u, 31580641u, 30678337u, 29826161u, 29020049u, 28256363u, 27531841u,
	26843545u, 26188824u, 25565281u, 24970740u, 24403223u, 23860929u, 23342213u, 22845570u,
	22369621u, 21913098u, 21474836u, 21053761u, 20648881u, 20259279u, 19884107u, 19522578u,
	19173961u, 18837575u, 18512790u, 18199013u, 17895697u, 17602324u, 17318416u, 17043521u,
	16777216u, 16519104u, 16268815u, 16025997u, 15790320u, 15561475u, 15339168u, 15123124u,
	14913080u, 14708792u, 14510024u, 14316557u, 14128181u, 13944699u, 13765920u, 13591668u,
	13421772u, 13256071u, 13094412u, 12936648u, 12782640u, 12632256u, 12485370u, 12341860u,
	12201611u, 12064514u, 11930464u, 11799360u, 11671106u, 11545611u, 11422785u, 11302545u,
	11184810u, 11069503u, 10956549u, 10845877u, 10737418u, 10631107u, 10526880u, 10424677u,
	10324440u, 10226112u, 10129639u, 10034970u, 9942053u, 9850842u, 9761289u, 9673349u,
	9586980u, 9502140u, 9418787u, 9336885u, 9256395u, 9177280u, 9099506u, 9023040u,
	8947848u, 8873899u, 8801162u, 8729608u, 8659208u, 8589934u, 8521760u, 8454660u,
	8388608u,
};

static sw_world_surf_ctx_t sw_world_surf_ctx;
static sw_world_surf_phase_ctx_t sw_wsp_ctx;
extern void sw_world_paint_surf_block_pmmx(void);
extern void sw_world_paint_surf_empty_pmmx(void);
extern void sw_world_paint_surf_zrun_pmmx(void);
extern void sw_world_phase_surf_pmmx(void);
extern byte *sw_world_surf_shift_sites[16];
extern uint32_t *sw_world_surf_ptr_sites[16];

__asm__(
	".intel_syntax noprefix\n"
	".p2align 4\n"
	".globl _sw_world_paint_surf_block_pmmx\n"
	"_sw_world_paint_surf_block_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"sub esp, 40\n"
	"mov edi, DWORD PTR [_sw_world_surf_ctx+0]\n"   /* fb */
	"mov esi, DWORD PTR [_sw_world_surf_ctx+4]\n"   /* zb */
	"mov ecx, DWORD PTR [_sw_world_surf_ctx+20]\n"  /* iu */
	"mov eax, DWORD PTR [_sw_world_surf_ctx+24]\n"  /* iv */
	"mov ebp, DWORD PTR [_sw_world_surf_ctx+36]\n"  /* ikey */
	"mov edx, DWORD PTR [_sw_world_surf_ctx+12]\n"
	"mov DWORD PTR [esp+0], edx\n"                  /* n_cur */
	"mov edx, DWORD PTR [_sw_world_surf_ctx+16]\n"
	"mov DWORD PTR [esp+4], edx\n"                  /* wp */
	"mov edx, DWORD PTR [_sw_world_surf_ctx+8]\n"
	"mov DWORD PTR [esp+8], edx\n"                  /* cw */
	"sw_sf_word_loop:\n"
	"mov edx, DWORD PTR [esp+0]\n"
	"test edx, edx\n"
	"jz sw_sf_done\n"
	"mov ebx, 32\n"
	"sub ebx, DWORD PTR [esp+4]\n"                  /* 32 - wp */
	"cmp ebx, edx\n"
	"jle sw_sf_have_wlen\n"
	"mov ebx, edx\n"
	"sw_sf_have_wlen:\n"
	"mov DWORD PTR [esp+16], ebx\n"                 /* wlen */
	"add ebx, DWORD PTR [esp+4]\n"                  /* wp + wlen */
	"mov edx, DWORD PTR [esp+4]\n"
	"mov edx, DWORD PTR [_sw_lowmask_tab+edx*4]\n"
	"not edx\n"
	"and edx, DWORD PTR [_sw_lowmask_tab+ebx*4]\n"  /* valid */
	"mov ebx, DWORD PTR [esp+8]\n"                  /* cw */
	"mov ebx, DWORD PTR [ebx]\n"                    /* word */
	"test ebx, edx\n"                               /* (word & valid) == 0 ? */
	"jnz sw_sf_not_all_empty\n"
	/* Fast path: entire word is uncovered; mark it and coalesce following empty words. */
	"or ebx, edx\n"
	"mov edx, DWORD PTR [esp+8]\n"
	"mov DWORD PTR [edx], ebx\n"
	"add edx, 4\n"
	"mov DWORD PTR [esp+8], edx\n"                  /* cw++ */
	"mov edx, DWORD PTR [esp+16]\n"                 /* wlen */
	"mov DWORD PTR [esp+32], edx\n"                 /* total_L = wlen */
	"sub DWORD PTR [esp+0], edx\n"                  /* n_cur -= wlen */
	"mov DWORD PTR [esp+4], 0\n"                    /* wp = 0 */
	"sw_sf_coalesce:\n"
	"mov edx, DWORD PTR [esp+0]\n"
	"test edx, edx\n"
	"jz sw_sf_go_fast\n"
	"cmp edx, 32\n"
	"jl sw_sf_coalesce_part\n"
	"mov ebx, DWORD PTR [esp+8]\n"
	"cmp DWORD PTR [ebx], 0\n"
	"jne sw_sf_go_fast\n"
	"mov DWORD PTR [ebx], -1\n"
	"add ebx, 4\n"
	"mov DWORD PTR [esp+8], ebx\n"
	"add DWORD PTR [esp+32], 32\n"
	"sub DWORD PTR [esp+0], 32\n"
	"jmp sw_sf_coalesce\n"
	"sw_sf_coalesce_part:\n"
	"mov ebx, DWORD PTR [_sw_lowmask_tab+edx*4]\n"  /* valid2 */
	"mov edx, DWORD PTR [esp+8]\n"
	"test DWORD PTR [edx], ebx\n"
	"jnz sw_sf_go_fast\n"
	"or DWORD PTR [edx], ebx\n"
	"add edx, 4\n"
	"mov DWORD PTR [esp+8], edx\n"
	"mov edx, DWORD PTR [esp+0]\n"
	"add DWORD PTR [esp+32], edx\n"
	"mov DWORD PTR [esp+0], 0\n"
	"sw_sf_go_fast:\n"
	"mov edx, DWORD PTR [esp+32]\n"
	"mov DWORD PTR [esp+24], edx\n"                 /* run_len = total_L */
	"add DWORD PTR [_sw_world_surf_ctx+44], edx\n"
	"mov DWORD PTR [esp+36], 1\n"                   /* return_mode = fast */
	"jmp sw_sf_paint_run\n"
	/* Slow/mixed word: some or all bits already covered. */
	"sw_sf_not_all_empty:\n"
	"mov DWORD PTR [esp+28], ebx\n"                 /* save word */
	"or ebx, edx\n"
	"push edx\n"
	"mov edx, DWORD PTR [esp+12]\n"                 /* cw (shifted +4 by push!) */
	"mov DWORD PTR [edx], ebx\n"                    /* *cw = word | valid */
	"pop edx\n"                                     /* restore valid */
	"mov ebx, DWORD PTR [esp+28]\n"                 /* word */
	"not ebx\n"
	"and ebx, edx\n"                                /* em = (~word) & valid */
	"mov DWORD PTR [esp+12], ebx\n"
	"mov DWORD PTR [esp+20], 0\n"                   /* cur_off = 0 */
	"test ebx, ebx\n"
	"jz sw_sf_trailing_gap\n"
	"sw_sf_run_loop:\n"
	"mov edx, DWORD PTR [esp+12]\n"
	"bsf edx, edx\n"                                /* s */
	"mov DWORD PTR [esp+28], edx\n"
	"mov edx, DWORD PTR [esp+12]\n"
	"neg edx\n"
	"and edx, DWORD PTR [esp+12]\n"                 /* lo */
	"add DWORD PTR [esp+12], edx\n"                 /* em += lo */
	"jz sw_sf_run_len32\n"
	"bsf edx, DWORD PTR [esp+12]\n"
	"sub edx, DWORD PTR [esp+28]\n"                 /* L */
	"mov DWORD PTR [esp+32], edx\n"
	"mov DWORD PTR [esp+24], edx\n"
	"mov edx, DWORD PTR [esp+12]\n"
	"dec edx\n"
	"and DWORD PTR [esp+12], edx\n"                 /* em &= em-1 */
	"jmp sw_sf_run_gap\n"
	"sw_sf_run_len32:\n"
	"mov edx, 32\n"
	"sub edx, DWORD PTR [esp+28]\n"
	"mov DWORD PTR [esp+32], edx\n"
	"mov DWORD PTR [esp+24], edx\n"
	"sw_sf_run_gap:\n"
	"mov edx, DWORD PTR [esp+28]\n"                 /* s */
	"sub edx, DWORD PTR [esp+4]\n"                  /* -wp */
	"sub edx, DWORD PTR [esp+20]\n"                 /* -cur_off = gap */
	"test edx, edx\n"
	"jz sw_sf_go_mixed\n"
	"add DWORD PTR [esp+20], edx\n"                 /* cur_off += gap */
	"mov ebx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"imul ebx, edx\n"
	"add ecx, ebx\n"
	"mov ebx, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"imul ebx, edx\n"
	"add eax, ebx\n"
	"mov ebx, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"imul ebx, edx\n"
	"add ebp, ebx\n"
	"add edx, edx\n"
	"lea edi, DWORD PTR [edi+edx]\n"
	"lea esi, DWORD PTR [esi+edx*2]\n"
	"sw_sf_go_mixed:\n"
	"mov DWORD PTR [esp+36], 0\n"                   /* return_mode = mixed */
	/* Shared x4-unrolled + scalar-tail shld RGB565 surface painter. */
	"sw_sf_paint_run:\n"
	"sub DWORD PTR [esp+24], 4\n"
	"jl sw_sf_tail_entry\n"
	"sw_sf_px4_loop:\n"
	"mov edx, eax\n"
	"shr edx, 24\n"
	".byte 0x0f, 0xa4, 0xca\n"
	".Lsw_sf_sh0: .byte 0x08\n"
	".byte 0x66, 0x8b, 0x1c, 0x55\n"
	".Lsw_sf_ptr0: .long 0x12345678\n"
	"mov WORD PTR [edi+0], bx\n"
	"mov DWORD PTR [esi+0], ebp\n"
	"add ecx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"add eax, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"mov edx, eax\n"
	"shr edx, 24\n"
	".byte 0x0f, 0xa4, 0xca\n"
	".Lsw_sf_sh1: .byte 0x08\n"
	".byte 0x66, 0x8b, 0x1c, 0x55\n"
	".Lsw_sf_ptr1: .long 0x12345678\n"
	"mov WORD PTR [edi+2], bx\n"
	"mov DWORD PTR [esi+4], ebp\n"
	"add ecx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"add eax, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"mov edx, eax\n"
	"shr edx, 24\n"
	".byte 0x0f, 0xa4, 0xca\n"
	".Lsw_sf_sh2: .byte 0x08\n"
	".byte 0x66, 0x8b, 0x1c, 0x55\n"
	".Lsw_sf_ptr2: .long 0x12345678\n"
	"mov WORD PTR [edi+4], bx\n"
	"mov DWORD PTR [esi+8], ebp\n"
	"add ecx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"add eax, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"mov edx, eax\n"
	"shr edx, 24\n"
	".byte 0x0f, 0xa4, 0xca\n"
	".Lsw_sf_sh3: .byte 0x08\n"
	".byte 0x66, 0x8b, 0x1c, 0x55\n"
	".Lsw_sf_ptr3: .long 0x12345678\n"
	"mov WORD PTR [edi+6], bx\n"
	"mov DWORD PTR [esi+12], ebp\n"
	"add ecx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"add eax, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"add edi, 8\n"
	"add esi, 16\n"
	"sub DWORD PTR [esp+24], 4\n"
	"jge sw_sf_px4_loop\n"
	"sw_sf_tail_entry:\n"
	"add DWORD PTR [esp+24], 4\n"
	"jz sw_sf_paint_done\n"
	"sw_sf_tail_loop:\n"
	"mov edx, eax\n"
	"shr edx, 24\n"
	".byte 0x0f, 0xa4, 0xca\n"
	".Lsw_sf_sh4: .byte 0x08\n"
	".byte 0x66, 0x8b, 0x1c, 0x55\n"
	".Lsw_sf_ptr4: .long 0x12345678\n"
	"mov WORD PTR [edi], bx\n"
	"mov DWORD PTR [esi], ebp\n"
	"add ecx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"add eax, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [esp+24]\n"
	"jnz sw_sf_tail_loop\n"
	"sw_sf_paint_done:\n"
	"cmp DWORD PTR [esp+36], 0\n"
	"jne sw_sf_word_loop\n"
	"mov edx, DWORD PTR [esp+32]\n"                 /* L */
	"add DWORD PTR [_sw_world_surf_ctx+44], edx\n"
	"add DWORD PTR [esp+20], edx\n"                 /* cur_off += L */
	"cmp DWORD PTR [esp+12], 0\n"
	"jne sw_sf_run_loop\n"
	"sw_sf_trailing_gap:\n"
	"mov ebx, DWORD PTR [esp+16]\n"                 /* wlen */
	"sub DWORD PTR [esp+0], ebx\n"                  /* n_cur -= wlen */
	"jz sw_sf_done\n"                               /* last word: skip trailing gap! */
	"mov edx, ebx\n"
	"sub edx, DWORD PTR [esp+20]\n"                 /* gap = wlen - cur_off */
	"test edx, edx\n"
	"jz sw_sf_word_end\n"
	"mov ebx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"imul ebx, edx\n"
	"add ecx, ebx\n"
	"mov ebx, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"imul ebx, edx\n"
	"add eax, ebx\n"
	"mov ebx, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"imul ebx, edx\n"
	"add ebp, ebx\n"
	"add edx, edx\n"
	"lea edi, DWORD PTR [edi+edx]\n"
	"lea esi, DWORD PTR [esi+edx*2]\n"
	"sw_sf_word_end:\n"
	"mov DWORD PTR [esp+4], 0\n"
	"add DWORD PTR [esp+8], 4\n"
	"jmp sw_sf_word_loop\n"
	"sw_sf_done:\n"
	"add esp, 40\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".p2align 4\n"
	".globl _sw_world_paint_surf_zrun_pmmx\n"
	"_sw_world_paint_surf_zrun_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"mov edi, DWORD PTR [_sw_world_surf_ctx+0]\n"   /* fb */
	"mov esi, DWORD PTR [_sw_world_surf_ctx+4]\n"   /* zb */
	"mov ecx, DWORD PTR [_sw_world_surf_ctx+20]\n"  /* iu */
	"mov eax, DWORD PTR [_sw_world_surf_ctx+24]\n"  /* iv */
	"mov ebp, DWORD PTR [_sw_world_surf_ctx+36]\n"  /* ikey */
	"sw_sf_zloop:\n"
	"cmp ebp, DWORD PTR [esi]\n"
	"jb sw_sf_zskip\n"
	"mov edx, eax\n"
	"shr edx, 24\n"
	".byte 0x0f, 0xa4, 0xca\n"
	".Lsw_sf_sh5: .byte 0x08\n"
	".byte 0x66, 0x8b, 0x1c, 0x55\n"
	".Lsw_sf_ptr5: .long 0x12345678\n"
	"mov WORD PTR [edi], bx\n"
	"mov DWORD PTR [esi], ebp\n"
	"inc DWORD PTR [_sw_world_surf_ctx+44]\n"
	"sw_sf_zskip:\n"
	"add ecx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"add eax, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [_sw_world_surf_ctx+12]\n"
	"jnz sw_sf_zloop\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".p2align 4\n"
	".globl _sw_world_paint_surf_empty_pmmx\n"
	"_sw_world_paint_surf_empty_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"mov edi, DWORD PTR [_sw_world_surf_ctx+0]\n"
	"mov esi, DWORD PTR [_sw_world_surf_ctx+4]\n"
	"mov ecx, DWORD PTR [_sw_world_surf_ctx+20]\n"
	"mov eax, DWORD PTR [_sw_world_surf_ctx+24]\n"
	"mov ebp, DWORD PTR [_sw_world_surf_ctx+36]\n"
	"sub DWORD PTR [_sw_world_surf_ctx+12], 4\n"
	"jl sw_sfe_tail_entry\n"
	"sw_sfe_px4:\n"
	"mov edx, eax\n"
	"shr edx, 24\n"
	".byte 0x0f, 0xa4, 0xca\n"
	".Lsw_sf_sh6: .byte 0x08\n"
	".byte 0x66, 0x8b, 0x1c, 0x55\n"
	".Lsw_sf_ptr6: .long 0x12345678\n"
	"mov WORD PTR [edi+0], bx\n"
	"mov DWORD PTR [esi+0], ebp\n"
	"add ecx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"add eax, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"mov edx, eax\n"
	"shr edx, 24\n"
	".byte 0x0f, 0xa4, 0xca\n"
	".Lsw_sf_sh7: .byte 0x08\n"
	".byte 0x66, 0x8b, 0x1c, 0x55\n"
	".Lsw_sf_ptr7: .long 0x12345678\n"
	"mov WORD PTR [edi+2], bx\n"
	"mov DWORD PTR [esi+4], ebp\n"
	"add ecx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"add eax, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"mov edx, eax\n"
	"shr edx, 24\n"
	".byte 0x0f, 0xa4, 0xca\n"
	".Lsw_sf_sh8: .byte 0x08\n"
	".byte 0x66, 0x8b, 0x1c, 0x55\n"
	".Lsw_sf_ptr8: .long 0x12345678\n"
	"mov WORD PTR [edi+4], bx\n"
	"mov DWORD PTR [esi+8], ebp\n"
	"add ecx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"add eax, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"mov edx, eax\n"
	"shr edx, 24\n"
	".byte 0x0f, 0xa4, 0xca\n"
	".Lsw_sf_sh9: .byte 0x08\n"
	".byte 0x66, 0x8b, 0x1c, 0x55\n"
	".Lsw_sf_ptr9: .long 0x12345678\n"
	"mov WORD PTR [edi+6], bx\n"
	"mov DWORD PTR [esi+12], ebp\n"
	"add ecx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"add eax, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"add edi, 8\n"
	"add esi, 16\n"
	"sub DWORD PTR [_sw_world_surf_ctx+12], 4\n"
	"jge sw_sfe_px4\n"
	"sw_sfe_tail_entry:\n"
	"add DWORD PTR [_sw_world_surf_ctx+12], 4\n"
	"jz sw_sfe_done\n"
	"sw_sfe_tail:\n"
	"mov edx, eax\n"
	"shr edx, 24\n"
	".byte 0x0f, 0xa4, 0xca\n"
	".Lsw_sf_sh10: .byte 0x08\n"
	".byte 0x66, 0x8b, 0x1c, 0x55\n"
	".Lsw_sf_ptr10: .long 0x12345678\n"
	"mov WORD PTR [edi], bx\n"
	"mov DWORD PTR [esi], ebp\n"
	"add ecx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"add eax, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [_sw_world_surf_ctx+12]\n"
	"jnz sw_sfe_tail\n"
	"sw_sfe_done:\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".p2align 4\n"
	".globl _sw_world_phase_surf_pmmx\n"
	"_sw_world_phase_surf_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"sub esp, 64\n"
	"sw_wsp_row:\n"
	"mov eax, DWORD PTR [_sw_wsp_ctx+16]\n"
	"mov edx, DWORD PTR [_sw_wsp_ctx+24]\n"
	"mov ecx, eax\n"
	"add ecx, DWORD PTR [_sw_wsp_ctx+20]\n"
	"mov DWORD PTR [_sw_wsp_ctx+16], ecx\n"
	"mov ecx, edx\n"
	"add ecx, DWORD PTR [_sw_wsp_ctx+28]\n"
	"mov DWORD PTR [_sw_wsp_ctx+24], ecx\n"
	"cmp eax, edx\n"
	"jle sw_wsp_ordered\n"
	"xchg eax, edx\n"
	"sw_wsp_ordered:\n"
	"add eax, 0x7FFF\n"
	"sar eax, 16\n"
	"test eax, eax\n"
	"jns sw_wsp_xa_ge0\n"
	"xor eax, eax\n"
	"sw_wsp_xa_ge0:\n"
	"mov ecx, DWORD PTR [_sw_wsp_ctx+88]\n"
	"cmp eax, ecx\n"
	"jle sw_wsp_xa_ok\n"
	"mov eax, ecx\n"
	"sw_wsp_xa_ok:\n"
	"add edx, 0x7FFF\n"
	"sar edx, 16\n"
	"dec edx\n"
	"test edx, edx\n"
	"jns sw_wsp_xb_ge0\n"
	"xor edx, edx\n"
	"sw_wsp_xb_ge0:\n"
	"cmp edx, ecx\n"
	"jle sw_wsp_xb_ok\n"
	"mov edx, ecx\n"
	"sw_wsp_xb_ok:\n"
	"sub edx, eax\n"
	"jl sw_wsp_next_row\n"
	"inc edx\n"
	"mov DWORD PTR [esp+0], eax\n"
	"mov DWORD PTR [esp+8], edx\n"
	"add DWORD PTR [_sw_wsp_ctx+100], edx\n"
	"lea ecx, [eax+edx-1]\n"
	"mov esi, DWORD PTR [_sw_wsp_ctx+8]\n"
	"mov ebx, eax\n"
	"shr ebx, 5\n"
	"mov edi, ecx\n"
	"shr edi, 5\n"
	"and eax, 31\n"
	"and ecx, 31\n"
	"mov ebp, DWORD PTR [_sw_lowmask_tab+eax*4]\n"
	"not ebp\n"
	"mov ecx, DWORD PTR [_sw_lowmask_tab+ecx*4+4]\n"
	"cmp ebx, edi\n"
	"jne sw_wsp_multi_word\n"
	"and ebp, ecx\n"
	"mov eax, DWORD PTR [esi+ebx*4]\n"
	"mov edx, eax\n"
	"and edx, ebp\n"
	"cmp edx, ebp\n"
	"je sw_wsp_next_row\n"
	"test edx, edx\n"
	"jnz sw_wsp_row_mixed\n"
	"or eax, ebp\n"
	"mov DWORD PTR [esi+ebx*4], eax\n"
	"mov DWORD PTR [esp+12], 1\n"
	"jmp sw_wsp_visible_row\n"
	"sw_wsp_multi_word:\n"
	"mov eax, DWORD PTR [esi+ebx*4]\n"
	"and eax, ebp\n"
	"mov edx, DWORD PTR [esi+edi*4]\n"
	"and edx, ecx\n"
	"cmp eax, ebp\n"
	"jne sw_wsp_mw_chk_empty\n"
	"cmp edx, ecx\n"
	"jne sw_wsp_row_mixed\n"
	"lea eax, [ebx+1]\n"
	"sw_wsp_mw_cov_loop:\n"
	"cmp eax, edi\n"
	"jge sw_wsp_next_row\n"
	"cmp DWORD PTR [esi+eax*4], -1\n"
	"jne sw_wsp_row_mixed\n"
	"inc eax\n"
	"jmp sw_wsp_mw_cov_loop\n"
	"sw_wsp_mw_chk_empty:\n"
	"or eax, edx\n"
	"jnz sw_wsp_row_mixed\n"
	"lea eax, [ebx+1]\n"
	"sw_wsp_mw_emp_loop:\n"
	"cmp eax, edi\n"
	"jge sw_wsp_mw_mark_empty\n"
	"cmp DWORD PTR [esi+eax*4], 0\n"
	"jne sw_wsp_row_mixed\n"
	"inc eax\n"
	"jmp sw_wsp_mw_emp_loop\n"
	"sw_wsp_mw_mark_empty:\n"
	"or DWORD PTR [esi+ebx*4], ebp\n"
	"or DWORD PTR [esi+edi*4], ecx\n"
	"lea eax, [ebx+1]\n"
	"sw_wsp_mw_fill_loop:\n"
	"cmp eax, edi\n"
	"jge sw_wsp_mw_empty_done\n"
	"mov DWORD PTR [esi+eax*4], -1\n"
	"inc eax\n"
	"jmp sw_wsp_mw_fill_loop\n"
	"sw_wsp_mw_empty_done:\n"
	"mov DWORD PTR [esp+12], 1\n"
	"jmp sw_wsp_visible_row\n"
	"sw_wsp_row_mixed:\n"
	"mov DWORD PTR [esp+12], 0\n"
	"sw_wsp_visible_row:\n"
	"fild DWORD PTR [_sw_wsp_ctx+92]\n"
	"fld st(0)\n"
	"fmul DWORD PTR [_sw_wsp_ctx+64]\n"
	"fadd DWORD PTR [_sw_wsp_ctx+40]\n"
	"fstp DWORD PTR [esp+52]\n"
	"fld st(0)\n"
	"fmul DWORD PTR [_sw_wsp_ctx+56]\n"
	"fadd DWORD PTR [_sw_wsp_ctx+32]\n"
	"fstp DWORD PTR [esp+44]\n"
	"fmul DWORD PTR [_sw_wsp_ctx+60]\n"
	"fadd DWORD PTR [_sw_wsp_ctx+36]\n"
	"fstp DWORD PTR [esp+48]\n"
	"cmp DWORD PTR [_sw_wsp_ctx+52], 0\n"
	"jne sw_wsp_blk_loop\n"
	"mov eax, DWORD PTR [esp+52]\n"
	"sub eax, 0x2B8CBCCC\n"
	"cmp eax, 0x13F33CA6\n"
	"ja sw_wsp_blk_loop\n"
	"fld1\n"
	"fdiv DWORD PTR [esp+52]\n"
	"mov eax, DWORD PTR [esp+0]\n"
	"mov edi, DWORD PTR [_sw_wsp_ctx+0]\n"
	"lea edi, [edi+eax*2]\n"
	"mov esi, DWORD PTR [_sw_wsp_ctx+4]\n"
	"lea esi, [esi+eax*4]\n"
	"mov eax, DWORD PTR [esp+8]\n"
	"mov DWORD PTR [esp+4], eax\n"
	"mov DWORD PTR [esp+56], eax\n"
	"fld DWORD PTR [esp+52]\n"
	"fmul DWORD PTR [_sw_depth_scale_f]\n"
	"fistp DWORD PTR [esp+40]\n"
	"fld DWORD PTR [_sw_wsp_ctx+44]\n"
	"fmul st(0), st(1)\n"
	"fistp DWORD PTR [esp+32]\n"
	"fld DWORD PTR [_sw_wsp_ctx+48]\n"
	"fmul st(0), st(1)\n"
	"fistp DWORD PTR [esp+36]\n"
	"fild DWORD PTR [esp+0]\n"
	"fld st(0)\n"
	"fmul DWORD PTR [_sw_wsp_ctx+44]\n"
	"fadd DWORD PTR [esp+44]\n"
	"fmul st(0), st(2)\n"
	"fistp DWORD PTR [esp+24]\n"
	"fmul DWORD PTR [_sw_wsp_ctx+48]\n"
	"fadd DWORD PTR [esp+48]\n"
	"fmulp st(1), st(0)\n"
	"fistp DWORD PTR [esp+28]\n"
	"mov ecx, DWORD PTR [_sw_wsp_ctx+68]\n"
	"mov eax, DWORD PTR [esp+24]\n"
	"cmp eax, ecx\n"
	"ja sw_wsp_blk_loop\n"
	"mov ebx, DWORD PTR [esp+56]\n"
	"dec ebx\n"
	"mov edx, DWORD PTR [esp+32]\n"
	"imul edx, ebx\n"
	"add edx, eax\n"
	"cmp edx, ecx\n"
	"ja sw_wsp_blk_loop\n"
	"mov ecx, DWORD PTR [_sw_wsp_ctx+72]\n"
	"mov eax, DWORD PTR [esp+28]\n"
	"cmp eax, ecx\n"
	"ja sw_wsp_blk_loop\n"
	"mov edx, DWORD PTR [esp+36]\n"
	"imul edx, ebx\n"
	"add edx, eax\n"
	"cmp edx, ecx\n"
	"ja sw_wsp_blk_loop\n"
	"mov DWORD PTR [esp+8], 0\n"
	"inc DWORD PTR [_sw_wsp_ctx+104]\n"
	"mov ecx, DWORD PTR [_sw_wsp_ctx+76]\n"
	"mov edx, DWORD PTR [esp+32]\n"
	"shl edx, cl\n"
	"mov DWORD PTR [_sw_world_surf_ctx+28], edx\n"
	"mov edx, DWORD PTR [esp+24]\n"
	"shl edx, cl\n"
	"mov DWORD PTR [esp+24], edx\n"
	"mov edx, DWORD PTR [esp+36]\n"
	"shl edx, 8\n"
	"mov DWORD PTR [_sw_world_surf_ctx+32], edx\n"
	"shl eax, 8\n"
	"jmp sw_wsp_paint_ready\n"
	"sw_wsp_blk_loop:\n"
	"mov eax, DWORD PTR [esp+8]\n"
	"cmp eax, 1\n"
	"je sw_wsp_blk1\n"
	"cmp eax, 128\n"
	"jle sw_wsp_blk_le128\n"
	"mov eax, 128\n"
	"sw_wsp_blk_le128:\n"
	"mov DWORD PTR [esp+4], eax\n"
	"mov DWORD PTR [esp+56], eax\n"
	"add eax, DWORD PTR [esp+0]\n"
	"mov DWORD PTR [esp+60], eax\n"
	"fild DWORD PTR [esp+0]\n"
	"fmul DWORD PTR [_sw_wsp_ctx+52]\n"
	"fadd DWORD PTR [esp+52]\n"
	"fst DWORD PTR [esp+16]\n"
	"fild DWORD PTR [esp+60]\n"
	"fmul DWORD PTR [_sw_wsp_ctx+52]\n"
	"fadd DWORD PTR [esp+52]\n"
	"fst DWORD PTR [esp+20]\n"
	"fmul st(0), st(1)\n"
	"fstp DWORD PTR [esp+24]\n"
	"mov eax, DWORD PTR [esp+16]\n"
	"sub eax, 0x2B8CBCCC\n"
	"cmp eax, 0x13F33CA6\n"
	"ja sw_wsp_w_special\n"
	"mov eax, DWORD PTR [esp+20]\n"
	"sub eax, 0x2B8CBCCC\n"
	"cmp eax, 0x13F33CA6\n"
	"ja sw_wsp_w_special\n"
	"fld1\n"
	"fdiv DWORD PTR [esp+24]\n"
	"inc DWORD PTR [_sw_wsp_ctx+104]\n"
	"mov eax, DWORD PTR [esp+0]\n"
	"mov edi, DWORD PTR [_sw_wsp_ctx+0]\n"
	"lea edi, [edi+eax*2]\n"
	"mov esi, DWORD PTR [_sw_wsp_ctx+4]\n"
	"lea esi, [esi+eax*4]\n"
	"mov eax, DWORD PTR [esp+56]\n"
	"sub DWORD PTR [esp+8], eax\n"
	"mov ebx, DWORD PTR [_sw_inv_rcp30+eax*4]\n"
	"fld st(1)\n"
	"fmul DWORD PTR [_sw_depth_scale_f]\n"
	"fistp DWORD PTR [esp+40]\n"
	"fxch st(1)\n"
	"fmul st(0), st(1)\n"
	"fxch st(1)\n"
	"fmul DWORD PTR [esp+20]\n"
	"sw_wsp_have_iz:\n"
	"fild DWORD PTR [esp+0]\n"
	"fld st(0)\n"
	"fmul DWORD PTR [_sw_wsp_ctx+44]\n"
	"fadd DWORD PTR [esp+44]\n"
	"fmul st(0), st(2)\n"
	"fistp DWORD PTR [esp+24]\n"
	"fmul DWORD PTR [_sw_wsp_ctx+48]\n"
	"fadd DWORD PTR [esp+48]\n"
	"fmulp st(1), st(0)\n"
	"fistp DWORD PTR [esp+28]\n"
	"fild DWORD PTR [esp+60]\n"
	"fld st(0)\n"
	"fmul DWORD PTR [_sw_wsp_ctx+44]\n"
	"fadd DWORD PTR [esp+44]\n"
	"fmul st(0), st(2)\n"
	"fistp DWORD PTR [esp+32]\n"
	"fmul DWORD PTR [_sw_wsp_ctx+48]\n"
	"fadd DWORD PTR [esp+48]\n"
	"fmulp st(1), st(0)\n"
	"fistp DWORD PTR [esp+36]\n"
	"mov ecx, DWORD PTR [_sw_wsp_ctx+68]\n"
	"mov eax, DWORD PTR [esp+24]\n"
	"cmp eax, 128\n"
	"jge sw_wsp_iu0_lo\n"
	"mov eax, 128\n"
	"sw_wsp_iu0_lo:\n"
	"cmp eax, ecx\n"
	"jle sw_wsp_iu0_hi\n"
	"mov eax, ecx\n"
	"sw_wsp_iu0_hi:\n"
	"mov DWORD PTR [esp+24], eax\n"
	"mov edx, DWORD PTR [esp+32]\n"
	"cmp edx, 128\n"
	"jge sw_wsp_iu1_lo\n"
	"mov edx, 128\n"
	"sw_wsp_iu1_lo:\n"
	"cmp edx, ecx\n"
	"jle sw_wsp_iu1_hi\n"
	"mov edx, ecx\n"
	"sw_wsp_iu1_hi:\n"
	"sub edx, eax\n"
	"mov eax, edx\n"
	"imul ebx\n"
	"shld edx, eax, 2\n"
	"mov ecx, DWORD PTR [_sw_wsp_ctx+76]\n"
	"shl edx, cl\n"
	"mov DWORD PTR [_sw_world_surf_ctx+28], edx\n"
	"mov eax, DWORD PTR [esp+24]\n"
	"shl eax, cl\n"
	"mov DWORD PTR [esp+24], eax\n"
	"mov ecx, DWORD PTR [_sw_wsp_ctx+72]\n"
	"mov eax, DWORD PTR [esp+28]\n"
	"cmp eax, 128\n"
	"jge sw_wsp_iv0_lo\n"
	"mov eax, 128\n"
	"sw_wsp_iv0_lo:\n"
	"cmp eax, ecx\n"
	"jle sw_wsp_iv0_hi\n"
	"mov eax, ecx\n"
	"sw_wsp_iv0_hi:\n"
	"mov DWORD PTR [esp+28], eax\n"
	"mov edx, DWORD PTR [esp+36]\n"
	"cmp edx, 128\n"
	"jge sw_wsp_iv1_lo\n"
	"mov edx, 128\n"
	"sw_wsp_iv1_lo:\n"
	"cmp edx, ecx\n"
	"jle sw_wsp_iv1_hi\n"
	"mov edx, ecx\n"
	"sw_wsp_iv1_hi:\n"
	"sub edx, eax\n"
	"mov eax, edx\n"
	"imul ebx\n"
	"shld edx, eax, 2\n"
	"shl edx, 8\n"
	"mov DWORD PTR [_sw_world_surf_ctx+32], edx\n"
	"mov eax, DWORD PTR [esp+28]\n"
	"shl eax, 8\n"
	"sw_wsp_paint_ready:\n"
	"cmp DWORD PTR [esp+12], 0\n"
	"jz sw_wsp_blk_mixed\n"
	"mov ecx, DWORD PTR [esp+24]\n"
	"mov ebp, DWORD PTR [esp+40]\n"
	"mov edx, DWORD PTR [esp+56]\n"
	"add DWORD PTR [_sw_wsp_ctx+96], edx\n"
	"sub DWORD PTR [esp+4], 4\n"
	"jl sw_wsp_tail_entry\n"
	"sw_wsp_px4:\n"
	"mov edx, eax\n"
	"shr edx, 24\n"
	".byte 0x0f, 0xa4, 0xca\n"
	".Lsw_sf_sh11: .byte 0x08\n"
	".byte 0x66, 0x8b, 0x1c, 0x55\n"
	".Lsw_sf_ptr11: .long 0x12345678\n"
	"mov WORD PTR [edi+0], bx\n"
	"mov DWORD PTR [esi+0], ebp\n"
	"add ecx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"add eax, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"mov edx, eax\n"
	"shr edx, 24\n"
	".byte 0x0f, 0xa4, 0xca\n"
	".Lsw_sf_sh12: .byte 0x08\n"
	".byte 0x66, 0x8b, 0x1c, 0x55\n"
	".Lsw_sf_ptr12: .long 0x12345678\n"
	"mov WORD PTR [edi+2], bx\n"
	"mov DWORD PTR [esi+4], ebp\n"
	"add ecx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"add eax, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"mov edx, eax\n"
	"shr edx, 24\n"
	".byte 0x0f, 0xa4, 0xca\n"
	".Lsw_sf_sh13: .byte 0x08\n"
	".byte 0x66, 0x8b, 0x1c, 0x55\n"
	".Lsw_sf_ptr13: .long 0x12345678\n"
	"mov WORD PTR [edi+4], bx\n"
	"mov DWORD PTR [esi+8], ebp\n"
	"add ecx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"add eax, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"mov edx, eax\n"
	"shr edx, 24\n"
	".byte 0x0f, 0xa4, 0xca\n"
	".Lsw_sf_sh14: .byte 0x08\n"
	".byte 0x66, 0x8b, 0x1c, 0x55\n"
	".Lsw_sf_ptr14: .long 0x12345678\n"
	"mov WORD PTR [edi+6], bx\n"
	"mov DWORD PTR [esi+12], ebp\n"
	"add ecx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"add eax, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"add edi, 8\n"
	"add esi, 16\n"
	"sub DWORD PTR [esp+4], 4\n"
	"jge sw_wsp_px4\n"
	"sw_wsp_tail_entry:\n"
	"add DWORD PTR [esp+4], 4\n"
	"jz sw_wsp_blk_done\n"
	"sw_wsp_tail:\n"
	"mov edx, eax\n"
	"shr edx, 24\n"
	".byte 0x0f, 0xa4, 0xca\n"
	".Lsw_sf_sh15: .byte 0x08\n"
	".byte 0x66, 0x8b, 0x1c, 0x55\n"
	".Lsw_sf_ptr15: .long 0x12345678\n"
	"mov WORD PTR [edi], bx\n"
	"mov DWORD PTR [esi], ebp\n"
	"add ecx, DWORD PTR [_sw_world_surf_ctx+28]\n"
	"add eax, DWORD PTR [_sw_world_surf_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_world_surf_ctx+40]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [esp+4]\n"
	"jnz sw_wsp_tail\n"
	"jmp sw_wsp_blk_done\n"
	"sw_wsp_blk_mixed:\n"
	"mov DWORD PTR [_sw_world_surf_ctx+0], edi\n"
	"mov DWORD PTR [_sw_world_surf_ctx+4], esi\n"
	"mov edx, DWORD PTR [esp+0]\n"
	"mov ebx, edx\n"
	"shr ebx, 5\n"
	"mov esi, DWORD PTR [_sw_wsp_ctx+8]\n"
	"lea esi, [esi+ebx*4]\n"
	"mov DWORD PTR [_sw_world_surf_ctx+8], esi\n"
	"mov ebx, DWORD PTR [esp+56]\n"
	"mov DWORD PTR [_sw_world_surf_ctx+12], ebx\n"
	"and edx, 31\n"
	"mov DWORD PTR [_sw_world_surf_ctx+16], edx\n"
	"mov ecx, DWORD PTR [esp+24]\n"
	"mov DWORD PTR [_sw_world_surf_ctx+20], ecx\n"
	"mov DWORD PTR [_sw_world_surf_ctx+24], eax\n"
	"mov ebp, DWORD PTR [esp+40]\n"
	"mov DWORD PTR [_sw_world_surf_ctx+36], ebp\n"
	"mov DWORD PTR [_sw_world_surf_ctx+44], 0\n"
	"call _sw_world_paint_surf_block_pmmx\n"
	"mov eax, DWORD PTR [_sw_world_surf_ctx+44]\n"
	"add DWORD PTR [_sw_wsp_ctx+96], eax\n"
	"sw_wsp_blk_done:\n"
	"cmp DWORD PTR [esp+8], 0\n"
	"jz sw_wsp_next_row\n"
	"mov eax, DWORD PTR [esp+56]\n"
	"add DWORD PTR [esp+0], eax\n"
	"jmp sw_wsp_blk_loop\n"
	"sw_wsp_w_special:\n"
	"fstp st(0)\n"
	"mov eax, DWORD PTR [esp+16]\n"
	"test eax, eax\n"
	"jle sw_wsp_bail_w0\n"
	"mov edx, DWORD PTR [esp+20]\n"
	"cmp edx, 0x1E3CE508\n"
	"jge sw_wsp_ws_w1ok\n"
	"mov DWORD PTR [esp+20], 0x1E3CE508\n"
	"sw_wsp_ws_w1ok:\n"
	"cmp eax, 0x3F800000\n"
	"jae sw_wsp_ws_keymax\n"
	"fld DWORD PTR [esp+16]\n"
	"fmul DWORD PTR [_sw_depth_scale_f]\n"
	"fistp DWORD PTR [esp+40]\n"
	"jmp sw_wsp_ws_iz\n"
	"sw_wsp_ws_keymax:\n"
	"mov DWORD PTR [esp+40], 2147480000\n"
	"sw_wsp_ws_iz:\n"
	"fld1\n"
	"fdiv DWORD PTR [esp+20]\n"
	"fld1\n"
	"fdiv DWORD PTR [esp+16]\n"
	"inc DWORD PTR [_sw_wsp_ctx+104]\n"
	"mov eax, DWORD PTR [esp+0]\n"
	"mov edi, DWORD PTR [_sw_wsp_ctx+0]\n"
	"lea edi, [edi+eax*2]\n"
	"mov esi, DWORD PTR [_sw_wsp_ctx+4]\n"
	"lea esi, [esi+eax*4]\n"
	"mov eax, DWORD PTR [esp+56]\n"
	"sub DWORD PTR [esp+8], eax\n"
	"mov ebx, DWORD PTR [_sw_inv_rcp30+eax*4]\n"
	"jmp sw_wsp_have_iz\n"
	"sw_wsp_bail_w0:\n"
	"mov DWORD PTR [_sw_wsp_ctx+108], 1\n"
	"jmp sw_wsp_done\n"
	"sw_wsp_blk1:\n"
	"mov DWORD PTR [esp+4], 1\n"
	"mov DWORD PTR [esp+56], 1\n"
	"fild DWORD PTR [esp+0]\n"
	"fmul DWORD PTR [_sw_wsp_ctx+52]\n"
	"fadd DWORD PTR [esp+52]\n"
	"fst DWORD PTR [esp+16]\n"
	"mov eax, DWORD PTR [esp+16]\n"
	"sub eax, 0x2B8CBCCC\n"
	"cmp eax, 0x13F33CA6\n"
	"ja sw_wsp_blk1_fallback\n"
	"fld1\n"
	"fdiv DWORD PTR [esp+16]\n"
	"inc DWORD PTR [_sw_wsp_ctx+104]\n"
	"mov eax, DWORD PTR [esp+0]\n"
	"mov edi, DWORD PTR [_sw_wsp_ctx+0]\n"
	"lea edi, [edi+eax*2]\n"
	"mov esi, DWORD PTR [_sw_wsp_ctx+4]\n"
	"lea esi, [esi+eax*4]\n"
	"mov DWORD PTR [esp+8], 0\n"
	"fxch st(1)\n"
	"fmul DWORD PTR [_sw_depth_scale_f]\n"
	"fistp DWORD PTR [esp+40]\n"
	"fild DWORD PTR [esp+0]\n"
	"fld st(0)\n"
	"fmul DWORD PTR [_sw_wsp_ctx+44]\n"
	"fadd DWORD PTR [esp+44]\n"
	"fmul st(0), st(2)\n"
	"fistp DWORD PTR [esp+24]\n"
	"fmul DWORD PTR [_sw_wsp_ctx+48]\n"
	"fadd DWORD PTR [esp+48]\n"
	"fmulp st(1), st(0)\n"
	"fistp DWORD PTR [esp+28]\n"
	"mov ecx, DWORD PTR [_sw_wsp_ctx+68]\n"
	"mov eax, DWORD PTR [esp+24]\n"
	"cmp eax, 128\n"
	"jge sw_wsp_b1_u0\n"
	"mov eax, 128\n"
	"sw_wsp_b1_u0:\n"
	"cmp eax, ecx\n"
	"jle sw_wsp_b1_u1\n"
	"mov eax, ecx\n"
	"sw_wsp_b1_u1:\n"
	"mov ecx, DWORD PTR [_sw_wsp_ctx+76]\n"
	"shl eax, cl\n"
	"mov DWORD PTR [esp+24], eax\n"
	"mov ecx, DWORD PTR [_sw_wsp_ctx+72]\n"
	"mov eax, DWORD PTR [esp+28]\n"
	"cmp eax, 128\n"
	"jge sw_wsp_b1_v0\n"
	"mov eax, 128\n"
	"sw_wsp_b1_v0:\n"
	"cmp eax, ecx\n"
	"jle sw_wsp_b1_v1\n"
	"mov eax, ecx\n"
	"sw_wsp_b1_v1:\n"
	"shl eax, 8\n"
	"jmp sw_wsp_paint_ready\n"
	"sw_wsp_blk1_fallback:\n"
	"fstp st(0)\n"
	"mov eax, 1\n"
	"jmp sw_wsp_blk_le128\n"
	"sw_wsp_next_row:\n"
	"mov eax, DWORD PTR [_sw_wsp_ctx+80]\n"
	"add DWORD PTR [_sw_wsp_ctx+0], eax\n"
	"mov eax, DWORD PTR [_sw_wsp_ctx+84]\n"
	"add DWORD PTR [_sw_wsp_ctx+4], eax\n"
	"add DWORD PTR [_sw_wsp_ctx+8], 80\n"
	"inc DWORD PTR [_sw_wsp_ctx+92]\n"
	"dec DWORD PTR [_sw_wsp_ctx+12]\n"
	"jnz sw_wsp_row\n"
	"sw_wsp_done:\n"
	"add esp, 64\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".data\n"
	".p2align 2\n"
	".globl _sw_world_surf_shift_sites\n"
	"_sw_world_surf_shift_sites:\n"
	".long .Lsw_sf_sh0, .Lsw_sf_sh1, .Lsw_sf_sh2, .Lsw_sf_sh3, .Lsw_sf_sh4, .Lsw_sf_sh5\n"
	".long .Lsw_sf_sh6, .Lsw_sf_sh7, .Lsw_sf_sh8, .Lsw_sf_sh9, .Lsw_sf_sh10\n"
	".long .Lsw_sf_sh11, .Lsw_sf_sh12, .Lsw_sf_sh13, .Lsw_sf_sh14, .Lsw_sf_sh15\n"
	".globl _sw_world_surf_ptr_sites\n"
	"_sw_world_surf_ptr_sites:\n"
	".long .Lsw_sf_ptr0, .Lsw_sf_ptr1, .Lsw_sf_ptr2, .Lsw_sf_ptr3, .Lsw_sf_ptr4, .Lsw_sf_ptr5\n"
	".long .Lsw_sf_ptr6, .Lsw_sf_ptr7, .Lsw_sf_ptr8, .Lsw_sf_ptr9, .Lsw_sf_ptr10\n"
	".long .Lsw_sf_ptr11, .Lsw_sf_ptr12, .Lsw_sf_ptr13, .Lsw_sf_ptr14, .Lsw_sf_ptr15\n"
	".text\n"
	".att_syntax prefix\n");

static void sw_world_patch_surface(const uint16_t *pixels, const byte stride_shift)
{
	static const uint16_t *patched_surf;
	static byte patched_shift;
	if (patched_surf == pixels && patched_shift == stride_shift)
		return;
	for (int i = 0; i < 16; ++i)
	{
		*(volatile byte *)sw_world_surf_shift_sites[i] = stride_shift;
		*(volatile uint32_t *)sw_world_surf_ptr_sites[i] = (uint32_t)(uintptr_t)pixels;
	}
	patched_surf = pixels;
	patched_shift = stride_shift;
	__asm__ volatile("jmp 1f\n1:" ::: "memory");
}

static int sw_cover_first_open;
static int sw_cover_last_open;
static qboolean sw_world_all_pow2;

static qboolean sw_cover_row_full(const int y)
{
	const uint32_t *const row = sw_covermask[y];
	const int full_words = sw_width >> 5;
	for (int w = 0; w < full_words; ++w)
		if (row[w] != 0xFFFFFFFFu)
			return false;
	const int rem = sw_width & 31;
	if (rem != 0)
	{
		const uint32_t mask = sw_lowmask_tab[rem];
		if ((row[full_words] & mask) != mask)
			return false;
	}
	return true;
}

static void sw_cover_advance_open(void)
{
	while (sw_cover_first_open <= sw_cover_last_open && sw_cover_row_full(sw_cover_first_open))
		++sw_cover_first_open;
	while (sw_cover_last_open >= sw_cover_first_open && sw_cover_row_full(sw_cover_last_open))
		--sw_cover_last_open;
}

static void sw_clear_uncovered_depth(void)
{
	if (sw_cover_first_open > sw_cover_last_open)
		return;
	const int words_per_row = (sw_width + 31) >> 5;
	for (int y = sw_cover_first_open; y <= sw_cover_last_open; ++y)
	{
		const uint32_t *const cw = sw_covermask[y];
		uint32_t *const zrow = sw_depth + (size_t)y * (size_t)sw_width;
		for (int w = 0; w < words_per_row; ++w)
		{
			const uint32_t inv = ~cw[w];
			if (inv == 0)
				continue;
			const int x0 = w << 5;
			if (inv == 0xFFFFFFFFu)
			{
				const int n = min(32, sw_width - x0);
				for (int k = 0; k < n; ++k)
					zrow[x0 + k] = 0;
			}
			else
			{
				uint32_t m = inv;
				while (m != 0)
				{
					const int b = __builtin_ctz(m);
					if (x0 + b < sw_width)
						zrow[x0 + b] = 0;
					m &= m - 1u;
				}
			}
		}
	}
}

static __attribute__((noinline)) void draw_face_spans_surf(const screen_vertex_t *verts, const int n,
	const screen_vertex_t *v0, const sw_surf_entry_t *surf, const int surf_mip,
	const float texture_min_s, const float texture_min_t,
	const float gradient_uz_x, const float gradient_uz_y,
	const float gradient_vz_x, const float gradient_vz_y,
	const float gradient_w_x, const float gradient_w_y,
	const int scan_first, const int scan_last, const int top, const int bottom)
{
	static const float sw_mip_scales_fp[4] = { 65536.0f, 32768.0f, 16384.0f, 8192.0f };
	const int face_ikey_step = sw_lrint(gradient_w_x * SW_DEPTH_SCALE);
	sw_world_surf_ctx.ikey_step = face_ikey_step;

	const float mip_scale_fp = sw_mip_scales_fp[surf_mip & 3];
	const float s_v0_uz = (v0->s_over_z - texture_min_s * v0->inverse_z) * mip_scale_fp;
	const float s_guz_x = (gradient_uz_x - texture_min_s * gradient_w_x) * mip_scale_fp;
	const float s_guz_y = (gradient_uz_y - texture_min_s * gradient_w_y) * mip_scale_fp;
	const float s_v0_vz = (v0->t_over_z - texture_min_t * v0->inverse_z) * mip_scale_fp;
	const float s_gvz_x = (gradient_vz_x - texture_min_t * gradient_w_x) * mip_scale_fp;
	const float s_gvz_y = (gradient_vz_y - texture_min_t * gradient_w_y) * mip_scale_fp;
	const int max_u_fp = (surf->surf_w << 16) - 128;
	const int max_v_fp = (surf->surf_h << 16) - 128;
	const int u_lshift = (32 - (int)surf->stride_shift) - 16;
	const float gw_abs = fabsf(gradient_w_x);
	const qboolean flat_z_face = gw_abs < 1e-7f;
	const qboolean ftb_mask = sw_world_ftb_mask_active;
	unsigned loc_spans = 0, loc_blocks = 0, loc_writes = 0, loc_pixels = 0;

	int left_prev = top, left_cur = top;
	int right_prev = top, right_cur = top;
	float left_x = 0.0f, right_x = 0.0f, left_slope = 0.0f, right_slope = 0.0f;
	int left_ix = 0, right_ix = 0, left_istep = 0, right_istep = 0;
	qboolean edges_fixed = false;
	int y = scan_first;
	while (left_cur != bottom && verts[left_cur].y <= (y + 0.5f))
	{
		left_prev = left_cur;
		if (++left_cur == n) left_cur = 0;
	}
	while (right_cur != bottom && verts[right_cur].y <= (y + 0.5f))
	{
		right_prev = right_cur;
		if (--right_cur < 0) right_cur = n - 1;
	}
	{
		const screen_vertex_t *lp0 = &verts[left_prev], *lp1 = &verts[left_cur];
		const screen_vertex_t *rp0 = &verts[right_prev], *rp1 = &verts[right_cur];
		left_slope = (lp1->y > lp0->y) ? (lp1->x - lp0->x) / (lp1->y - lp0->y) : 0.0f;
		left_x = lp0->x + (lp1->y > lp0->y ? ((y + 0.5f) - lp0->y) * left_slope : 0.0f);
		right_slope = (rp1->y > rp0->y) ? (rp1->x - rp0->x) / (rp1->y - rp0->y) : 0.0f;
		right_x = rp0->x + (rp1->y > rp0->y ? ((y + 0.5f) - rp0->y) * right_slope : 0.0f);
		edges_fixed = fabsf(left_x) < 16000.0f && fabsf(left_slope) < 8192.0f &&
			fabsf(right_x) < 16000.0f && fabsf(right_slope) < 8192.0f;
		if (edges_fixed)
		{
			left_ix = sw_lrint(left_x * 65536.0f);
			left_istep = sw_lrint(left_slope * 65536.0f);
			right_ix = sw_lrint(right_x * 65536.0f);
			right_istep = sw_lrint(right_slope * 65536.0f);
		}
	}

	const float x_org = 0.5f - v0->x;
	const float y_org = (float)y + 0.5f - v0->y;
	const float base_uz0 = s_v0_uz + s_guz_x * x_org + s_guz_y * y_org;
	const float base_vz0 = s_v0_vz + s_gvz_x * x_org + s_gvz_y * y_org;
	const float base_w0 = v0->inverse_z + gradient_w_x * x_org + gradient_w_y * y_org;
	float base_uz = base_uz0;
	float base_vz = base_vz0;
	float base_w = base_w0;
	uint16_t *fb_row = sw_color + (size_t)y * (size_t)sw_width;
	uint32_t *zb_row = sw_depth + (size_t)y * (size_t)sw_width;
	if (ftb_mask)
	{
		sw_wsp_ctx.fb_row = fb_row;
		sw_wsp_ctx.zb_row = zb_row;
		sw_wsp_ctx.cw_row = sw_covermask[y];
		sw_wsp_ctx.base_uz = base_uz0;
		sw_wsp_ctx.base_vz = base_vz0;
		sw_wsp_ctx.base_w = base_w0;
		sw_wsp_ctx.guz_x = s_guz_x;
		sw_wsp_ctx.gvz_x = s_gvz_x;
		sw_wsp_ctx.gw_x = flat_z_face ? 0.0f : gradient_w_x;
		sw_wsp_ctx.guz_y = s_guz_y;
		sw_wsp_ctx.gvz_y = s_gvz_y;
		sw_wsp_ctx.gw_y = gradient_w_y;
		sw_wsp_ctx.max_u_fp = max_u_fp;
		sw_wsp_ctx.max_v_fp = max_v_fp;
		sw_wsp_ctx.u_lshift = u_lshift;
		sw_wsp_ctx.fb_stride = sw_width * 2;
		sw_wsp_ctx.zb_stride = sw_width * 4;
		sw_wsp_ctx.width_m1 = sw_width - 1;
		sw_wsp_ctx.row_idx = 0;
		sw_wsp_ctx.total_writes = 0;
		sw_wsp_ctx.total_pixels = 0;
		sw_wsp_ctx.total_blocks = 0;
		sw_wsp_ctx.bailed = 0;
	}

	while (y <= scan_last)
	{
		if (left_cur == bottom && right_cur == bottom && verts[bottom].y < (y + 0.5f) - 1.0f)
			break;
		int phase_last = scan_last;
		if (left_cur != bottom)
			phase_last = min(phase_last, sw_ceil_int(verts[left_cur].y - 0.5f) - 1);
		if (right_cur != bottom)
			phase_last = min(phase_last, sw_ceil_int(verts[right_cur].y - 0.5f) - 1);
		if (phase_last < y)
			phase_last = y;
		// Whole-phase P55C asm fast path for all static FTB world faces:
		// steps edges, tests covermask (zero FPU on covered rows), computes
		// 1/(w0*w1) Montgomery batch inversion overlapped with integer setup,
		// and paints empty rows inline x4-unrolled without per-row C calls.
		if (edges_fixed && ftb_mask)
		{
			const int rows = phase_last - y + 1;
			sw_wsp_ctx.rows = rows;
			sw_wsp_ctx.left_ix = left_ix;
			sw_wsp_ctx.left_istep = left_istep;
			sw_wsp_ctx.right_ix = right_ix;
			sw_wsp_ctx.right_istep = right_istep;
			sw_world_phase_surf_pmmx();
			loc_spans += (unsigned)rows;
			if (sw_wsp_ctx.bailed)
				goto surf_bail;
			y = phase_last + 1;
			left_ix = sw_wsp_ctx.left_ix;
			right_ix = sw_wsp_ctx.right_ix;
			goto phase_advance;
		}
		if (ftb_mask)
		{
			const float fry = (float)(y - scan_first);
			base_uz = base_uz0 + s_guz_y * fry;
			base_vz = base_vz0 + s_gvz_y * fry;
			base_w = base_w0 + gradient_w_y * fry;
			fb_row = sw_color + (size_t)y * (size_t)sw_width;
			zb_row = sw_depth + (size_t)y * (size_t)sw_width;
		}
		for (; y <= phase_last; ++y, base_uz += s_guz_y, base_vz += s_gvz_y, base_w += gradient_w_y,
			fb_row += sw_width, zb_row += sw_width)
		{
			++loc_spans;
			int xa, xb;
			if (edges_fixed)
			{
				const int min_ix = left_ix < right_ix ? left_ix : right_ix;
				const int max_ix = left_ix > right_ix ? left_ix : right_ix;
				xa = ClampI((min_ix + 0x7FFF) >> 16, 0, sw_width - 1);
				xb = ClampI(((max_ix + 0x7FFF) >> 16) - 1, 0, sw_width - 1);
				left_ix += left_istep;
				right_ix += right_istep;
			}
			else
			{
				xa = ClampI(sw_ceil_int(min(left_x, right_x) - 0.5f), 0, sw_width - 1);
				xb = ClampI(sw_ceil_int(max(left_x, right_x) - 0.5f) - 1, 0, sw_width - 1);
				left_x += left_slope;
				right_x += right_slope;
			}
			if (xa > xb)
				continue;

			const int span_len = xb - xa + 1;
			uint32_t *const cw = sw_covermask[y];
			qboolean span_empty = false;
			int w0 = 0, w1 = 0;
			uint32_t m0 = 0, m1 = 0;
			if (ftb_mask)
			{
				w0 = xa >> 5; w1 = xb >> 5;
				qboolean covered = false;
				if (w0 == w1)
				{
					m0 = (~sw_lowmask_tab[xa & 31]) & sw_lowmask_tab[(xb & 31) + 1];
					const uint32_t bits = cw[w0] & m0;
					if (bits == m0)
						covered = true;
					else if (bits == 0)
						span_empty = true;
				}
				else
				{
					m0 = ~sw_lowmask_tab[xa & 31];
					m1 = sw_lowmask_tab[(xb & 31) + 1];
					const uint32_t b0 = cw[w0] & m0;
					const uint32_t b1 = cw[w1] & m1;
					if (b0 == m0 && b1 == m1)
					{
						int wi = w0 + 1;
						while (wi < w1 && cw[wi] == 0xFFFFFFFFu)
							++wi;
						covered = (wi == w1);
					}
					else if (b0 == 0 && b1 == 0)
					{
						int wi = w0 + 1;
						while (wi < w1 && cw[wi] == 0)
							++wi;
						span_empty = (wi == w1);
					}
				}
				if (covered)
				{
					loc_pixels += (unsigned)span_len;
					continue;
				}
			}

			const float fxa = (float)xa;
			float w = flat_z_face ? base_w : (base_w + gradient_w_x * fxa);
			if (w <= 0.0f)
				goto surf_bail;
			if (span_empty)
			{
				if (w0 == w1)
					cw[w0] |= m0;
				else
				{
					cw[w0] |= m0;
					for (int wi = w0 + 1; wi < w1; ++wi)
						cw[wi] = 0xFFFFFFFFu;
					cw[w1] |= m1;
				}
			}
			float uz = base_uz + s_guz_x * fxa;
			float vz = base_vz + s_gvz_x * fxa;
			const float iz0 = 1.0f / w;
			const float su0_f = uz * iz0;
			const float sv0_f = vz * iz0;

			if (flat_z_face || gw_abs * (float)span_len <= 0.015f * w)
			{
				const float dsu = flat_z_face ? (s_guz_x * iz0) : ((s_guz_x - su0_f * gradient_w_x) * iz0);
				const float dsv = flat_z_face ? (s_gvz_x * iz0) : ((s_gvz_x - sv0_f * gradient_w_x) * iz0);
				const int iu0 = sw_lrint(su0_f);
				const int iv0 = sw_lrint(sv0_f);
				const int diu = sw_lrint(dsu);
				const int div = sw_lrint(dsv);
				const int iu_end = iu0 + diu * (span_len - 1);
				const int iv_end = iv0 + div * (span_len - 1);
				if ((unsigned)iu0 <= (unsigned)max_u_fp && (unsigned)iu_end <= (unsigned)max_u_fp &&
					(unsigned)iv0 <= (unsigned)max_v_fp && (unsigned)iv_end <= (unsigned)max_v_fp)
				{
					++loc_blocks;
					sw_world_surf_ctx.fb = fb_row + xa;
					sw_world_surf_ctx.zb = zb_row + xa;
					sw_world_surf_ctx.n = span_len;
					sw_world_surf_ctx.iu = (uint32_t)iu0 << u_lshift;
					sw_world_surf_ctx.iv = (uint32_t)iv0 << 8;
					sw_world_surf_ctx.iu_step = (int)((uint32_t)diu << u_lshift);
					sw_world_surf_ctx.iv_step = (int)((uint32_t)div << 8);
					sw_world_surf_ctx.ikey = sw_depth_key(w);
					unsigned blk_writes;
					if (span_empty)
					{
						sw_world_paint_surf_empty_pmmx();
						blk_writes = (unsigned)span_len;
					}
					else if (ftb_mask)
					{
						sw_world_surf_ctx.cw = cw + (xa >> 5);
						sw_world_surf_ctx.x0_shift = xa & 31;
						sw_world_surf_ctx.depth_writes = 0;
						sw_world_paint_surf_block_pmmx();
						blk_writes = sw_world_surf_ctx.depth_writes;
					}
					else
					{
						sw_world_surf_ctx.depth_writes = 0;
						sw_world_paint_surf_zrun_pmmx();
						blk_writes = sw_world_surf_ctx.depth_writes;
					}
					loc_writes += blk_writes;
					loc_pixels += (unsigned)span_len;
					continue;
				}
			}

			int iu0 = sw_lrint(su0_f);
			if (iu0 < 128) iu0 = 128;
			else if (iu0 > max_u_fp) iu0 = max_u_fp;
			int iv0 = sw_lrint(sv0_f);
			if (iv0 < 128) iv0 = 128;
			else if (iv0 > max_v_fp) iv0 = max_v_fp;

			int x = xa;
			int remaining = span_len;
			while (remaining > 0)
			{
				++loc_blocks;
				const int block = remaining <= SW_WORLD_SPAN_STEP ? remaining : SW_WORLD_SPAN_STEP;
				if (w <= 0.0f)
					goto surf_bail;
				const float fblock = (float)block;
				const float w_end = w + gradient_w_x * fblock;
				const float iz1 = 1.0f / (w_end > 1e-20f ? w_end : 1e-20f);
				const float uz_next = uz + s_guz_x * fblock;
				const float vz_next = vz + s_gvz_x * fblock;
				int iu1 = sw_lrint(uz_next * iz1);
				if (iu1 < 128) iu1 = 128;
				else if (iu1 > max_u_fp) iu1 = max_u_fp;
				int iv1 = sw_lrint(vz_next * iz1);
				if (iv1 < 128) iv1 = 128;
				else if (iv1 > max_v_fp) iv1 = max_v_fp;
				const int diu = block == SW_WORLD_SPAN_STEP
					? ((iu1 - iu0) >> 7)
					: sw_lrint((float)(iu1 - iu0) * SW_INV_WIDTH(block));
				const int div = block == SW_WORLD_SPAN_STEP
					? ((iv1 - iv0) >> 7)
					: sw_lrint((float)(iv1 - iv0) * SW_INV_WIDTH(block));
				sw_world_surf_ctx.fb = fb_row + x;
				sw_world_surf_ctx.zb = zb_row + x;
				sw_world_surf_ctx.n = block;
				sw_world_surf_ctx.iu = (uint32_t)iu0 << u_lshift;
				sw_world_surf_ctx.iv = (uint32_t)iv0 << 8;
				sw_world_surf_ctx.iu_step = (int)((uint32_t)diu << u_lshift);
				sw_world_surf_ctx.iv_step = (int)((uint32_t)div << 8);
				sw_world_surf_ctx.ikey = sw_depth_key(w);
				unsigned blk_writes;
				if (span_empty)
				{
					sw_world_paint_surf_empty_pmmx();
					blk_writes = (unsigned)block;
				}
				else if (ftb_mask)
				{
					sw_world_surf_ctx.cw = cw + (x >> 5);
					sw_world_surf_ctx.x0_shift = x & 31;
					sw_world_surf_ctx.depth_writes = 0;
					sw_world_paint_surf_block_pmmx();
					blk_writes = sw_world_surf_ctx.depth_writes;
				}
				else
				{
					sw_world_surf_ctx.depth_writes = 0;
					sw_world_paint_surf_zrun_pmmx();
					blk_writes = sw_world_surf_ctx.depth_writes;
				}
				loc_writes += blk_writes;
				loc_pixels += (unsigned)block;
				uz = uz_next;
				vz = vz_next;
				iu0 = iu1;
				iv0 = iv1;
				w = w_end;
				x += block;
				remaining -= block;
			}
		}
		if (ftb_mask)
		{
			sw_wsp_ctx.fb_row = fb_row;
			sw_wsp_ctx.zb_row = zb_row;
			sw_wsp_ctx.cw_row = sw_covermask[y];
			sw_wsp_ctx.row_idx = y - scan_first;
		}
phase_advance:
		if (y > scan_last)
			break;
		qboolean left_changed = false, right_changed = false;
		if (left_cur != bottom && verts[left_cur].y <= (y + 0.5f))
		{
			do {
				left_prev = left_cur;
				if (++left_cur == n) left_cur = 0;
			} while (left_cur != bottom && verts[left_cur].y <= (y + 0.5f));
			const screen_vertex_t *lp0 = &verts[left_prev], *lp1 = &verts[left_cur];
			left_slope = (lp1->y > lp0->y) ? (lp1->x - lp0->x) / (lp1->y - lp0->y) : 0.0f;
			left_x = lp0->x + (lp1->y > lp0->y ? ((y + 0.5f) - lp0->y) * left_slope : 0.0f);
			left_changed = true;
		}
		if (right_cur != bottom && verts[right_cur].y <= (y + 0.5f))
		{
			do {
				right_prev = right_cur;
				if (--right_cur < 0) right_cur = n - 1;
			} while (right_cur != bottom && verts[right_cur].y <= (y + 0.5f));
			const screen_vertex_t *rp0 = &verts[right_prev], *rp1 = &verts[right_cur];
			right_slope = (rp1->y > rp0->y) ? (rp1->x - rp0->x) / (rp1->y - rp0->y) : 0.0f;
			right_x = rp0->x + (rp1->y > rp0->y ? ((y + 0.5f) - rp0->y) * right_slope : 0.0f);
			right_changed = true;
		}
		if (left_changed || right_changed)
		{
			const qboolean was_fixed = edges_fixed;
			if (was_fixed)
			{
				if (!left_changed)
					left_x = (float)left_ix * (1.0f / 65536.0f);
				if (!right_changed)
					right_x = (float)right_ix * (1.0f / 65536.0f);
			}
			edges_fixed = fabsf(left_x) < 16000.0f && fabsf(left_slope) < 8192.0f &&
				fabsf(right_x) < 16000.0f && fabsf(right_slope) < 8192.0f;
			if (edges_fixed)
			{
				if (left_changed || !was_fixed)
				{
					left_ix = sw_lrint(left_x * 65536.0f);
					left_istep = sw_lrint(left_slope * 65536.0f);
				}
				if (right_changed || !was_fixed)
				{
					right_ix = sw_lrint(right_x * 65536.0f);
					right_istep = sw_lrint(right_slope * 65536.0f);
				}
			}
		}
	}
	if (ftb_mask)
		sw_cover_advance_open();
	++sw_stats.triangles;
surf_bail:
	if (ftb_mask)
	{
		loc_blocks += sw_wsp_ctx.total_blocks;
		loc_writes += sw_wsp_ctx.total_writes;
		loc_pixels += sw_wsp_ctx.total_pixels;
	}
	sw_stats.bench_world_spans += loc_spans;
	sw_stats.bench_world_blocks += loc_blocks;
	sw_stats.depth_writes += loc_writes;
	sw_stats.bench_world_zaccepted += loc_writes;
	sw_stats.bench_world_zreject += loc_pixels - loc_writes;
	sw_stats.bench_pixels_world += loc_pixels;
	sw_stats.bench_walked_world += loc_pixels;
}

// Fast fullbright translucent world span path (SURF_TRANS33 / SURF_TRANS66
// water & warp surfaces). Uses packed 0x07E0F81F 5-bit fixed-point blend
// (10/32 + 22/32 for TRANS33 -> 41.6 dB; 21/32 + 11/32 for TRANS66 -> 51.2 dB)
// with a Z-first reject loop and pre-scaled M8 + dst LUTs.
typedef struct sw_wtrans_ctx_s {
	uint16_t *fb;          /*  0 */
	const uint32_t *zb;    /*  4 */
	const byte *src8;      /*  8 */
	int mask_w;            /* 12 */
	int mask_h;            /* 16 */
	int width;             /* 20 */
	int count;             /* 24 */
	int iu;                /* 28 */
	int it;                /* 32 */
	int iu_step;           /* 36 */
	int it_step;           /* 40 */
	uint32_t ikey;         /* 44 */
	int ikey_step;         /* 48 */
} sw_wtrans_ctx_t;

sw_wtrans_ctx_t sw_wtrans_ctx;
uint16_t sw_trans_m8_tab16[256];
uint16_t sw_trans_dst16_33[65536];
uint16_t sw_trans_dst16_66[65536];
static qboolean sw_trans_dst16_33_ready;
static qboolean sw_trans_dst16_66_ready;
static const sw_image_t *sw_trans_m8_img;
static int sw_trans_m8_sa;
static qboolean sw_trans_m8_has_zero;

static void sw_trans_build_dst16(uint16_t *tab, const unsigned dw)
{
	for (unsigned d = 0; d < 65536u; ++d)
	{
		const unsigned r5 = (((d >> 11) & 31u) * dw + 64u) / 255u;
		const unsigned g6 = (((d >> 5) & 63u) * dw + 64u) / 255u;
		const unsigned b5 = ((d & 31u) * dw + 64u) / 255u;
		tab[d] = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
	}
}

extern void sw_world_paint_trans_m8_33_pmmx(void);
extern void sw_world_paint_trans_m8_66_pmmx(void);
extern void sw_world_paint_trans_m8_128_33_pmmx(void);
extern void sw_world_paint_trans_m8_128_66_pmmx(void);
__asm__(
	".intel_syntax noprefix\n"
	".macro SW_WTRANS_M8_KERNEL sym, dst_sym, pfx\n"
	".p2align 4\n"
	".globl \\sym\n"
	"\\sym:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"mov edi, DWORD PTR [_sw_wtrans_ctx+0]\n"
	"mov esi, DWORD PTR [_sw_wtrans_ctx+4]\n"
	"mov ebx, DWORD PTR [_sw_wtrans_ctx+28]\n"
	"mov ecx, DWORD PTR [_sw_wtrans_ctx+32]\n"
	"mov ebp, DWORD PTR [_sw_wtrans_ctx+44]\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja \\pfx\\()_rej_enter\n"
	"\\pfx\\()_px1:\n"
	"mov eax, ecx\n"
	"sar eax, 16\n"
	"and eax, DWORD PTR [_sw_wtrans_ctx+16]\n"
	"imul eax, DWORD PTR [_sw_wtrans_ctx+20]\n"
	"mov edx, ebx\n"
	"sar edx, 16\n"
	"and edx, DWORD PTR [_sw_wtrans_ctx+12]\n"
	"add eax, edx\n"
	"mov edx, DWORD PTR [_sw_wtrans_ctx+8]\n"
	"movzx eax, BYTE PTR [edx+eax]\n"
	"movzx eax, WORD PTR [_sw_trans_m8_tab16+eax*2]\n"
	"cmp eax, 0xffff\n"
	"je \\pfx\\()_step1\n"
	"movzx edx, WORD PTR [edi]\n"
	"add ax, WORD PTR [\\dst_sym+edx*2]\n"
	"mov WORD PTR [edi], ax\n"
	"\\pfx\\()_step1:\n"
	"add ebx, DWORD PTR [_sw_wtrans_ctx+36]\n"
	"add ecx, DWORD PTR [_sw_wtrans_ctx+40]\n"
	"add ebp, DWORD PTR [_sw_wtrans_ctx+48]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [_sw_wtrans_ctx+24]\n"
	"jz \\pfx\\()_done\n"
	"cmp DWORD PTR [esi], ebp\n"
	"jbe \\pfx\\()_px1\n"
	"\\pfx\\()_rej_enter:\n"
	"mov eax, DWORD PTR [_sw_wtrans_ctx+48]\n"
	"mov edx, DWORD PTR [_sw_wtrans_ctx+24]\n"
	"push edx\n"
	"\\pfx\\()_rej_loop:\n"
	"add ebp, eax\n"
	"add esi, 4\n"
	"dec edx\n"
	"jz \\pfx\\()_rej_done\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja \\pfx\\()_rej_loop\n"
	"pop eax\n"
	"sub eax, edx\n"
	"mov DWORD PTR [_sw_wtrans_ctx+24], edx\n"
	"lea edi, [edi+eax*2]\n"
	"mov edx, eax\n"
	"imul edx, DWORD PTR [_sw_wtrans_ctx+36]\n"
	"add ebx, edx\n"
	"imul eax, DWORD PTR [_sw_wtrans_ctx+40]\n"
	"add ecx, eax\n"
	"jmp \\pfx\\()_px1\n"
	"\\pfx\\()_rej_done:\n"
	"add esp, 4\n"
	"\\pfx\\()_done:\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".endm\n"
	".macro SW_WTRANS_M8_128_PX128_STEP dst_sym, off, ctx_sym, iu_off, it_off\n"
	"mov eax, ecx\n"
	"shr eax, 25\n"
	"shld eax, ebx, 7\n"
	"mov edx, DWORD PTR [\\ctx_sym+8]\n"
	"movzx eax, BYTE PTR [edx+eax]\n"
	"movzx edx, WORD PTR [edi+\\off]\n"
	"movzx eax, WORD PTR [_sw_trans_m8_tab16+eax*2]\n"
	"add ax, WORD PTR [\\dst_sym+edx*2]\n"
	"mov WORD PTR [edi+\\off], ax\n"
	"add ebx, DWORD PTR [\\ctx_sym+\\iu_off]\n"
	"add ecx, DWORD PTR [\\ctx_sym+\\it_off]\n"
	".endm\n"
	".macro SW_WTRANS_M8_128_KERNEL sym, dst_sym, pfx\n"
	".p2align 4\n"
	".globl \\sym\n"
	"\\sym:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"mov edi, DWORD PTR [_sw_wtrans_ctx+0]\n"
	"mov esi, DWORD PTR [_sw_wtrans_ctx+4]\n"
	"mov ebx, DWORD PTR [_sw_wtrans_ctx+28]\n"
	"mov ecx, DWORD PTR [_sw_wtrans_ctx+32]\n"
	"mov ebp, DWORD PTR [_sw_wtrans_ctx+44]\n"
	"\\pfx\\()_px4_chk:\n"
	"cmp DWORD PTR [_sw_wtrans_ctx+24], 4\n"
	"jl \\pfx\\()_tail_chk\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja \\pfx\\()_rej_enter\n"
	"mov edx, DWORD PTR [_sw_wtrans_ctx+48]\n"
	"lea eax, [ebp+edx]\n"
	"cmp DWORD PTR [esi+4], eax\n"
	"ja \\pfx\\()_px1\n"
	"add eax, edx\n"
	"cmp DWORD PTR [esi+8], eax\n"
	"ja \\pfx\\()_px1\n"
	"add eax, edx\n"
	"cmp DWORD PTR [esi+12], eax\n"
	"ja \\pfx\\()_px1\n"
	"add eax, edx\n"
	"mov ebp, eax\n"
	"SW_WTRANS_M8_128_PX128_STEP \\dst_sym, 0, _sw_wtrans_ctx, 36, 40\n"
	"SW_WTRANS_M8_128_PX128_STEP \\dst_sym, 2, _sw_wtrans_ctx, 36, 40\n"
	"SW_WTRANS_M8_128_PX128_STEP \\dst_sym, 4, _sw_wtrans_ctx, 36, 40\n"
	"SW_WTRANS_M8_128_PX128_STEP \\dst_sym, 6, _sw_wtrans_ctx, 36, 40\n"
	"add edi, 8\n"
	"add esi, 16\n"
	"sub DWORD PTR [_sw_wtrans_ctx+24], 4\n"
	"jnz \\pfx\\()_px4_chk\n"
	"jmp \\pfx\\()_done\n"
	"\\pfx\\()_tail_chk:\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja \\pfx\\()_rej_enter\n"
	"\\pfx\\()_px1:\n"
	"SW_WTRANS_M8_128_PX128_STEP \\dst_sym, 0, _sw_wtrans_ctx, 36, 40\n"
	"add ebp, DWORD PTR [_sw_wtrans_ctx+48]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [_sw_wtrans_ctx+24]\n"
	"jz \\pfx\\()_done\n"
	"cmp DWORD PTR [esi], ebp\n"
	"jbe \\pfx\\()_px1\n"
	"\\pfx\\()_rej_enter:\n"
	"mov eax, DWORD PTR [_sw_wtrans_ctx+48]\n"
	"mov edx, DWORD PTR [_sw_wtrans_ctx+24]\n"
	"push edx\n"
	"\\pfx\\()_rej_loop:\n"
	"add ebp, eax\n"
	"add esi, 4\n"
	"dec edx\n"
	"jz \\pfx\\()_rej_done\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja \\pfx\\()_rej_loop\n"
	"pop eax\n"
	"sub eax, edx\n"
	"mov DWORD PTR [_sw_wtrans_ctx+24], edx\n"
	"lea edi, [edi+eax*2]\n"
	"mov edx, eax\n"
	"imul edx, DWORD PTR [_sw_wtrans_ctx+36]\n"
	"add ebx, edx\n"
	"imul eax, DWORD PTR [_sw_wtrans_ctx+40]\n"
	"add ecx, eax\n"
	"jmp \\pfx\\()_px4_chk\n"
	"\\pfx\\()_rej_done:\n"
	"add esp, 4\n"
	"\\pfx\\()_done:\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".endm\n"
	"SW_WTRANS_M8_KERNEL _sw_world_paint_trans_m8_33_pmmx, _sw_trans_dst16_33, sw_wtm833\n"
	"SW_WTRANS_M8_KERNEL _sw_world_paint_trans_m8_66_pmmx, _sw_trans_dst16_66, sw_wtm866\n"
	"SW_WTRANS_M8_128_KERNEL _sw_world_paint_trans_m8_128_33_pmmx, _sw_trans_dst16_33, sw_wtm812833\n"
	"SW_WTRANS_M8_128_KERNEL _sw_world_paint_trans_m8_128_66_pmmx, _sw_trans_dst16_66, sw_wtm812866\n"
	".att_syntax prefix\n");

typedef struct sw_wtrans_phase_ctx_s {
	uint16_t *fb_row;      /*  0 */
	const uint32_t *zb_row;/*  4 */
	const byte *src8;      /*  8 */
	int rows;              /* 12 */
	int left_ix;           /* 16 */
	int right_ix;          /* 20 */
	int left_istep;        /* 24 */
	int right_istep;       /* 28 */
	int x_ref;             /* 32 */
	int iu_ref;            /* 36 */
	int it_ref;            /* 40 */
	int iu_dx;             /* 44 */
	int it_dx;             /* 48 */
	int iu_dy;             /* 52 */
	int it_dy;             /* 56 */
	uint32_t ikey_ref;     /* 60 */
	int ikey_dx;           /* 64 */
	int ikey_dy;           /* 68 */
	int fb_stride;         /* 72 */
	int zb_stride;         /* 76 */
	int sw_width_m1;       /* 80 */
	unsigned px_total;     /* 84 */
	unsigned blk_total;    /* 88 */
} sw_wtrans_phase_ctx_t;

sw_wtrans_phase_ctx_t sw_wtp_ctx;
extern void sw_world_phase_trans_m8_128_33_pmmx(void);
extern void sw_world_phase_trans_m8_128_66_pmmx(void);

__asm__(
	".intel_syntax noprefix\n"
	".macro SW_WTRANS_PHASE_128_KERNEL sym, dst_sym, pfx\n"
	".p2align 4\n"
	".globl \\sym\n"
	"\\sym:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"sub esp, 4\n"
	"\\pfx\\()_row:\n"
	"mov eax, DWORD PTR [_sw_wtp_ctx+16]\n"
	"mov edx, DWORD PTR [_sw_wtp_ctx+20]\n"
	"mov ebx, eax\n"
	"add ebx, DWORD PTR [_sw_wtp_ctx+24]\n"
	"mov DWORD PTR [_sw_wtp_ctx+16], ebx\n"
	"mov ebx, edx\n"
	"add ebx, DWORD PTR [_sw_wtp_ctx+28]\n"
	"mov DWORD PTR [_sw_wtp_ctx+20], ebx\n"
	"cmp eax, edx\n"
	"jle \\pfx\\()_ord\n"
	"xchg eax, edx\n"
	"\\pfx\\()_ord:\n"
	"add eax, 0x7fff\n"
	"sar eax, 16\n"
	"add edx, 0x7fff\n"
	"sar edx, 16\n"
	"dec edx\n"
	"test edx, edx\n"
	"js \\pfx\\()_next\n"
	"mov ecx, DWORD PTR [_sw_wtp_ctx+80]\n"
	"cmp eax, ecx\n"
	"jg \\pfx\\()_next\n"
	"test eax, eax\n"
	"jns \\pfx\\()_xa0\n"
	"xor eax, eax\n"
	"\\pfx\\()_xa0:\n"
	"cmp edx, ecx\n"
	"jle \\pfx\\()_xb0\n"
	"mov edx, ecx\n"
	"\\pfx\\()_xb0:\n"
	"sub edx, eax\n"
	"inc edx\n"
	"jle \\pfx\\()_next\n"
	"mov DWORD PTR [esp+0], edx\n"
	"add DWORD PTR [_sw_wtp_ctx+84], edx\n"
	"inc DWORD PTR [_sw_wtp_ctx+88]\n"
	"mov edi, DWORD PTR [_sw_wtp_ctx+0]\n"
	"lea edi, [edi+eax*2]\n"
	"mov esi, DWORD PTR [_sw_wtp_ctx+4]\n"
	"lea esi, [esi+eax*4]\n"
	"sub eax, DWORD PTR [_sw_wtp_ctx+32]\n"
	"mov ebx, eax\n"
	"imul ebx, DWORD PTR [_sw_wtp_ctx+44]\n"
	"add ebx, DWORD PTR [_sw_wtp_ctx+36]\n"
	"mov ecx, eax\n"
	"imul ecx, DWORD PTR [_sw_wtp_ctx+48]\n"
	"add ecx, DWORD PTR [_sw_wtp_ctx+40]\n"
	"imul eax, DWORD PTR [_sw_wtp_ctx+64]\n"
	"add eax, DWORD PTR [_sw_wtp_ctx+60]\n"
	"mov ebp, eax\n"
	"\\pfx\\()_px4_chk:\n"
	"cmp DWORD PTR [esp+0], 4\n"
	"jl \\pfx\\()_tail_chk\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja \\pfx\\()_rej_enter\n"
	"mov edx, DWORD PTR [_sw_wtp_ctx+64]\n"
	"lea eax, [ebp+edx]\n"
	"cmp DWORD PTR [esi+4], eax\n"
	"ja \\pfx\\()_px1\n"
	"add eax, edx\n"
	"cmp DWORD PTR [esi+8], eax\n"
	"ja \\pfx\\()_px1\n"
	"add eax, edx\n"
	"cmp DWORD PTR [esi+12], eax\n"
	"ja \\pfx\\()_px1\n"
	"add eax, edx\n"
	"mov ebp, eax\n"
	"SW_WTRANS_M8_128_PX128_STEP \\dst_sym, 0, _sw_wtp_ctx, 44, 48\n"
	"SW_WTRANS_M8_128_PX128_STEP \\dst_sym, 2, _sw_wtp_ctx, 44, 48\n"
	"SW_WTRANS_M8_128_PX128_STEP \\dst_sym, 4, _sw_wtp_ctx, 44, 48\n"
	"SW_WTRANS_M8_128_PX128_STEP \\dst_sym, 6, _sw_wtp_ctx, 44, 48\n"
	"add edi, 8\n"
	"add esi, 16\n"
	"sub DWORD PTR [esp+0], 4\n"
	"jnz \\pfx\\()_px4_chk\n"
	"jmp \\pfx\\()_next\n"
	"\\pfx\\()_tail_chk:\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja \\pfx\\()_rej_enter\n"
	"\\pfx\\()_px1:\n"
	"SW_WTRANS_M8_128_PX128_STEP \\dst_sym, 0, _sw_wtp_ctx, 44, 48\n"
	"add ebp, DWORD PTR [_sw_wtp_ctx+64]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [esp+0]\n"
	"jz \\pfx\\()_next\n"
	"cmp DWORD PTR [esi], ebp\n"
	"jbe \\pfx\\()_px1\n"
	"\\pfx\\()_rej_enter:\n"
	"mov eax, DWORD PTR [_sw_wtp_ctx+64]\n"
	"mov edx, DWORD PTR [esp+0]\n"
	"push edx\n"
	"\\pfx\\()_rej_loop:\n"
	"add ebp, eax\n"
	"add esi, 4\n"
	"dec edx\n"
	"jz \\pfx\\()_rej_done\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja \\pfx\\()_rej_loop\n"
	"pop eax\n"
	"sub eax, edx\n"
	"mov DWORD PTR [esp+0], edx\n"
	"lea edi, [edi+eax*2]\n"
	"mov edx, eax\n"
	"imul edx, DWORD PTR [_sw_wtp_ctx+44]\n"
	"add ebx, edx\n"
	"imul eax, DWORD PTR [_sw_wtp_ctx+48]\n"
	"add ecx, eax\n"
	"jmp \\pfx\\()_px4_chk\n"
	"\\pfx\\()_rej_done:\n"
	"add esp, 4\n"
	"\\pfx\\()_next:\n"
	"mov eax, DWORD PTR [_sw_wtp_ctx+72]\n"
	"add DWORD PTR [_sw_wtp_ctx+0], eax\n"
	"mov eax, DWORD PTR [_sw_wtp_ctx+76]\n"
	"add DWORD PTR [_sw_wtp_ctx+4], eax\n"
	"mov eax, DWORD PTR [_sw_wtp_ctx+52]\n"
	"add DWORD PTR [_sw_wtp_ctx+36], eax\n"
	"mov eax, DWORD PTR [_sw_wtp_ctx+56]\n"
	"add DWORD PTR [_sw_wtp_ctx+40], eax\n"
	"mov eax, DWORD PTR [_sw_wtp_ctx+68]\n"
	"add DWORD PTR [_sw_wtp_ctx+60], eax\n"
	"dec DWORD PTR [_sw_wtp_ctx+12]\n"
	"jnz \\pfx\\()_row\n"
	"add esp, 4\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".endm\n"
	"SW_WTRANS_PHASE_128_KERNEL _sw_world_phase_trans_m8_128_33_pmmx, _sw_trans_dst16_33, sw_wtp12833\n"
	"SW_WTRANS_PHASE_128_KERNEL _sw_world_phase_trans_m8_128_66_pmmx, _sw_trans_dst16_66, sw_wtp12866\n"
	".att_syntax prefix\n");

typedef struct sw_wtpp_ctx_s {
	uint16_t *fb_row;      /*   0 */
	const uint32_t *zb_row;/*   4 */
	const byte *src8;      /*   8 */
	int rows;              /*  12 */
	int left_ix;           /*  16 */
	int left_istep;        /*  20 */
	int right_ix;          /*  24 */
	int right_istep;       /*  28 */
	float base_uz;         /*  32 */
	float base_vz;         /*  36 */
	float base_w;          /*  40 */
	float guz_x;           /*  44 */
	float gvz_x;           /*  48 */
	float gw_x;            /*  52 */
	float guz_y;           /*  56 */
	float gvz_y;           /*  60 */
	float gw_y;            /*  64 */
	int ikey_dx;           /*  68 */
	int fb_stride;         /*  72 */
	int zb_stride;         /*  76 */
	int width_m1;          /*  80 */
	int row_idx;           /*  84 */
	unsigned px_total;     /*  88 */
	unsigned blk_total;    /*  92 */
	int iu_dx;             /*  96: scratch per block (9.23) */
	int it_dx;             /* 100: scratch per block (9.23) */
} sw_wtpp_ctx_t;

typedef char sw_wtpp_ctx_size_check[sizeof(sw_wtpp_ctx_t) == 104 ? 1 : -1];
typedef char sw_wtpp_ctx_base_check[offsetof(sw_wtpp_ctx_t, base_uz) == 32 ? 1 : -1];
typedef char sw_wtpp_ctx_iudx_check[offsetof(sw_wtpp_ctx_t, iu_dx) == 96 ? 1 : -1];

static sw_wtpp_ctx_t sw_wtpp_ctx;
extern void sw_world_phase_persp_trans_m8_128_33_pmmx(void);
extern void sw_world_phase_persp_trans_m8_128_66_pmmx(void);

__asm__(
	".intel_syntax noprefix\n"
	".macro SW_WTRANS_PERSP_PHASE_128_KERNEL sym, dst_sym, pfx\n"
	".p2align 4\n"
	".globl \\sym\n"
	"\\sym:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"sub esp, 64\n"
	"\\pfx\\()_row:\n"
	"mov eax, DWORD PTR [_sw_wtpp_ctx+16]\n"
	"mov edx, DWORD PTR [_sw_wtpp_ctx+24]\n"
	"mov ecx, eax\n"
	"add ecx, DWORD PTR [_sw_wtpp_ctx+20]\n"
	"mov DWORD PTR [_sw_wtpp_ctx+16], ecx\n"
	"mov ecx, edx\n"
	"add ecx, DWORD PTR [_sw_wtpp_ctx+28]\n"
	"mov DWORD PTR [_sw_wtpp_ctx+24], ecx\n"
	"cmp eax, edx\n"
	"jle \\pfx\\()_ord\n"
	"xchg eax, edx\n"
	"\\pfx\\()_ord:\n"
	"add eax, 0x7FFF\n"
	"sar eax, 16\n"
	"test eax, eax\n"
	"jns \\pfx\\()_xa0\n"
	"xor eax, eax\n"
	"\\pfx\\()_xa0:\n"
	"mov ecx, DWORD PTR [_sw_wtpp_ctx+80]\n"
	"cmp eax, ecx\n"
	"jle \\pfx\\()_xa1\n"
	"mov eax, ecx\n"
	"\\pfx\\()_xa1:\n"
	"add edx, 0x7FFF\n"
	"sar edx, 16\n"
	"dec edx\n"
	"test edx, edx\n"
	"jns \\pfx\\()_xb0\n"
	"xor edx, edx\n"
	"\\pfx\\()_xb0:\n"
	"cmp edx, ecx\n"
	"jle \\pfx\\()_xb1\n"
	"mov edx, ecx\n"
	"\\pfx\\()_xb1:\n"
	"sub edx, eax\n"
	"jl \\pfx\\()_next\n"
	"inc edx\n"
	"mov DWORD PTR [esp+0], eax\n"           /* x_cur */
	"mov DWORD PTR [esp+8], edx\n"           /* remaining */
	"add DWORD PTR [_sw_wtpp_ctx+88], edx\n" /* px_total += span_len */
	"fild DWORD PTR [_sw_wtpp_ctx+84]\n"     /* fr = row_idx */
	"fld st(0)\n"
	"fmul DWORD PTR [_sw_wtpp_ctx+64]\n"
	"fadd DWORD PTR [_sw_wtpp_ctx+40]\n"
	"fstp DWORD PTR [esp+52]\n"              /* row_w */
	"fld st(0)\n"
	"fmul DWORD PTR [_sw_wtpp_ctx+56]\n"
	"fadd DWORD PTR [_sw_wtpp_ctx+32]\n"
	"fstp DWORD PTR [esp+44]\n"              /* row_uz */
	"fmul DWORD PTR [_sw_wtpp_ctx+60]\n"
	"fadd DWORD PTR [_sw_wtpp_ctx+36]\n"
	"fstp DWORD PTR [esp+48]\n"              /* row_vz */
	"\\pfx\\()_blk:\n"
	"mov eax, DWORD PTR [esp+8]\n"
	"cmp eax, 128\n"
	"jle \\pfx\\()_blk_ok\n"
	"mov eax, 128\n"
	"\\pfx\\()_blk_ok:\n"
	"mov DWORD PTR [esp+4], eax\n"           /* blk_rem */
	"mov DWORD PTR [esp+56], eax\n"          /* blk_save */
	"add eax, DWORD PTR [esp+0]\n"
	"mov DWORD PTR [esp+60], eax\n"          /* x1_int */
	"fild DWORD PTR [esp+0]\n"
	"fmul DWORD PTR [_sw_wtpp_ctx+52]\n"
	"fadd DWORD PTR [esp+52]\n"
	"fst DWORD PTR [esp+16]\n"               /* w0 */
	"fild DWORD PTR [esp+60]\n"
	"fmul DWORD PTR [_sw_wtpp_ctx+52]\n"
	"fadd DWORD PTR [esp+52]\n"
	"fst DWORD PTR [esp+20]\n"               /* w1 */
	"fmul st(0), st(1)\n"
	"fstp DWORD PTR [esp+24]\n"              /* w0 * w1 */
	"mov eax, DWORD PTR [esp+16]\n"
	"sub eax, 0x2B8CBCCC\n"
	"cmp eax, 0x13F33CA6\n"
	"ja \\pfx\\()_w_spec\n"
	"mov eax, DWORD PTR [esp+20]\n"
	"sub eax, 0x2B8CBCCC\n"
	"cmp eax, 0x13F33CA6\n"
	"ja \\pfx\\()_w_spec\n"
	"fld1\n"
	"fdiv DWORD PTR [esp+24]\n"
	"inc DWORD PTR [_sw_wtpp_ctx+92]\n"
	"mov eax, DWORD PTR [esp+0]\n"
	"mov edi, DWORD PTR [_sw_wtpp_ctx+0]\n"
	"lea edi, [edi+eax*2]\n"
	"mov esi, DWORD PTR [_sw_wtpp_ctx+4]\n"
	"lea esi, [esi+eax*4]\n"
	"mov eax, DWORD PTR [esp+56]\n"
	"sub DWORD PTR [esp+8], eax\n"
	"mov ebx, DWORD PTR [_sw_inv_rcp30+eax*4]\n"
	"fld st(1)\n"
	"fmul DWORD PTR [_sw_depth_scale_f]\n"
	"fistp DWORD PTR [esp+40]\n"             /* ikey */
	"fxch st(1)\n"
	"fmul st(0), st(1)\n"                    /* iz1 */
	"fxch st(1)\n"
	"fmul DWORD PTR [esp+20]\n"              /* iz0 */
	"\\pfx\\()_have_iz:\n"
	"fild DWORD PTR [esp+0]\n"
	"fld st(0)\n"
	"fmul DWORD PTR [_sw_wtpp_ctx+44]\n"
	"fadd DWORD PTR [esp+44]\n"
	"fmul st(0), st(2)\n"
	"fistp DWORD PTR [esp+24]\n"             /* iu0 */
	"fmul DWORD PTR [_sw_wtpp_ctx+48]\n"
	"fadd DWORD PTR [esp+48]\n"
	"fmulp st(1), st(0)\n"
	"fistp DWORD PTR [esp+28]\n"             /* it0 */
	"fild DWORD PTR [esp+60]\n"
	"fld st(0)\n"
	"fmul DWORD PTR [_sw_wtpp_ctx+44]\n"
	"fadd DWORD PTR [esp+44]\n"
	"fmul st(0), st(2)\n"
	"fistp DWORD PTR [esp+32]\n"             /* iu1 */
	"fmul DWORD PTR [_sw_wtpp_ctx+48]\n"
	"fadd DWORD PTR [esp+48]\n"
	"fmulp st(1), st(0)\n"
	"fistp DWORD PTR [esp+36]\n"             /* it1 */
	"mov eax, DWORD PTR [esp+32]\n"
	"sub eax, DWORD PTR [esp+24]\n"
	"imul ebx\n"
	"shld edx, eax, 2\n"
	"shl edx, 9\n"
	"mov DWORD PTR [_sw_wtpp_ctx+96], edx\n" /* iu_dx (9.23) */
	"mov eax, DWORD PTR [esp+36]\n"
	"sub eax, DWORD PTR [esp+28]\n"
	"imul ebx\n"
	"shld edx, eax, 2\n"
	"shl edx, 9\n"
	"mov DWORD PTR [_sw_wtpp_ctx+100], edx\n"/* it_dx (9.23) */
	"mov ebx, DWORD PTR [esp+24]\n"
	"shl ebx, 9\n"                           /* ebx = iu (9.23) */
	"mov ecx, DWORD PTR [esp+28]\n"
	"shl ecx, 9\n"                           /* ecx = it (9.23) */
	"mov ebp, DWORD PTR [esp+40]\n"          /* ebp = ikey */
	"\\pfx\\()_px4_chk:\n"
	"cmp DWORD PTR [esp+4], 4\n"
	"jl \\pfx\\()_tail_chk\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja \\pfx\\()_rej_enter\n"
	"mov edx, DWORD PTR [_sw_wtpp_ctx+68]\n"
	"lea eax, [ebp+edx]\n"
	"cmp DWORD PTR [esi+4], eax\n"
	"ja \\pfx\\()_px1\n"
	"add eax, edx\n"
	"cmp DWORD PTR [esi+8], eax\n"
	"ja \\pfx\\()_px1\n"
	"add eax, edx\n"
	"cmp DWORD PTR [esi+12], eax\n"
	"ja \\pfx\\()_px1\n"
	"add eax, edx\n"
	"mov ebp, eax\n"
	"SW_WTRANS_M8_128_PX128_STEP \\dst_sym, 0, _sw_wtpp_ctx, 96, 100\n"
	"SW_WTRANS_M8_128_PX128_STEP \\dst_sym, 2, _sw_wtpp_ctx, 96, 100\n"
	"SW_WTRANS_M8_128_PX128_STEP \\dst_sym, 4, _sw_wtpp_ctx, 96, 100\n"
	"SW_WTRANS_M8_128_PX128_STEP \\dst_sym, 6, _sw_wtpp_ctx, 96, 100\n"
	"add edi, 8\n"
	"add esi, 16\n"
	"sub DWORD PTR [esp+4], 4\n"
	"jnz \\pfx\\()_px4_chk\n"
	"jmp \\pfx\\()_blk_done\n"
	"\\pfx\\()_tail_chk:\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja \\pfx\\()_rej_enter\n"
	"\\pfx\\()_px1:\n"
	"SW_WTRANS_M8_128_PX128_STEP \\dst_sym, 0, _sw_wtpp_ctx, 96, 100\n"
	"add ebp, DWORD PTR [_sw_wtpp_ctx+68]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [esp+4]\n"
	"jz \\pfx\\()_blk_done\n"
	"cmp DWORD PTR [esi], ebp\n"
	"jbe \\pfx\\()_px1\n"
	"\\pfx\\()_rej_enter:\n"
	"mov eax, DWORD PTR [_sw_wtpp_ctx+68]\n"
	"mov edx, DWORD PTR [esp+4]\n"
	"push edx\n"
	"\\pfx\\()_rej_loop:\n"
	"add ebp, eax\n"
	"add esi, 4\n"
	"dec edx\n"
	"jz \\pfx\\()_rej_done\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja \\pfx\\()_rej_loop\n"
	"pop eax\n"
	"sub eax, edx\n"
	"mov DWORD PTR [esp+4], edx\n"
	"lea edi, [edi+eax*2]\n"
	"mov edx, eax\n"
	"imul edx, DWORD PTR [_sw_wtpp_ctx+96]\n"
	"add ebx, edx\n"
	"imul eax, DWORD PTR [_sw_wtpp_ctx+100]\n"
	"add ecx, eax\n"
	"jmp \\pfx\\()_px4_chk\n"
	"\\pfx\\()_rej_done:\n"
	"add esp, 4\n"
	"\\pfx\\()_blk_done:\n"
	"cmp DWORD PTR [esp+8], 0\n"
	"jz \\pfx\\()_next\n"
	"mov eax, DWORD PTR [esp+56]\n"
	"add DWORD PTR [esp+0], eax\n"
	"jmp \\pfx\\()_blk\n"
	"\\pfx\\()_w_spec:\n"
	"fstp st(0)\n"
	"mov eax, DWORD PTR [esp+16]\n"
	"test eax, eax\n"
	"jle \\pfx\\()_next\n"
	"mov edx, DWORD PTR [esp+20]\n"
	"cmp edx, 0x1E3CE508\n"
	"jge \\pfx\\()_ws_w1ok\n"
	"mov DWORD PTR [esp+20], 0x1E3CE508\n"
	"\\pfx\\()_ws_w1ok:\n"
	"cmp eax, 0x3F800000\n"
	"jae \\pfx\\()_ws_kmax\n"
	"fld DWORD PTR [esp+16]\n"
	"fmul DWORD PTR [_sw_depth_scale_f]\n"
	"fistp DWORD PTR [esp+40]\n"
	"jmp \\pfx\\()_ws_iz\n"
	"\\pfx\\()_ws_kmax:\n"
	"mov DWORD PTR [esp+40], 2147480000\n"
	"\\pfx\\()_ws_iz:\n"
	"fld1\n"
	"fdiv DWORD PTR [esp+20]\n"
	"fld1\n"
	"fdiv DWORD PTR [esp+16]\n"
	"inc DWORD PTR [_sw_wtpp_ctx+92]\n"
	"mov eax, DWORD PTR [esp+0]\n"
	"mov edi, DWORD PTR [_sw_wtpp_ctx+0]\n"
	"lea edi, [edi+eax*2]\n"
	"mov esi, DWORD PTR [_sw_wtpp_ctx+4]\n"
	"lea esi, [esi+eax*4]\n"
	"mov eax, DWORD PTR [esp+56]\n"
	"sub DWORD PTR [esp+8], eax\n"
	"mov ebx, DWORD PTR [_sw_inv_rcp30+eax*4]\n"
	"jmp \\pfx\\()_have_iz\n"
	"\\pfx\\()_next:\n"
	"mov eax, DWORD PTR [_sw_wtpp_ctx+72]\n"
	"add DWORD PTR [_sw_wtpp_ctx+0], eax\n"
	"mov eax, DWORD PTR [_sw_wtpp_ctx+76]\n"
	"add DWORD PTR [_sw_wtpp_ctx+4], eax\n"
	"inc DWORD PTR [_sw_wtpp_ctx+84]\n"
	"dec DWORD PTR [_sw_wtpp_ctx+12]\n"
	"jnz \\pfx\\()_row\n"
	"add esp, 64\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".endm\n"
	"SW_WTRANS_PERSP_PHASE_128_KERNEL _sw_world_phase_persp_trans_m8_128_33_pmmx, _sw_trans_dst16_33, sw_wtpp12833\n"
	"SW_WTRANS_PERSP_PHASE_128_KERNEL _sw_world_phase_persp_trans_m8_128_66_pmmx, _sw_trans_dst16_66, sw_wtpp12866\n"
	".att_syntax prefix\n");

static __attribute__((noinline)) void draw_face_spans_trans_fb(const screen_vertex_t *verts, const int n,
	const screen_vertex_t *v0, const sw_image_t *image, const float alpha,
	const float gradient_uz_x, const float gradient_uz_y,
	const float gradient_vz_x, const float gradient_vz_y,
	const float gradient_w_x, const float gradient_w_y,
	const int scan_first, const int scan_last, const int top, const int bottom)
{
	const int sa_base = (int)((255u * (unsigned)(int)(alpha * 256.0f + 0.5f)) >> 8);
	if (sa_base <= 0)
		return;
	const int w_src = (sa_base * 32 + 127) / 255;
	if (w_src <= 0 || w_src >= 32)
		return;
	const int w_dst = 32 - w_src;
	const qboolean is_33 = (sa_base == 83);
	const qboolean is_66 = (sa_base == 168);
	if (is_33 && !sw_trans_dst16_33_ready)
	{
		sw_trans_build_dst16(sw_trans_dst16_33, 255u - 83u);
		sw_trans_dst16_33_ready = true;
	}
	else if (is_66 && !sw_trans_dst16_66_ready)
	{
		sw_trans_build_dst16(sw_trans_dst16_66, 255u - 168u);
		sw_trans_dst16_66_ready = true;
	}
	const qboolean use_m8_asm = image->src8 != NULL && (is_33 || is_66);
	if (use_m8_asm && (sw_trans_m8_img != image || sw_trans_m8_sa != sa_base))
	{
		const uint16_t *const pal = image->pal565;
		const unsigned sa = (unsigned)sa_base;
		qboolean has_zero = false;
		for (int i = 0; i < 256; ++i)
		{
			const uint16_t t = pal[i];
			if (t == 0)
			{
				sw_trans_m8_tab16[i] = 0xFFFFu;
				has_zero = true;
			}
			else
			{
				const unsigned r5 = (((t >> 11) & 31u) * sa + 64u) / 255u;
				const unsigned g6 = (((t >> 5) & 63u) * sa + 64u) / 255u;
				const unsigned b5 = ((t & 31u) * sa + 64u) / 255u;
				sw_trans_m8_tab16[i] = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
			}
		}
		sw_trans_m8_img = image;
		sw_trans_m8_sa = sa_base;
		sw_trans_m8_has_zero = has_zero;
	}
	const qboolean use_m8_128 = use_m8_asm && !sw_trans_m8_has_zero &&
		image->width == 128 && image->height == 128;
	const int mask_w = image->width - 1;
	const int mask_h = image->height - 1;
	const int iw = image->width;
	const int face_ikey_step = sw_lrint(gradient_w_x * SW_DEPTH_SCALE);
	sw_wtrans_ctx.src8 = image->src8;
	sw_wtrans_ctx.mask_w = mask_w;
	sw_wtrans_ctx.mask_h = mask_h;
	sw_wtrans_ctx.width = iw;
	sw_wtrans_ctx.ikey_step = face_ikey_step;

	const float s_v0_uz = v0->s_over_z * 65536.0f;
	const float s_guz_x = gradient_uz_x * 65536.0f;
	const float s_guz_y = gradient_uz_y * 65536.0f;
	const float s_v0_vz = v0->t_over_z * 65536.0f;
	const float s_gvz_x = gradient_vz_x * 65536.0f;
	const float s_gvz_y = gradient_vz_y * 65536.0f;
	const qboolean flat_z_face = fabsf(gradient_w_x) < 1e-7f;
	if (use_m8_128)
	{
		const float x_org = 0.5f - v0->x;
		const float y_org = (float)scan_first + 0.5f - v0->y;
		sw_wtpp_ctx.src8 = image->src8;
		sw_wtpp_ctx.base_uz = s_v0_uz + s_guz_x * x_org + s_guz_y * y_org;
		sw_wtpp_ctx.base_vz = s_v0_vz + s_gvz_x * x_org + s_gvz_y * y_org;
		sw_wtpp_ctx.base_w = v0->inverse_z + gradient_w_x * x_org + gradient_w_y * y_org;
		sw_wtpp_ctx.guz_x = s_guz_x;
		sw_wtpp_ctx.gvz_x = s_gvz_x;
		sw_wtpp_ctx.gw_x = gradient_w_x;
		sw_wtpp_ctx.guz_y = s_guz_y;
		sw_wtpp_ctx.gvz_y = s_gvz_y;
		sw_wtpp_ctx.gw_y = gradient_w_y;
		sw_wtpp_ctx.ikey_dx = face_ikey_step;
		sw_wtpp_ctx.fb_stride = sw_width * 2;
		sw_wtpp_ctx.zb_stride = sw_width * 4;
		sw_wtpp_ctx.width_m1 = sw_width - 1;
	}

	int left_prev = top, left_cur = top;
	int right_prev = top, right_cur = top;
	float left_x = 0.0f, right_x = 0.0f, left_slope = 0.0f, right_slope = 0.0f;
	int left_ix = 0, right_ix = 0, left_istep = 0, right_istep = 0;
	qboolean edges_fixed = false;
	int y = scan_first;
	while (left_cur != bottom && verts[left_cur].y <= (y + 0.5f))
	{
		left_prev = left_cur;
		if (++left_cur == n) left_cur = 0;
	}
	while (right_cur != bottom && verts[right_cur].y <= (y + 0.5f))
	{
		right_prev = right_cur;
		if (--right_cur < 0) right_cur = n - 1;
	}
	{
		const screen_vertex_t *lp0 = &verts[left_prev], *lp1 = &verts[left_cur];
		const screen_vertex_t *rp0 = &verts[right_prev], *rp1 = &verts[right_cur];
		left_slope = (lp1->y > lp0->y) ? (lp1->x - lp0->x) / (lp1->y - lp0->y) : 0.0f;
		left_x = lp0->x + (lp1->y > lp0->y ? ((y + 0.5f) - lp0->y) * left_slope : 0.0f);
		right_slope = (rp1->y > rp0->y) ? (rp1->x - rp0->x) / (rp1->y - rp0->y) : 0.0f;
		right_x = rp0->x + (rp1->y > rp0->y ? ((y + 0.5f) - rp0->y) * right_slope : 0.0f);
		edges_fixed = fabsf(left_x) < 16000.0f && fabsf(left_slope) < 8192.0f &&
			fabsf(right_x) < 16000.0f && fabsf(right_slope) < 8192.0f;
		if (edges_fixed)
		{
			left_ix = sw_lrint(left_x * 65536.0f);
			left_istep = sw_lrint(left_slope * 65536.0f);
			right_ix = sw_lrint(right_x * 65536.0f);
			right_istep = sw_lrint(right_slope * 65536.0f);
		}
	}
	while (y <= scan_last)
	{
		if (left_cur == bottom && right_cur == bottom && verts[bottom].y < (y + 0.5f) - 1.0f)
			break;
		int phase_last = scan_last;
		if (left_cur != bottom)
			phase_last = min(phase_last, sw_ceil_int(verts[left_cur].y - 0.5f) - 1);
		if (right_cur != bottom)
			phase_last = min(phase_last, sw_ceil_int(verts[right_cur].y - 0.5f) - 1);
		if (phase_last < y)
			phase_last = y;
		if (edges_fixed && use_m8_128 && phase_last > y)
		{
			const int rows = phase_last - y + 1;
			const int rm1 = rows - 1;
			const int l_bot = left_ix + left_istep * rm1;
			const int r_bot = right_ix + right_istep * rm1;
			const int xa_t = ClampI(((left_ix < right_ix ? left_ix : right_ix) + 0x7FFF) >> 16, 0, sw_width - 1);
			const int xb_t = ClampI((((left_ix > right_ix ? left_ix : right_ix) + 0x7FFF) >> 16) - 1, 0, sw_width - 1);
			const int xa_b = ClampI(((l_bot < r_bot ? l_bot : r_bot) + 0x7FFF) >> 16, 0, sw_width - 1);
			const int xb_b = ClampI((((l_bot > r_bot ? l_bot : r_bot) + 0x7FFF) >> 16) - 1, 0, sw_width - 1);
			const float yt_c = (float)y + 0.5f - v0->y;
			const float yb_c = (float)phase_last + 0.5f - v0->y;
			const float w_tl = v0->inverse_z + gradient_w_x * ((float)xa_t + 0.5f - v0->x) + gradient_w_y * yt_c;
			const float w_tr = v0->inverse_z + gradient_w_x * ((float)xb_t + 0.5f - v0->x) + gradient_w_y * yt_c;
			const float w_bl = v0->inverse_z + gradient_w_x * ((float)xa_b + 0.5f - v0->x) + gradient_w_y * yb_c;
			const float w_br = v0->inverse_z + gradient_w_x * ((float)xb_b + 0.5f - v0->x) + gradient_w_y * yb_c;
			const float w_min = min(min(w_tl, w_tr), min(w_bl, w_br));
			const float w_max = max(max(w_tl, w_tr), max(w_bl, w_br));
			if (w_min > 1e-6f && (w_max - w_min) <= 0.025f * w_min)
			{
				const float xc0 = (float)xa_t + 0.5f - v0->x;
				const float iz0 = 1.0f / w_tl;
				const float u0_p = (s_v0_uz + s_guz_x * xc0 + s_guz_y * yt_c) * iz0;
				const float v0_p = (s_v0_vz + s_gvz_x * xc0 + s_gvz_y * yt_c) * iz0;
				const float du_xf = (s_guz_x - u0_p * gradient_w_x) * iz0;
				const float dv_xf = (s_gvz_x - v0_p * gradient_w_x) * iz0;
				const float du_yf = (s_guz_y - u0_p * gradient_w_y) * iz0;
				const float dv_yf = (s_gvz_y - v0_p * gradient_w_y) * iz0;
				sw_wtp_ctx.fb_row = sw_color + (size_t)y * (size_t)sw_width;
				sw_wtp_ctx.zb_row = sw_depth + (size_t)y * (size_t)sw_width;
				sw_wtp_ctx.src8 = image->src8;
				sw_wtp_ctx.rows = rows;
				sw_wtp_ctx.left_ix = left_ix;
				sw_wtp_ctx.right_ix = right_ix;
				sw_wtp_ctx.left_istep = left_istep;
				sw_wtp_ctx.right_istep = right_istep;
				sw_wtp_ctx.x_ref = xa_t;
				sw_wtp_ctx.iu_ref = (int)((uint32_t)sw_lrint(u0_p) << 9);
				sw_wtp_ctx.it_ref = (int)((uint32_t)sw_lrint(v0_p) << 9);
				sw_wtp_ctx.iu_dx = (int)((uint32_t)sw_lrint(du_xf) << 9);
				sw_wtp_ctx.it_dx = (int)((uint32_t)sw_lrint(dv_xf) << 9);
				sw_wtp_ctx.iu_dy = (int)((uint32_t)sw_lrint(du_yf) << 9);
				sw_wtp_ctx.it_dy = (int)((uint32_t)sw_lrint(dv_yf) << 9);
				sw_wtp_ctx.ikey_ref = sw_depth_key(w_tl);
				sw_wtp_ctx.ikey_dx = face_ikey_step;
				sw_wtp_ctx.ikey_dy = sw_lrint(gradient_w_y * SW_DEPTH_SCALE);
				sw_wtp_ctx.fb_stride = sw_width * 2;
				sw_wtp_ctx.zb_stride = sw_width * 4;
				sw_wtp_ctx.sw_width_m1 = sw_width - 1;
				sw_wtp_ctx.px_total = 0;
				sw_wtp_ctx.blk_total = 0;
				if (is_33)
					sw_world_phase_trans_m8_128_33_pmmx();
				else
					sw_world_phase_trans_m8_128_66_pmmx();
				left_ix = sw_wtp_ctx.left_ix;
				right_ix = sw_wtp_ctx.right_ix;
				sw_stats.bench_world_spans += (unsigned)rows;
				sw_stats.bench_world_blocks += sw_wtp_ctx.blk_total;
				sw_stats.bench_pixels_world += sw_wtp_ctx.px_total;
				sw_stats.bench_walked_world += sw_wtp_ctx.px_total;
				y = phase_last + 1;
				goto trans_phase_advance;
			}
			// Perspective water phase: run entire phase in one asm call with
			// Montgomery 1/(w0*w1) batch inversion and 4x-unrolled Z-first blend.
			sw_wtpp_ctx.fb_row = sw_color + (size_t)y * (size_t)sw_width;
			sw_wtpp_ctx.zb_row = sw_depth + (size_t)y * (size_t)sw_width;
			sw_wtpp_ctx.rows = rows;
			sw_wtpp_ctx.left_ix = left_ix;
			sw_wtpp_ctx.left_istep = left_istep;
			sw_wtpp_ctx.right_ix = right_ix;
			sw_wtpp_ctx.right_istep = right_istep;
			sw_wtpp_ctx.row_idx = y - scan_first;
			sw_wtpp_ctx.px_total = 0;
			sw_wtpp_ctx.blk_total = 0;
			if (is_33)
				sw_world_phase_persp_trans_m8_128_33_pmmx();
			else
				sw_world_phase_persp_trans_m8_128_66_pmmx();
			left_ix = sw_wtpp_ctx.left_ix;
			right_ix = sw_wtpp_ctx.right_ix;
			sw_stats.bench_world_spans += (unsigned)rows;
			sw_stats.bench_world_blocks += sw_wtpp_ctx.blk_total;
			sw_stats.bench_pixels_world += sw_wtpp_ctx.px_total;
			sw_stats.bench_walked_world += sw_wtpp_ctx.px_total;
			y = phase_last + 1;
			goto trans_phase_advance;
		}
		else if (edges_fixed && use_m8_128)
		{
			const int rows = phase_last - y + 1;
			sw_wtpp_ctx.fb_row = sw_color + (size_t)y * (size_t)sw_width;
			sw_wtpp_ctx.zb_row = sw_depth + (size_t)y * (size_t)sw_width;
			sw_wtpp_ctx.rows = rows;
			sw_wtpp_ctx.left_ix = left_ix;
			sw_wtpp_ctx.left_istep = left_istep;
			sw_wtpp_ctx.right_ix = right_ix;
			sw_wtpp_ctx.right_istep = right_istep;
			sw_wtpp_ctx.row_idx = y - scan_first;
			sw_wtpp_ctx.px_total = 0;
			sw_wtpp_ctx.blk_total = 0;
			if (is_33)
				sw_world_phase_persp_trans_m8_128_33_pmmx();
			else
				sw_world_phase_persp_trans_m8_128_66_pmmx();
			left_ix = sw_wtpp_ctx.left_ix;
			right_ix = sw_wtpp_ctx.right_ix;
			sw_stats.bench_world_spans += (unsigned)rows;
			sw_stats.bench_world_blocks += sw_wtpp_ctx.blk_total;
			sw_stats.bench_pixels_world += sw_wtpp_ctx.px_total;
			sw_stats.bench_walked_world += sw_wtpp_ctx.px_total;
			y = phase_last + 1;
			goto trans_phase_advance;
		}
		for (; y <= phase_last; ++y)
		{
			++sw_stats.bench_world_spans;
			int xa, xb;
			if (edges_fixed)
			{
				const int min_ix = left_ix < right_ix ? left_ix : right_ix;
				const int max_ix = left_ix > right_ix ? left_ix : right_ix;
				xa = ClampI((min_ix + 0x7FFF) >> 16, 0, sw_width - 1);
				xb = ClampI(((max_ix + 0x7FFF) >> 16) - 1, 0, sw_width - 1);
				left_ix += left_istep;
				right_ix += right_istep;
			}
			else
			{
				xa = ClampI(sw_ceil_int(min(left_x, right_x) - 0.5f), 0, sw_width - 1);
				xb = ClampI(sw_ceil_int(max(left_x, right_x) - 0.5f) - 1, 0, sw_width - 1);
				left_x += left_slope;
				right_x += right_slope;
			}
			if (xa > xb)
				continue;
			const float y_center = (float)y + 0.5f - v0->y;
			const float x_center = (float)xa + 0.5f - v0->x;
			float uz = s_v0_uz + s_guz_x * x_center + s_guz_y * y_center;
			float vz = s_v0_vz + s_gvz_x * x_center + s_gvz_y * y_center;
			float w = v0->inverse_z + gradient_w_x * x_center + gradient_w_y * y_center;
			if (w <= 0.0f)
				continue;
			uint16_t *const fb_row = sw_color + (size_t)y * (size_t)sw_width;
			const uint32_t *const zb_row = sw_depth + (size_t)y * (size_t)sw_width;
			int x = xa;
			int remaining = xb - xa + 1;
			sw_stats.bench_walked_world += (unsigned)remaining;
			float iz0 = 1.0f / w;
			float u0 = uz * iz0;
			float v0b = vz * iz0;
			if (use_m8_128 && (flat_z_face || fabsf(gradient_w_x * (float)remaining) <= 0.015f * w))
			{
				++sw_stats.bench_world_blocks;
				const int iu = sw_lrint(u0);
				const int it = sw_lrint(v0b);
				const int iu_step = sw_lrint((s_guz_x - u0 * gradient_w_x) * iz0);
				const int it_step = sw_lrint((s_gvz_x - v0b * gradient_w_x) * iz0);
				sw_wtrans_ctx.fb = fb_row + x;
				sw_wtrans_ctx.zb = zb_row + x;
				sw_wtrans_ctx.count = remaining;
				sw_wtrans_ctx.iu = (int)((uint32_t)iu << 9);
				sw_wtrans_ctx.it = (int)((uint32_t)it << 9);
				sw_wtrans_ctx.iu_step = (int)((uint32_t)iu_step << 9);
				sw_wtrans_ctx.it_step = (int)((uint32_t)it_step << 9);
				sw_wtrans_ctx.ikey = sw_depth_key(w);
				if (is_33)
					sw_world_paint_trans_m8_128_33_pmmx();
				else
					sw_world_paint_trans_m8_128_66_pmmx();
				sw_stats.bench_pixels_world += (unsigned)remaining;
				continue;
			}
			while (remaining > 0)
			{
				++sw_stats.bench_world_blocks;
				const int block = flat_z_face ? remaining :
					(remaining <= SW_WORLD_SPAN_STEP ? remaining : SW_WORLD_SPAN_STEP);
				int iu = sw_lrint(u0);
				int it = sw_lrint(v0b);
				int iu_step, it_step;
				float w_end = w, uz_next = uz, vz_next = vz, u1 = u0, v1b = v0b;
				if (flat_z_face)
				{
					iu_step = sw_lrint(s_guz_x * iz0);
					it_step = sw_lrint(s_gvz_x * iz0);
				}
				else
				{
					const float fblock = (float)block;
					w_end = w + gradient_w_x * fblock;
					const float iz1 = 1.0f / max(w_end, 1e-20f);
					uz_next = uz + s_guz_x * fblock;
					vz_next = vz + s_gvz_x * fblock;
					u1 = uz_next * iz1;
					v1b = vz_next * iz1;
					if (block == SW_WORLD_SPAN_STEP)
					{
						iu_step = sw_lrint((u1 - u0) * (1.0f / (float)SW_WORLD_SPAN_STEP));
						it_step = sw_lrint((v1b - v0b) * (1.0f / (float)SW_WORLD_SPAN_STEP));
					}
					else
					{
						const float inv_b = SW_INV_WIDTH(block);
						iu_step = sw_lrint((u1 - u0) * inv_b);
						it_step = sw_lrint((v1b - v0b) * inv_b);
					}
				}
				uint32_t ikey = sw_depth_key(w);
				if (use_m8_128)
				{
					sw_wtrans_ctx.fb = fb_row + x;
					sw_wtrans_ctx.zb = zb_row + x;
					sw_wtrans_ctx.count = block;
					sw_wtrans_ctx.iu = (int)((uint32_t)iu << 9);
					sw_wtrans_ctx.it = (int)((uint32_t)it << 9);
					sw_wtrans_ctx.iu_step = (int)((uint32_t)iu_step << 9);
					sw_wtrans_ctx.it_step = (int)((uint32_t)it_step << 9);
					sw_wtrans_ctx.ikey = ikey;
					if (is_33)
						sw_world_paint_trans_m8_128_33_pmmx();
					else
						sw_world_paint_trans_m8_128_66_pmmx();
				}
				else if (use_m8_asm)
				{
					sw_wtrans_ctx.fb = fb_row + x;
					sw_wtrans_ctx.zb = zb_row + x;
					sw_wtrans_ctx.count = block;
					sw_wtrans_ctx.iu = iu;
					sw_wtrans_ctx.it = it;
					sw_wtrans_ctx.iu_step = iu_step;
					sw_wtrans_ctx.it_step = it_step;
					sw_wtrans_ctx.ikey = ikey;
					if (is_33)
						sw_world_paint_trans_m8_33_pmmx();
					else
						sw_world_paint_trans_m8_66_pmmx();
				}
				else
				{
					const uint16_t *const pix = image->pixels;
					const uint32_t ws = (uint32_t)w_src;
					const uint32_t wd = (uint32_t)w_dst;
					for (int i = 0; i < block; ++i)
					{
						if (ikey >= zb_row[x + i])
						{
							const uint16_t t = pix[((it >> 16) & mask_h) * iw + ((iu >> 16) & mask_w)];
							if (t != 0)
							{
								const uint32_t tp = ((uint32_t)t | ((uint32_t)t << 16)) & 0x07E0F81Fu;
								const uint32_t dst = fb_row[x + i];
								const uint32_t dp = ((dst | (dst << 16)) & 0x07E0F81Fu) * wd;
								const uint32_t s = ((tp * ws + dp) >> 5) & 0x07E0F81Fu;
								fb_row[x + i] = (uint16_t)(s | (s >> 16));
							}
						}
						iu += iu_step;
						it += it_step;
						ikey += (uint32_t)face_ikey_step;
					}
				}
				sw_stats.bench_pixels_world += (unsigned)block;
				x += block;
				remaining -= block;
				if (remaining <= 0)
					break;
				uz = uz_next;
				vz = vz_next;
				u0 = u1;
				v0b = v1b;
				w = w_end;
				if (w <= 0.0f)
					break;
			}
		}
trans_phase_advance:
		if (y > scan_last)
			break;
		qboolean left_changed = false, right_changed = false;
		if (left_cur != bottom && verts[left_cur].y <= (y + 0.5f))
		{
			do {
				left_prev = left_cur;
				if (++left_cur == n) left_cur = 0;
			} while (left_cur != bottom && verts[left_cur].y <= (y + 0.5f));
			const screen_vertex_t *lp0 = &verts[left_prev], *lp1 = &verts[left_cur];
			left_slope = (lp1->y > lp0->y) ? (lp1->x - lp0->x) / (lp1->y - lp0->y) : 0.0f;
			left_x = lp0->x + (lp1->y > lp0->y ? ((y + 0.5f) - lp0->y) * left_slope : 0.0f);
			left_changed = true;
		}
		if (right_cur != bottom && verts[right_cur].y <= (y + 0.5f))
		{
			do {
				right_prev = right_cur;
				if (--right_cur < 0) right_cur = n - 1;
			} while (right_cur != bottom && verts[right_cur].y <= (y + 0.5f));
			const screen_vertex_t *rp0 = &verts[right_prev], *rp1 = &verts[right_cur];
			right_slope = (rp1->y > rp0->y) ? (rp1->x - rp0->x) / (rp1->y - rp0->y) : 0.0f;
			right_x = rp0->x + (rp1->y > rp0->y ? ((y + 0.5f) - rp0->y) * right_slope : 0.0f);
			right_changed = true;
		}
		if (left_changed || right_changed)
		{
			const qboolean was_fixed = edges_fixed;
			if (was_fixed)
			{
				if (!left_changed)
					left_x = (float)left_ix * (1.0f / 65536.0f);
				if (!right_changed)
					right_x = (float)right_ix * (1.0f / 65536.0f);
			}
			edges_fixed = fabsf(left_x) < 16000.0f && fabsf(left_slope) < 8192.0f &&
				fabsf(right_x) < 16000.0f && fabsf(right_slope) < 8192.0f;
			if (edges_fixed)
			{
				if (left_changed || !was_fixed)
				{
					left_ix = sw_lrint(left_x * 65536.0f);
					left_istep = sw_lrint(left_slope * 65536.0f);
				}
				if (right_changed || !was_fixed)
				{
					right_ix = sw_lrint(right_x * 65536.0f);
					right_istep = sw_lrint(right_slope * 65536.0f);
				}
			}
		}
	}
	++sw_stats.triangles;
}

static __attribute__((noinline)) void draw_face_spans(const screen_vertex_t *verts, const int n,
	const sw_image_t *image, const sw_bsp_t *bsp, const dface_t *face,
	const float texture_min_s, const float texture_min_t,
	const int light_width, const int light_height, const float alpha, const int face_index,
	const qboolean alpha_test, const qboolean light_alias_known)
{
	sw_tag_face_paint_count = 0;
	if (n < 3 || image == NULL || image->pixels == NULL)
	{
		if (face_index == sw_dbg_tag_face)
			sw_ri.Con_Printf(PRINT_ALL, "tagface abort n3 bf=%u face=%d n=%d img=%p\n",
				sw_stats.bench_frames, face_index, n, (const void *)image);
		return;
	}
	// Cheap reject before gradient math: whole polygon outside the viewport
	// or 0-height vertical sliver (scan_first > scan_last).
	float minx = verts[0].x, maxx = verts[0].x, miny = verts[0].y, maxy = verts[0].y;
	int top = 0, bottom = 0;
	{
		for (int i = 1; i < n; ++i)
		{
			const float vx = verts[i].x, vy = verts[i].y;
			if (vx < minx) minx = vx;
			else if (vx > maxx) maxx = vx;
			if (vy < miny) { miny = vy; top = i; }
			else if (vy > maxy) { maxy = vy; bottom = i; }
		}
		if (maxx < 0.0f || minx >= (float)sw_width || maxy < 0.0f || miny >= (float)sw_height)
		{
			if (face_index == sw_dbg_tag_face)
				sw_ri.Con_Printf(PRINT_ALL, "tagface abort bbox bf=%u face=%d minx=%g maxx=%g miny=%g maxy=%g\n",
					sw_stats.bench_frames, face_index, minx, maxx, miny, maxy);
			return;
		}
		if (face_index == sw_dbg_tag_face)
			sw_ri.Con_Printf(PRINT_ALL, "tagface pregrad bf=%u face=%d minx=%g maxx=%g miny=%g maxy=%g n=%d\n",
				sw_stats.bench_frames, face_index, minx, maxx, miny, maxy, n);
	}
	int scan_first = ClampI(sw_ceil_int(miny - 0.5f), 0, sw_height - 1);
	int scan_last = ClampI(sw_ceil_int(maxy - 0.5f) - 1, 0, sw_height - 1);
	if (sw_tile_world_pass)
	{
		scan_first = max(scan_first, sw_tile_y0);
		scan_last = min(scan_last, sw_tile_y1 - 1);
	}
	if (scan_first > scan_last)
	{
		if (face_index == sw_dbg_tag_face)
			sw_ri.Con_Printf(PRINT_ALL, "tagface abort scanrange bf=%u face=%d first=%d last=%d top=%d(%g) bottom=%d(%g)\n",
				sw_stats.bench_frames, face_index, scan_first, scan_last, top, verts[top].y, bottom, verts[bottom].y);
		return;
	}

	// A front-to-back opaque world face cannot paint when even its conservative
	// screen rectangle is already covered. Reject it before gradients, light
	// setup, and scan conversion; alpha-tested and translucent faces still run.
	if (sw_world_ftb_mask_active && alpha >= 1.0f && !alpha_test &&
		sw_dbg_tag_face < 0 && sw_dbg_tag_y < 0)
	{
		if (sw_cover_first_open > sw_cover_last_open)
			return;
		const int first_y = sw_floor_int(max(0.0f, min(miny - 1.0f, (float)(sw_height - 1))));
		const int last_y = sw_ceil_int(max(0.0f, min(maxy + 1.0f, (float)(sw_height - 1))));
		if (last_y < sw_cover_first_open || first_y > sw_cover_last_open)
			return;
		const int first_x = sw_floor_int(max(0.0f, min(minx - 1.0f, (float)(sw_width - 1))));
		const int last_x = sw_ceil_int(max(0.0f, min(maxx + 1.0f, (float)(sw_width - 1))));
		const int first_word = first_x >> 5, last_word = last_x >> 5;
		const uint32_t m0 = 0xFFFFFFFFu << (first_x & 31);
		const uint32_t m1 = 0xFFFFFFFFu >> (31 - (last_x & 31));
		qboolean covered = true;
		if (first_word == last_word)
		{
			const uint32_t mask = m0 & m1;
			if ((sw_covermask[first_y][first_word] & mask) != mask ||
				(sw_covermask[last_y][first_word] & mask) != mask ||
				(sw_covermask[(first_y + last_y) >> 1][first_word] & mask) != mask)
				covered = false;
			else
				for (int y = first_y + 1; y < last_y; ++y)
					if ((sw_covermask[y][first_word] & mask) != mask)
					{
						covered = false;
						break;
					}
		}
		else
		{
			const int mid_y = (first_y + last_y) >> 1;
			const int probes[3] = { first_y, last_y, mid_y };
			for (int p = 0; p < 3 && covered; ++p)
			{
				const uint32_t *const row = sw_covermask[probes[p]];
				if ((row[first_word] & m0) != m0 || (row[last_word] & m1) != m1)
				{
					covered = false;
					break;
				}
				for (int w = first_word + 1; w < last_word; ++w)
					if (row[w] != 0xFFFFFFFFu)
					{
						covered = false;
						break;
					}
			}
			for (int y = first_y + 1; y < last_y && covered; ++y)
			{
				const uint32_t *const row = sw_covermask[y];
				if ((row[first_word] & m0) != m0 || (row[last_word] & m1) != m1)
				{
					covered = false;
					break;
				}
				for (int w = first_word + 1; w < last_word; ++w)
					if (row[w] != 0xFFFFFFFFu)
					{
						covered = false;
						break;
					}
			}
		}
		if (covered)
			return;
	}

	// Plane gradients in screen space for the five interpolated attributes.
	// u/z, v/z and 1/z are exactly affine in (x, y) for a planar polygon.
	const screen_vertex_t *v0 = &verts[0];
	const screen_vertex_t *v1 = &verts[1];
	const screen_vertex_t *v2 = &verts[2];
	float x10 = v1->x - v0->x, y10 = v1->y - v0->y;
	float x20 = v2->x - v0->x, y20 = v2->y - v0->y;
	float denom = x10 * y20 - x20 * y10;
	// The first three clipped vertices are arbitrary; on thin wall slivers they
	// can lie almost on one polygon edge, making their triangle degenerate and
	// dropping the whole face (holes flickering in/out as the denom crosses the
	// threshold). Re-anchor on the largest-area vertex triple in that case.
	const float bbox_area = (maxx - minx) * (maxy - miny);
	if (fabsf(denom) < 0.05f * bbox_area)
	{
		float best = fabsf(denom);
		const float target = bbox_area > 0.0f ? 0.2f * bbox_area : 0.0f;
		qboolean done = false;
		for (int i = 0; i < n - 2 && !done; ++i)
			for (int j = i + 1; j < n - 1 && !done; ++j)
				for (int k = j + 1; k < n && !done; ++k)
				{
					const float a = (verts[j].x - verts[i].x) * (verts[k].y - verts[i].y) -
						(verts[k].x - verts[i].x) * (verts[j].y - verts[i].y);
					if (fabsf(a) > best)
					{
						best = fabsf(a);
						v0 = &verts[i];
						v1 = &verts[j];
						v2 = &verts[k];
						denom = a;
						done = best >= target;
					}
				}
		x10 = v1->x - v0->x; y10 = v1->y - v0->y;
		x20 = v2->x - v0->x; y20 = v2->y - v0->y;
	}
	if (!isfinite(denom) || fabsf(denom) < 0.0001f)
	{
		if (face_index == sw_dbg_tag_face)
			sw_ri.Con_Printf(PRINT_ALL, "tagface abort denom bf=%u face=%d denom=%g v0=(%g,%g,w=%g) v1=(%g,%g,w=%g) v2=(%g,%g,w=%g) n=%d light=%dx%d\n",
				sw_stats.bench_frames, face_index, denom, v0->x, v0->y, v0->inverse_z, v1->x, v1->y,
				v1->inverse_z, v2->x, v2->y, v2->inverse_z, n, light_width, light_height);
		return;
	}
	if (face_index == sw_dbg_tag_face)
		sw_ri.Con_Printf(PRINT_ALL, "tagface enter bf=%u face=%d denom=%g light=%dx%d n=%d\n",
			sw_stats.bench_frames, face_index, denom, light_width, light_height, n);
	float gradient_uz_x, gradient_uz_y, gradient_vz_x, gradient_vz_y;
	const float inv_denom = 1.0f / denom;
	float gradient_w_x, gradient_w_y, gradient_lsz_x, gradient_lsz_y, gradient_ltz_x, gradient_ltz_y;
#define SW_GRADIENT(attr, out_x, out_y) do { \
		const float p10 = v1->attr - v0->attr; \
		const float p20 = v2->attr - v0->attr; \
		out_x = (p10 * y20 - p20 * y10) * inv_denom; \
		out_y = (p20 * x10 - p10 * x20) * inv_denom; \
	} while (0)
	// E17/ideas#17: draw_face sets vertex.light_s/light_t = base_s/base_t for
	// every face class (only SURF_WARP diverges), and the clipper lerps both
	// attribute pairs with the same fractions, so when the projected verts
	// carry light == texture coords bitwise, the two light gradient chains
	// are bit-identical to the texture chains and alias away (FLOWING's
	// constant scroll breaks the equality and keeps the full path).
	qboolean light_alias = light_alias_known;
	if (!light_alias)
	{
		light_alias = true;
		for (int i = 0; i < n; ++i)
			if (verts[i].s_over_z != verts[i].light_s_over_z ||
				verts[i].t_over_z != verts[i].light_t_over_z)
			{
				light_alias = false;
				break;
			}
	}
	SW_GRADIENT(s_over_z, gradient_uz_x, gradient_uz_y);
	SW_GRADIENT(t_over_z, gradient_vz_x, gradient_vz_y);
	SW_GRADIENT(inverse_z, gradient_w_x, gradient_w_y);
	// Fast path for fullbright translucent faces (SURF_TRANS33 / SURF_TRANS66
	// water & warp): skip light gradients, lightmap cache fill, and per-pixel
	// span_modulate + /255 divides completely.
	if (face == NULL && alpha < 1.0f && !sw_scan2_active() &&
		(image->width & (image->width - 1)) == 0 && (image->height & (image->height - 1)) == 0 &&
		sw_dbg_tag_face < 0 && sw_dbg_tag_y < 0 && sw_dbg_tag_x < 0)
	{
		draw_face_spans_trans_fb(verts, n, v0, image, alpha,
			gradient_uz_x, gradient_uz_y, gradient_vz_x, gradient_vz_y,
			gradient_w_x, gradient_w_y, scan_first, scan_last, top, bottom);
		return;
	}
	if (light_alias)
	{
		gradient_lsz_x = gradient_uz_x; gradient_lsz_y = gradient_uz_y;
		gradient_ltz_x = gradient_vz_x; gradient_ltz_y = gradient_vz_y;
	}
	else
	{
		SW_GRADIENT(light_s_over_z, gradient_lsz_x, gradient_lsz_y);
		SW_GRADIENT(light_t_over_z, gradient_ltz_x, gradient_ltz_y);
	}
#undef SW_GRADIENT

	// Lighting miniature for this face, persisted across frames while the
	// lightstyle table is stable (rebuild costs thousands of int divides).
	const uint32_t *light_cache;
	unsigned face_light_stamp = 0;
	if (face != NULL && face_index >= 0 && light_width <= SW_LIGHT_CACHE_MAX &&
		light_height <= SW_LIGHT_CACHE_MAX)
	{
		if (face_index >= sw_face_light_store_count)
		{
			sw_face_light_store_t *grown = realloc(sw_face_light_stores,
				sizeof(*sw_face_light_stores) * (size_t)(face_index + 1));
			if (grown == NULL)
				return;
			memset(grown + sw_face_light_store_count, 0,
				sizeof(*grown) * (size_t)(face_index + 1 - sw_face_light_store_count));
			sw_face_light_stores = grown;
			sw_face_light_store_count = face_index + 1;
		}
		sw_face_light_store_t *store = &sw_face_light_stores[face_index];
		// Fast O(1) freshness check for the ~90% of faces with a single lightstyle.
		qboolean fresh = false;
		if (face->styles[0] != 255 && face->styles[1] == 255)
		{
			const int s0 = face->styles[0];
			const unsigned ver = sw_style_refresh(s0);
			if (store->generation == sw_face_light_generation && store->samples != NULL &&
				store->light_width == light_width && store->light_height == light_height &&
				store->num_styles == 1 && store->styles[0] == (byte)s0 &&
				store->single_style_ver == ver)
				fresh = true;
		}
		if (!fresh)
		{
			byte want_styles[MAXLIGHTMAPS];
			int want_fixed[MAXLIGHTMAPS][3];
			const int want_num_styles = face_style_signature(face, want_fixed, want_styles);
			qboolean stale = store->generation != sw_face_light_generation || store->samples == NULL ||
				store->light_width != light_width || store->light_height != light_height ||
				store->num_styles != want_num_styles;
			if (!stale)
				for (int s = 0; s < want_num_styles; ++s)
					if (store->styles[s] != want_styles[s] || store->style_fixed[s][0] != want_fixed[s][0] ||
						store->style_fixed[s][1] != want_fixed[s][1] || store->style_fixed[s][2] != want_fixed[s][2])
					{
						stale = true;
						break;
					}
			if (stale)
			{
				uint32_t *grown = realloc(store->samples,
					sizeof(*store->samples) * (size_t)(light_width + 2) * (size_t)(light_height + 2));
				if (grown == NULL)
					return;
				store->samples = grown;
				store->light_width = light_width;
				store->light_height = light_height;
				if (!build_face_light(bsp, face, light_width, light_height, sw_face_light_dense))
					return;
				band_pack_light(sw_face_light_dense, light_width, light_height, store->samples);
				store->num_styles = want_num_styles;
				memcpy(store->styles, want_styles, sizeof(store->styles));
				memcpy(store->style_fixed, want_fixed, sizeof(store->style_fixed));
				store->generation = sw_face_light_generation;
				store->single_style_ver = (want_num_styles == 1) ? sw_style_ver[want_styles[0]] : 0;
				if (++sw_face_light_stamp_seq == 0)
					sw_face_light_stamp_seq = 1;
				store->light_stamp = sw_face_light_stamp_seq;
			}
			else if (want_num_styles == 1)
				store->single_style_ver = sw_style_ver[want_styles[0]];
		}
		light_cache = store->samples;
		face_light_stamp = store->light_stamp;
	}
	else
	{
		if (!build_face_light(bsp, face, light_width, light_height, sw_face_light_dense))
			return; // oversized lightmaps: caller falls back to the per-pixel path
		band_pack_light(sw_face_light_dense, light_width, light_height, sw_face_light_cache);
		light_cache = sw_face_light_cache;
	}
	const int light_min_s = (int)texture_min_s;
	const int light_min_t = (int)texture_min_t;
	const int light_stride = light_width + 2;

	const qboolean twist_pow2 = (image->width & (image->width - 1)) == 0;
	const qboolean theight_pow2 = (image->height & (image->height - 1)) == 0;
	const int mask_w = image->width - 1;
	const int mask_h = image->height - 1;
	const qboolean stripe_checker = sw_scan2_active();
	// Try Quake-style pre-lit mipmapped RGB565 surface cache for static opaque M8 world faces.
	const sw_surf_entry_t *surf = NULL;
	int surf_mip = 0;
	if ((sw_world_ftb_mask_active || sw_brush_span_active) && light_alias && alpha >= 1.0f && !alpha_test &&
		!stripe_checker && twist_pow2 && theight_pow2 && image->num_mips > 0 &&
		face != NULL && face_index >= 0 && face_light_stamp != 0 &&
		sw_dbg_tag_face < 0 && sw_dbg_tag_y < 0 && sw_dbg_tag_x < 0)
	{
		// Choose mip level from texel/pixel gradient at the nearest face vertex.
		const screen_vertex_t *vnear = &verts[0];
		for (int i = 1; i < n; ++i)
			if (verts[i].inverse_z > vnear->inverse_z)
				vnear = &verts[i];
		const float wmax = vnear->inverse_z;
		if (wmax > 1e-6f)
		{
			const float wmax2 = wmax * wmax;
			const float gx = max(
				fabsf(gradient_uz_x * wmax - vnear->s_over_z * gradient_w_x),
				fabsf(gradient_vz_x * wmax - vnear->t_over_z * gradient_w_x));
			const float gy = max(
				fabsf(gradient_uz_y * wmax - vnear->s_over_z * gradient_w_y),
				fabsf(gradient_vz_y * wmax - vnear->t_over_z * gradient_w_y));
			const float gmax = max(gx, gy);
			if (gmax >= 4.0f * wmax2) surf_mip = 3;
			else if (gmax >= 2.0f * wmax2) surf_mip = 2;
			else if (gmax >= wmax2) surf_mip = 1;
		}
		if (surf_mip >= image->num_mips)
			surf_mip = image->num_mips - 1;
		while (surf_mip + 1 < image->num_mips &&
			(light_width * (16 >> surf_mip) > 256 || light_height * (16 >> surf_mip) > 256))
			++surf_mip;
		surf = sw_get_face_surface(face_index, surf_mip, image, light_cache, face_light_stamp,
			light_min_s, light_min_t, light_width, light_height);
	}

	if (surf != NULL)
	{
		sw_world_patch_surface(surf->pixels, surf->stride_shift);
		draw_face_spans_surf(verts, n, v0, surf, surf_mip, texture_min_s, texture_min_t,
			gradient_uz_x, gradient_uz_y, gradient_vz_x, gradient_vz_y, gradient_w_x, gradient_w_y,
			scan_first, scan_last, top, bottom);
		return;
	}
	if (sw_world_ftb_mask_active && twist_pow2 && theight_pow2)
		sw_world_patch_material(image->pixels, image->src8, image->width, mask_w, mask_h);
	// The fused block kernel carries its light-cell cache and shade row across
	// blocks; shade rows are keyed per (image, light), so reset the carry per
	// face (light_cache content is constant within a face).
	sw_world_blk_ctx.light_prev_idx = -1;
	sw_world_blk_ctx.shade_row = NULL;

	const int face_ikey_step = sw_lrint(gradient_w_x * SW_DEPTH_SCALE);
	const int light_max_s_fixed = ((light_width + 2) << 20) - 1;
	const int light_max_t_fixed = ((light_height + 2) << 20) - 1;
	int left_prev = top, left_cur = top;
	int right_prev = top, right_cur = top;
	float left_x = 0.0f, right_x = 0.0f, left_slope = 0.0f, right_slope = 0.0f;
	int left_ix = 0, right_ix = 0, left_istep = 0, right_istep = 0;
	qboolean edges_fixed = false;
	int y = scan_first;
	while (left_cur != bottom && verts[left_cur].y <= (y + 0.5f))
	{
		left_prev = left_cur;
		left_cur = (left_cur + 1) % n;
	}
	while (right_cur != bottom && verts[right_cur].y <= (y + 0.5f))
	{
		right_prev = right_cur;
		right_cur = (right_cur + n - 1) % n;
	}
	{
		const screen_vertex_t *lp0 = &verts[left_prev], *lp1 = &verts[left_cur];
		const screen_vertex_t *rp0 = &verts[right_prev], *rp1 = &verts[right_cur];
		left_slope = (lp1->y > lp0->y) ? (lp1->x - lp0->x) / (lp1->y - lp0->y) : 0.0f;
		left_x = lp0->x + (lp1->y > lp0->y ? ((y + 0.5f) - lp0->y) * left_slope : 0.0f);
		right_slope = (rp1->y > rp0->y) ? (rp1->x - rp0->x) / (rp1->y - rp0->y) : 0.0f;
		right_x = rp0->x + (rp1->y > rp0->y ? ((y + 0.5f) - rp0->y) * right_slope : 0.0f);
		edges_fixed = fabsf(left_x) < 16000.0f && fabsf(left_slope) < 8192.0f &&
			fabsf(right_x) < 16000.0f && fabsf(right_slope) < 8192.0f;
		if (edges_fixed)
		{
			left_ix = sw_lrint(left_x * 65536.0f);
			left_istep = sw_lrint(left_slope * 65536.0f);
			right_ix = sw_lrint(right_x * 65536.0f);
			right_istep = sw_lrint(right_slope * 65536.0f);
		}
	}
	while (y <= scan_last)
	{
		if (left_cur == bottom && right_cur == bottom && verts[bottom].y < (y + 0.5f) - 1.0f)
			break;
		int phase_last = scan_last;
		if (left_cur != bottom)
			phase_last = min(phase_last, sw_ceil_int(verts[left_cur].y - 0.5f) - 1);
		if (right_cur != bottom)
			phase_last = min(phase_last, sw_ceil_int(verts[right_cur].y - 0.5f) - 1);
		if (phase_last < y)
			phase_last = y;
		for (; y <= phase_last; ++y)
		{
			++sw_stats.bench_world_spans;
			int xa, xb;
			if (edges_fixed)
			{
				const int min_ix = left_ix < right_ix ? left_ix : right_ix;
				const int max_ix = left_ix > right_ix ? left_ix : right_ix;
				xa = ClampI((min_ix + 0x7FFF) >> 16, 0, sw_width - 1);
				xb = ClampI(((max_ix + 0x7FFF) >> 16) - 1, 0, sw_width - 1);
				left_ix += left_istep;
				right_ix += right_istep;
			}
			else
			{
				xa = ClampI(sw_ceil_int(min(left_x, right_x) - 0.5f), 0, sw_width - 1);
				xb = ClampI(sw_ceil_int(max(left_x, right_x) - 0.5f) - 1, 0, sw_width - 1);
			}
			left_x += left_slope;
			right_x += right_slope;
			if (xa > xb)
			{
				if (face_index == sw_dbg_tag_face)
					sw_ri.Con_Printf(PRINT_ALL, "tagface emptyrow bf=%u face=%d y=%d lx=%g rx=%g lp=%d rp=%d lc=%d rc=%d\n",
						sw_stats.bench_frames, face_index, y, left_x - left_slope, right_x - right_slope, left_prev, right_prev, left_cur, right_cur);
				continue;
			}
			const float y_center = (float)y + 0.5f - v0->y;
			const float x_center = (float)xa + 0.5f - v0->x;
			float uz = v0->s_over_z + gradient_uz_x * x_center + gradient_uz_y * y_center;
			float vz = v0->t_over_z + gradient_vz_x * x_center + gradient_vz_y * y_center;
			float w = v0->inverse_z + gradient_w_x * x_center + gradient_w_y * y_center;
			float lsz, ltz;
			if (light_alias)
			{
				lsz = uz;
				ltz = vz;
			}
			else
			{
				lsz = v0->light_s_over_z + gradient_lsz_x * x_center + gradient_lsz_y * y_center;
				ltz = v0->light_t_over_z + gradient_ltz_x * x_center + gradient_ltz_y * y_center;
			}

			uint16_t *const fb_row = sw_color + (size_t)y * sw_width;
			uint32_t *const zb_row = sw_depth + (size_t)y * sw_width;
			int x = xa;
			int remaining = xb - xa + 1;
			if (w <= 0.0f)
			{
				if (face_index == sw_dbg_tag_face)
					sw_ri.Con_Printf(PRINT_ALL, "tagface abort w bf=%u face=%d y=%d x=%d w=%g paint=%d\n",
						sw_stats.bench_frames, face_index, y, x, w, sw_tag_face_paint_count);
				return;
			}
			float iz0 = 1.0f / w;
			float u0 = uz * iz0;
			float v0b = vz * iz0;
			float ls0 = light_alias ? u0 : lsz * iz0;
			float lt0 = light_alias ? v0b : ltz * iz0;
			while (remaining > 0)
			{
				++sw_stats.bench_world_blocks;
				const int block = (x & (SW_WORLD_SPAN_STEP - 1)) ? min(remaining, SW_WORLD_SPAN_STEP - (x & (SW_WORLD_SPAN_STEP - 1))) : min(remaining, SW_WORLD_SPAN_STEP);
				if (w <= 0.0f)
				{
					if (face_index == sw_dbg_tag_face)
						sw_ri.Con_Printf(PRINT_ALL, "tagface abort w bf=%u face=%d y=%d x=%d w=%g paint=%d\n",
							sw_stats.bench_frames, face_index, y, x, w, sw_tag_face_paint_count);
					return;
				}
				const float fblock = (float)block;
				const float w_end = w + gradient_w_x * fblock;
				const float iz1 = 1.0f / max(w_end, 1e-20f);
				const float uz_next = uz + gradient_uz_x * fblock;
				const float vz_next = vz + gradient_vz_x * fblock;
				const float u1 = uz_next * iz1;
				const float v1b = vz_next * iz1;
				const float inv_blk_scale = 65536.0f * SW_INV_WIDTH(block);
				int iu = sw_lrint(u0 * 65536.0f);
				int it = sw_lrint(v0b * 65536.0f);
				const int iu_step = sw_lrint((u1 - u0) * inv_blk_scale);
				const int it_step = sw_lrint((v1b - v0b) * inv_blk_scale);
				// +1 cell bias into the band-packed light map => no per-pixel clamps
				int ils, ilt, ils_step, ilt_step;
				float lsz_next = uz_next, ltz_next = vz_next;
				float ls1 = u1, lt1 = v1b;
				if (light_alias)
				{
					ils = iu - (light_min_s << 16) + (1 << 20);
					ilt = it - (light_min_t << 16) + (1 << 20);
					ils_step = iu_step;
					ilt_step = it_step;
				}
				else
				{
					lsz_next = lsz + gradient_lsz_x * fblock;
					ltz_next = ltz + gradient_ltz_x * fblock;
					ls1 = lsz_next * iz1;
					lt1 = ltz_next * iz1;
					ils = sw_lrint(ls0 * 65536.0f) - (light_min_s << 16) + (1 << 20);
					ilt = sw_lrint(lt0 * 65536.0f) - (light_min_t << 16) + (1 << 20);
					ils_step = sw_lrint((ls1 - ls0) * inv_blk_scale);
					ilt_step = sw_lrint((lt1 - lt0) * inv_blk_scale);
				}
				if (ils > light_max_s_fixed) ils = light_max_s_fixed;
				else if (ils < 0) ils = 0;
				if (ilt > light_max_t_fixed) ilt = light_max_t_fixed;
				else if (ilt < 0) ilt = 0;
				uint32_t ikey = sw_depth_key(w);
				const int ikey_step = face_ikey_step;

			if (sw_world_ftb_mask_active && alpha >= 1.0f && twist_pow2 && theight_pow2)
			{
				uint32_t *const cw = sw_covermask[y];
				if (image->src8 != NULL && !stripe_checker && !alpha_test &&
					sw_dbg_tag_face < 0 && sw_dbg_tag_y < 0 && sw_dbg_tag_x < 0)
				{
					// Fused block kernel: one asm call walks the covermask for the
					// whole block (runs, gaps, mixed words), batch-steps the gradients,
					// and paints through the per-(image,light) shade rows. Bit-exact
					// with the old per-run dispatch (validated differentially offline);
					// the covermask mark collapses to cw |= valid because every
					// in-block empty bit paints (no z-test on this path).
					if (!sw_shade_ready)
						sw_shade_init();
					sw_world_shade_image = image;
					sw_world_blk_ctx = (sw_world_blk_ctx_t){
						fb_row + x, zb_row + x, image->src8, light_cache,
						cw + (x >> 5), image->width, mask_w, mask_h, light_stride,
						block, x & 31,
						iu, it, ils, ilt, iu_step, it_step, ils_step, ilt_step,
						ikey, ikey_step, sw_world_blk_ctx.light_prev_idx,
						sw_world_blk_ctx.shade_row, 0
					};
					sw_world_paint_m8_block_pmmx();
					const unsigned blk_writes = sw_world_blk_ctx.depth_writes;
					const unsigned blk_zrejects = (unsigned)block - blk_writes;
					sw_stats.depth_writes += blk_writes;
					sw_stats.bench_world_zaccepted += blk_writes;
					sw_stats.bench_world_zreject += blk_zrejects;
					sw_stats.bench_pixels_world += (unsigned)block;
					x += block;
				}
				else
				{
				unsigned depth_writes = 0;
				unsigned zrejects = 0;
				int light_prev_idx = -1;
				unsigned light_prev = 0;
				unsigned light_r = 256u, light_g = 256u, light_b = 256u;
				if (!sw_shade_ready)
					sw_shade_init();
				const byte *mul5r = sw_mul5shade[light_r], *mul5b = sw_mul5shade[light_b];
				const byte *mul6g = sw_mul6shade[light_g];
				int i = 0;
				while (i < block)
				{
					int run = min(block - i, 32 - (x & 31));
					const uint32_t runmask = (run == 32) ? 0xFFFFFFFFu : (((1u << run) - 1u) << (x & 31));
					uint32_t *const word = &cw[x >> 5];
					const uint32_t covered = *word & runmask;
					if (covered == runmask)
					{
						zrejects += (unsigned)run; // the z-test would have rejected all of these
						iu += iu_step * run; it += it_step * run; ils += ils_step * run; ilt += ilt_step * run;
						ikey += (uint32_t)(ikey_step * run);
						x += run;
						i += run;
						continue;
					}
					const uint32_t per_px_mask = (covered == 0) ? 0u : covered;
					uint32_t outmask = 0;
					if (covered == 0 && !stripe_checker && !alpha_test && image->src8 == NULL &&
						(sw_dbg_tag_y != y || sw_dbg_tag_x < x || sw_dbg_tag_x >= x + run))
					{
						if (sw_dbg_tag_y != y)
							while (run < block - i)
							{
								const int next_x = x + run;
								const int next_run = min(block - i - run, 32 - (next_x & 31));
								const uint32_t next_mask = next_run == 32 ? 0xFFFFFFFFu :
									(((1u << next_run) - 1u) << (next_x & 31));
								if ((cw[next_x >> 5] & next_mask) != 0)
									break;
								run += next_run;
							}
						{
							sw_world_paint_ctx = (sw_world_paint_ctx_t){
								fb_row + x, zb_row + x, image->pixels, light_cache,
								&sw_mul5shade[0][0], &sw_mul6shade[0][0], mul5r, mul6g, mul5b,
								image->width, mask_w, mask_h, light_stride, run,
								iu, it, ils, ilt, iu_step, it_step, ils_step, ilt_step,
								ikey, ikey_step, light_prev_idx, 0
							};
							sw_world_paint_run_pmmx();
							light_prev_idx = sw_world_paint_ctx.light_prev_idx;
							mul5r = sw_world_paint_ctx.mul5r; mul6g = sw_world_paint_ctx.mul6g;
							mul5b = sw_world_paint_ctx.mul5b;
						}
						iu = sw_world_paint_ctx.iu; it = sw_world_paint_ctx.it;
						ils = sw_world_paint_ctx.ils; ilt = sw_world_paint_ctx.ilt;
						ikey = sw_world_paint_ctx.ikey;
						if (face_index == sw_dbg_tag_face)
						{
							sw_tag_face_paint_last = face_index;
							sw_tag_face_paint_count += run;
						}
						depth_writes += (unsigned)run;
						for (int marked = 0; marked < run; )
						{
							const int mark_x = x + marked;
							const int mark_run = min(run - marked, 32 - (mark_x & 31));
							const uint32_t mark_mask = mark_run == 32 ? 0xFFFFFFFFu :
								(((1u << mark_run) - 1u) << (mark_x & 31));
							cw[mark_x >> 5] |= mark_mask;
							marked += mark_run;
						}
						x += run;
						i += run;
						continue;
					}
					for (int k = 0; k < run; ++k, ++i, ++x)
					{
						const size_t idx = (size_t)x;
						// per-px coverage bit: in a mixed word, only empty bits paint
						const uint32_t bit = 1u << (x & 31);
						if ((per_px_mask & bit) == 0 && (!stripe_checker || ((x >> 1) & 1) == sw_scan_phase))
						{
							const uint16_t texel = image->pixels[((it >> 16) & mask_h) * image->width + ((iu >> 16) & mask_w)];
							// Alpha-test faces (SURF_ALPHA_TEXTURE): texel 0x0000 is the
							// colorkey. Writing it produced a black occluder that also
							// stomped the z-buffer behind genuine geometry.
							if (!alpha_test || texel != 0)
							{
							const int lidx = (int)((unsigned)ilt >> 20) * light_stride + (int)((unsigned)ils >> 20);
							if (lidx != light_prev_idx)
							{
								light_prev_idx = lidx;
								light_prev = light_cache[lidx];
								light_r = (light_prev >> 20) & 1023u;
								light_g = (light_prev >> 10) & 1023u;
								light_b = light_prev & 1023u;
								mul5r = sw_mul5shade[light_r];
								mul6g = sw_mul6shade[light_g];
								mul5b = sw_mul5shade[light_b];
							}
								const uint16_t wpx = (uint16_t)((mul5r[(texel >> 11) & 31u] << 11) |
									(mul6g[(texel >> 5) & 63u] << 5) | mul5b[texel & 31u]);
								if (face_index == sw_dbg_tag_face)
								{
									sw_tag_face_paint_last = face_index;
									++sw_tag_face_paint_count;
								}
								if (sw_dbg_tag_x == x && sw_dbg_tag_y == y)
									sw_ri.Con_Printf(PRINT_ALL, "tagxy worldspan bf=%u face=%d texel=%04x out=%04x key=%u zb=%u light=%08x\n",
										sw_stats.bench_frames, face_index, texel, wpx, ikey, zb_row[idx], light_prev);
								fb_row[idx] = wpx;
								zb_row[idx] = ikey;
								++depth_writes;
								outmask |= bit;
							}
						}
						else
							++zrejects;
						iu += iu_step; it += it_step; ils += ils_step; ilt += ilt_step; ikey += (uint32_t)ikey_step;
					}
					*word |= outmask;
				}
					sw_stats.depth_writes += depth_writes;
					sw_stats.bench_world_zaccepted += depth_writes;
					sw_stats.bench_world_zreject += zrejects;
					sw_stats.bench_pixels_world += (unsigned)block;
				}
			}
			else
			{
				const qboolean use_z_kernel = sw_brush_span_active && alpha >= 1.0f &&
					twist_pow2 && theight_pow2 && !stripe_checker && !alpha_test &&
					(sw_dbg_tag_y != y || sw_dbg_tag_x < x || sw_dbg_tag_x >= x + block);
				if (use_z_kernel)
				{
					if (!sw_shade_ready)
						sw_shade_init();
					sw_world_paint_ctx = (sw_world_paint_ctx_t){
						fb_row + x, zb_row + x, image->pixels, light_cache,
						&sw_mul5shade[0][0], &sw_mul6shade[0][0],
						sw_mul5shade[256], sw_mul6shade[256], sw_mul5shade[256],
						image->width, mask_w, mask_h, light_stride, block,
						iu, it, ils, ilt, iu_step, it_step, ils_step, ilt_step,
						ikey, ikey_step, -1, 0, 0
					};
					sw_world_paint_zrun_pmmx();
					iu = sw_world_paint_ctx.iu; it = sw_world_paint_ctx.it;
					ils = sw_world_paint_ctx.ils; ilt = sw_world_paint_ctx.ilt;
					ikey = sw_world_paint_ctx.ikey;
					sw_stats.bench_mag_world_alpha += sw_world_paint_ctx.mag;
					sw_stats.depth_writes += sw_world_paint_ctx.accepted;
					sw_stats.bench_world_zaccepted += sw_world_paint_ctx.accepted;
					sw_stats.bench_pixels_world += (unsigned)block;
					sw_tag_face_paint_last = face_index;
					sw_tag_face_paint_count += (int)sw_world_paint_ctx.accepted;
					x += block;
				}
				else
				{
					// Preserves the old (255 * alpha_fixed) >> 8 source-alpha scale.
					const int sa_base = (int)((255u * (unsigned)(int)(alpha * 256.0f + 0.5f)) >> 8);
					const unsigned dw = (unsigned)(255 - sa_base);
					for (int i = 0; i < block; ++i, ++x)
					{
						const size_t idx = (size_t)x;
						if (sa_base != 0 && ikey >= zb_row[idx] && (!stripe_checker || ((x >> 1) & 1) == sw_scan_phase))
						{
							int tx, ty;
							if (twist_pow2 && theight_pow2)
							{
								tx = (iu >> 16) & mask_w;
								ty = (it >> 16) & mask_h;
							}
							else
							{
								const float fu = (float)iu * (1.0f / 65536.0f);
								const float fv = (float)it * (1.0f / 65536.0f);
								tx = ((int)floorf(fu) % image->width + image->width) % image->width;
								ty = ((int)floorf(fv) % image->height + image->height) % image->height;
							}
							const uint16_t texel = image->pixels[ty * image->width + tx];
							const uint16_t lit = (face == NULL) ? texel : span_modulate(texel,
								light_cache[(int)((unsigned)ilt >> 20) * light_stride + (int)((unsigned)ils >> 20)]);
							if (lit != 0)
							{
								const uint16_t dst = fb_row[idx];
								const unsigned lr8 = (lit >> 8) & 0xF8u;
								const unsigned lg8 = (lit >> 3) & 0xFCu;
								const unsigned lb8 = (lit << 3) & 0xF8u;
								const unsigned dr8 = (dst >> 8) & 0xF8u;
								const unsigned dg8 = (dst >> 3) & 0xFCu;
								const unsigned db8 = (dst << 3) & 0xF8u;
								const unsigned r = min(255u, ((lr8 * (unsigned)sa_base + dr8 * dw) * 0x8081u) >> 23);
								const unsigned g = min(255u, ((lg8 * (unsigned)sa_base + dg8 * dw) * 0x8081u) >> 23);
								const unsigned bb = min(255u, ((lb8 * (unsigned)sa_base + db8 * dw) * 0x8081u) >> 23);
								const uint16_t apx = SW_RGB565(r, g, bb);
								sw_stats.bench_mag_world_alpha += (apx == 0xF81Fu);
								sw_tag_face_paint_last = face_index;
								++sw_tag_face_paint_count;
								fb_row[idx] = apx;
								if (sa_base == 255 && alpha >= 1.0f)
								{
									zb_row[idx] = ikey;
									++sw_stats.depth_writes;
									++sw_stats.bench_world_zaccepted;
								}
							}
						}
						++sw_stats.bench_pixels_world;
						iu += iu_step; it += it_step; ils += ils_step; ilt += ilt_step; ikey += (uint32_t)ikey_step;
					}
				}
			}
			(void)gradient_w_x;
			uz = uz_next;
			vz = vz_next;
			u0 = u1;
			v0b = v1b;
			if (!light_alias)
			{
				lsz = lsz_next;
				ltz = ltz_next;
				ls0 = ls1;
				lt0 = lt1;
			}
			w = w_end;
			remaining -= block;
			}
			sw_stats.bench_walked_world += (unsigned)(xb - xa + 1);
		}
		if (y > scan_last)
			break;
		qboolean edge_changed = false;
		if (left_cur != bottom && verts[left_cur].y <= (y + 0.5f))
		{
			do {
				left_prev = left_cur;
				left_cur = (left_cur + 1) % n;
			} while (left_cur != bottom && verts[left_cur].y <= (y + 0.5f));
			const screen_vertex_t *lp0 = &verts[left_prev], *lp1 = &verts[left_cur];
			left_slope = (lp1->y > lp0->y) ? (lp1->x - lp0->x) / (lp1->y - lp0->y) : 0.0f;
			left_x = lp0->x + (lp1->y > lp0->y ? ((y + 0.5f) - lp0->y) * left_slope : 0.0f);
			edge_changed = true;
		}
		if (right_cur != bottom && verts[right_cur].y <= (y + 0.5f))
		{
			do {
				right_prev = right_cur;
				right_cur = (right_cur + n - 1) % n;
			} while (right_cur != bottom && verts[right_cur].y <= (y + 0.5f));
			const screen_vertex_t *rp0 = &verts[right_prev], *rp1 = &verts[right_cur];
			right_slope = (rp1->y > rp0->y) ? (rp1->x - rp0->x) / (rp1->y - rp0->y) : 0.0f;
			right_x = rp0->x + (rp1->y > rp0->y ? ((y + 0.5f) - rp0->y) * right_slope : 0.0f);
			edge_changed = true;
		}
		if (edge_changed)
		{
			edges_fixed = fabsf(left_x) < 16000.0f && fabsf(left_slope) < 8192.0f &&
				fabsf(right_x) < 16000.0f && fabsf(right_slope) < 8192.0f;
			if (edges_fixed)
			{
				left_ix = sw_lrint(left_x * 65536.0f);
				left_istep = sw_lrint(left_slope * 65536.0f);
				right_ix = sw_lrint(right_x * 65536.0f);
				right_istep = sw_lrint(right_slope * 65536.0f);
			}
		}
	}
	++sw_stats.triangles;
}

static void raster_triangle(const screen_vertex_t a, const screen_vertex_t b, const screen_vertex_t c,
	const sw_image_t *image, const sw_bsp_t *bsp, const dface_t *face,
	const float texture_min_s, const float texture_min_t, const int light_width, const int light_height,
	const float alpha)
{
	if (!screen_vertex_valid(a) || !screen_vertex_valid(b) || !screen_vertex_valid(c))
		return;
	const float area = edge(a, b, c.x, c.y);
	if (!isfinite(area) || fabsf(area) < 0.0001f || image == NULL)
		return;
	const float inverse_area = 1.0f / area;
	const int min_x = ClampI((int)floorf(min(a.x, min(b.x, c.x))), 0, sw_width - 1);
	const int max_x = ClampI((int)ceilf(max(a.x, max(b.x, c.x))), 0, sw_width - 1);
	const int min_y = ClampI((int)floorf(min(a.y, min(b.y, c.y))), 0, sw_height - 1);
	const int max_y = ClampI((int)ceilf(max(a.y, max(b.y, c.y))), 0, sw_height - 1);
	sw_stats.bench_walked_world += (unsigned)((max_x - min_x + 1) * (max_y - min_y + 1));
	for (int y = min_y; y <= max_y; ++y)
	{
		for (int x = min_x; x <= max_x; ++x)
		{
			const float px = x + 0.5f;
			const float py = y + 0.5f;
			const float wa = edge(b, c, px, py) * inverse_area;
			const float wb = edge(c, a, px, py) * inverse_area;
			const float wc = edge(a, b, px, py) * inverse_area;
			if (wa < 0.0f || wb < 0.0f || wc < 0.0f)
				continue;
			++sw_stats.bench_pixels_world;
			const float inverse_z = wa * a.inverse_z + wb * b.inverse_z + wc * c.inverse_z;
			if (inverse_z <= 0.0f)
				continue;
			const float z = 1.0f / inverse_z;
			const float s = (wa * a.s_over_z + wb * b.s_over_z + wc * c.s_over_z) * z;
			const float t = (wa * a.t_over_z + wb * b.t_over_z + wc * c.t_over_z) * z;
			const float light_s = (wa * a.light_s_over_z + wb * b.light_s_over_z + wc * c.light_s_over_z) * z;
			const float light_t = (wa * a.light_t_over_z + wb * b.light_t_over_z + wc * c.light_t_over_z) * z;
			const int tx = ((int)floorf(s) % image->width + image->width) % image->width;
			const int ty = ((int)floorf(t) % image->height + image->height) % image->height;
			float red, green, blue;
			lightmap_color(bsp, face, light_s, light_t, texture_min_s, texture_min_t, light_width, light_height, &red, &green, &blue);
			byte brush_alpha;
			const uint16_t color = modulate(image->pixels[ty * image->width + tx], red, green, blue, alpha, &brush_alpha);
			SW_PutPixel(x, y, inverse_z, color, brush_alpha, alpha >= 1.0f && brush_alpha == 255, false);
		}
	}
	++sw_stats.triangles;
}

static sw_image_t *texture_animation(const sw_bsp_t *bsp, const int root,
	const int entity_frame, int *frame_count)
{
	if (bsp->texinfo_images[root] == NULL)
	{
		*frame_count = 1;
		return NULL;
	}
	int count = 1;
	int current = root;
	while (count < bsp->num_texinfo)
	{
		const int next = LittleLong(bsp->texinfo[current].nexttexinfo);
		if (next == -1 || next == root)
			break;
		current = next;
		++count;
	}
	*frame_count = count;
	if (count == 1)
		return bsp->texinfo_images[root];
	int frame = entity_frame;
	if (LittleLong(bsp->texinfo[root].flags) & SURF_ANIMSPEED)
		frame = (int)(sw_refdef.time * bsp->texinfo_images[root]->num_frames);
	frame = ((frame % count) + count) % count;
	current = root;
	for (int i = 0; i < frame; ++i)
	{
		const int next = LittleLong(bsp->texinfo[current].nexttexinfo);
		if (next == -1 || next == root)
			break;
		current = next;
	}
	return bsp->texinfo_images[current];
}

static float quake_surface_amount(void)
{
	static cvar_t *quake_amount;
	if (quake_amount == NULL)
		quake_amount = sw_ri.Cvar_Get("quake_amount", "0", 0);
	if (quake_amount == NULL || !isfinite(quake_amount->value))
		return 0.0f;
	return Clamp(quake_amount->value, -1000.0f, 1000.0f) * 0.05f;
}

// Translucent world faces (world and inline models) deferred from draw_face
// until after sky/entities; bounds-checked, overflow draws immediately.
typedef struct sw_deferred_face_s {
	const sw_bsp_t *bsp;
	int face_index;
	vec3_t origin;
	int entity_frame;
} sw_deferred_face_t;
#define SW_MAX_DEFERRED_FACES 1024
static sw_deferred_face_t sw_deferred_faces[SW_MAX_DEFERRED_FACES];
static int sw_deferred_face_count;
static qboolean sw_deferral_bypass;

static void sw_tag_report_face(const screen_vertex_t *verts, const int n, const sw_image_t *image,
	const int face_index, const int flags)
{
	if (sw_dbg_tag_x < 0 || sw_dbg_tag_y < 0)
		return;
	const float px = sw_dbg_tag_x + 0.5f, py = sw_dbg_tag_y + 0.5f;
	qboolean neg = false, pos = false;
	for (int i = 0; i < n; ++i)
	{
		const float e = edge(verts[i], verts[(i + 1) % n], px, py);
		neg |= e < 0.0f;
		pos |= e > 0.0f;
	}
	if (neg && pos)
	{
		// Convex test failed; still report faces whose bbox contains the pixel
		// (degenerate/non-convex fan triangles can paint it anyway).
		float minx = verts[0].x, maxx = verts[0].x, miny = verts[0].y, maxy = verts[0].y;
		qboolean wild = false;
		for (int i = 1; i < n; ++i)
		{
			minx = min(minx, verts[i].x); maxx = max(maxx, verts[i].x);
			miny = min(miny, verts[i].y); maxy = max(maxy, verts[i].y);
		}
		for (int i = 0; i < n; ++i)
			wild |= !isfinite(verts[i].x) || !isfinite(verts[i].y) || !isfinite(verts[i].inverse_z) ||
				fabsf(verts[i].x) > 1e6f || fabsf(verts[i].y) > 1e6f || verts[i].inverse_z > 0.02f;
		if (wild || (px >= minx && px <= maxx && py >= miny && py <= maxy))
			sw_ri.Con_Printf(PRINT_ALL, "tagxy worldface-bbox bf=%u face=%d tex=%s n=%d wild=%d w=(%g %g %g) v0=(%g,%g) v1=(%g,%g) v2=(%g,%g)\n",
				sw_stats.bench_frames, face_index, image != NULL ? image->name : "?", n, (int)wild,
				verts[0].inverse_z, verts[1].inverse_z, verts[2].inverse_z,
				verts[0].x, verts[0].y, verts[1].x, verts[1].y, verts[2].x, verts[2].y);
		return;
	}
	sw_ri.Con_Printf(PRINT_ALL, "tagxy worldface bf=%u face=%d tex=%s flags=%x w0=%g w1=%g w2=%g\n",
		sw_stats.bench_frames, face_index, image != NULL ? image->name : "?", flags,
		verts[0].inverse_z, verts[1].inverse_z, verts[2].inverse_z);
}

// Shared per-frame BSP world vertex transform + projection cache: adjacent
// faces share vertices 3-6x, so caching (vx,vy,vz,sx,sy,inv_z,outcode) by
// bsp vertex index avoids redundant dot products and 1/z divides.
typedef struct sw_bsp_vcache_s {
	float vx, vy, vz;
	float sx, sy, inv_z;
	unsigned stamp;
	byte outcode;
} sw_bsp_vcache_t;
static sw_bsp_vcache_t *sw_bsp_vcache;
static int sw_bsp_vcache_count;
static const sw_bsp_t *sw_bsp_vcache_bsp;
static unsigned sw_bsp_vcache_stamp;

static void draw_face(const sw_bsp_t *bsp, const int face_index, const vec3_t origin, const int entity_frame)
{
	if (face_index < 0 || face_index >= bsp->num_faces)
		return;
	sw_dbg_tag_src = face_index;
	++sw_stats.bench_world_faces;
	const dface_t *face = &bsp->faces[face_index];
	const int first_edge = LittleLong(face->firstedge);
	const int edge_count = LittleShort(face->numedges);
	const int texinfo_index = LittleShort(face->texinfo);
	if (edge_count < 3 || edge_count > SW_MAX_FACE_VERTS || first_edge < 0 ||
		first_edge > bsp->num_surfedges - edge_count || texinfo_index < 0 || texinfo_index >= bsp->num_texinfo)
		return;
	const texinfo_t *texture = &bsp->texinfo[texinfo_index];
	const int flags = LittleLong(texture->flags);
	if (flags & (SURF_NODRAW | SURF_SKY))
		return;
	// Translucent world faces blend but write no depth, so they must render
	// LAST (after sky and entities); in the BSP walk they would paint over
	// whatever shows through them. Defer them to the post-entity flush.
	if (!sw_deferral_bypass && (flags & (SURF_TRANS33 | SURF_TRANS66)) &&
		sw_deferred_face_count < SW_MAX_DEFERRED_FACES)
	{
		sw_deferred_face_t *entry = &sw_deferred_faces[sw_deferred_face_count++];
		entry->bsp = bsp;
		entry->face_index = face_index;
		VectorCopy(origin, entry->origin);
		entry->entity_frame = entity_frame;
		return;
	}
	if ((flags & (SURF_TRANS33 | SURF_TRANS66 | SURF_ALPHA_TEXTURE | SURF_WARP | SURF_UNDULATE)) == 0)
	{
		// Opaque, non-warped faces are single-sided (GL culls with gl_cull=1):
		// a viewer strictly behind the plane sees nothing. Translucent and
		// wobbling surfaces stay two-sided: visible from the back half-space.
		const dplane_t *plane = &bsp->planes[little_ushort(face->planenum)];
		float nx = LittleFloat(plane->normal[0]);
		float ny = LittleFloat(plane->normal[1]);
		float nz = LittleFloat(plane->normal[2]);
		float pdist = LittleFloat(plane->dist);
		if (LittleShort(face->side))
		{
			nx = -nx; ny = -ny; nz = -nz; pdist = -pdist;
		}
		const float pos = nx * (sw_refdef.vieworg[0] - origin[0]) +
			ny * (sw_refdef.vieworg[1] - origin[1]) +
			nz * (sw_refdef.vieworg[2] - origin[2]) - pdist;
		if (pos < -0.01f)
			return;
	}
	// Frustum reject via the baked bounding sphere before any per-vertex
	// transform/clip/project work. Conservative: the sphere bounds every
	// packet vertex, so a fully-outside sphere proves no pixel can land on
	// screen. SURF_UNDULATE displaces Z by at most 3.0 units (pad radius by 4).
	if ((flags & SURF_QUAKE) == 0 && bsp->packets != NULL)
	{
		const sw_face_packet_t *pkt = &bsp->packets[face_index];
		if (pkt->verts != NULL)
		{
			const vec3_t center = {
				pkt->center[0] + origin[0],
				pkt->center[1] + origin[1],
				pkt->center[2] + origin[2]
			};
			const float pad = (flags & SURF_UNDULATE) ? 4.0f : 0.0f;
			if (sphere_outside_frustum(center, pkt->radius + pad))
				return;
		}
	}
	int animation_frames = 1;
	const sw_image_t *image;
	if (LittleLong(texture->nexttexinfo) == -1)
		image = bsp->texinfo_images[texinfo_index];
	else
		image = texture_animation(bsp, texinfo_index, entity_frame, &animation_frames);
	if (image == NULL)
		return;
	const sw_face_packet_t *packet = bsp->packets != NULL ? &bsp->packets[face_index] : NULL;
	const qboolean static_world_fast = packet != NULL && packet->verts != NULL &&
		packet->num_verts == edge_count &&
		origin[0] == 0.0f && origin[1] == 0.0f && origin[2] == 0.0f &&
		(flags & (SURF_UNDULATE | SURF_QUAKE | SURF_WARP | SURF_FLOWING)) == 0;
	const float quake_amount = static_world_fast ? 0.0f : ((flags & SURF_QUAKE) ? quake_surface_amount() : 0.0f);
	const float flowing_scroll = static_world_fast ? 0.0f : ((flags & SURF_FLOWING) ?
		-64.0f * (sw_refdef.time * 0.5f - floorf(sw_refdef.time * 0.5f)) : 0.0f);
	sw_vertex_t view_vertices[SW_MAX_FACE_VERTS];
	screen_vertex_t projected[SW_MAX_FACE_VERTS + 2];
	int clipped_count = 0;
	int light_width;
	int light_height;
	float minimum_s = FLT_MAX;
	float minimum_t = FLT_MAX;
	float maximum_s = -FLT_MAX;
	float maximum_t = -FLT_MAX;
	if (static_world_fast)
	{
		const float vox = sw_refdef.vieworg[0];
		const float voy = sw_refdef.vieworg[1];
		const float voz = sw_refdef.vieworg[2];
		const float frx = view_right[0], fry = view_right[1], frz = view_right[2];
		const float fux = view_up[0], fuy = view_up[1], fuz = view_up[2];
		const float ffx = view_forward[0], ffy = view_forward[1], ffz = view_forward[2];
		const float cx = sw_refdef.x + sw_refdef.width * 0.5f;
		const float cy = sw_refdef.y + sw_refdef.height * 0.5f;
		const float fw = (float)sw_width;
		const float fh = (float)sw_height;
		minimum_s = packet->light_min_s;
		minimum_t = packet->light_min_t;
		light_width = packet->light_width;
		light_height = packet->light_height;
		const ushort *const vidx = packet->vert_indices;
		const qboolean use_vcache = vidx != NULL && bsp == sw_bsp_vcache_bsp && sw_bsp_vcache != NULL;
		if (use_vcache)
		{
			const unsigned stamp = sw_bsp_vcache_stamp;
			const float *pv = packet->verts;
			int inside_count = 0;
			byte oc_all = 0xFF;
			sw_bsp_vcache_t *miss_vc[SW_MAX_FACE_VERTS];
			int miss_count = 0;
			for (int i = 0; i < edge_count; ++i, pv += 5)
			{
				const int vi = vidx[i];
				sw_bsp_vcache_t *vc = &sw_bsp_vcache[vi];
				if (vc->stamp != stamp)
				{
					vc->stamp = stamp;
					const float dx = pv[0] - vox;
					const float dy = pv[1] - voy;
					const float dz = pv[2] - voz;
					const float vz = dx * ffx + dy * ffy + dz * ffz;
					const float vx = dx * frx + dy * fry + dz * frz;
					const float vy = dx * fux + dy * fuy + dz * fuz;
					vc->vx = vx;
					vc->vy = vy;
					vc->vz = vz;
					if (vz < SW_NEAR_CLIP)
					{
						vc->outcode = 16;
						vc->inv_z = 0.0f;
					}
					else
					{
						miss_vc[miss_count++] = vc;
						continue;
					}
				}
				const byte oc = vc->outcode;
				oc_all &= oc;
				if ((oc & 16) == 0)
					++inside_count;
			}
			if (miss_count > 0)
			{
				if (miss_count >= 2 && miss_count <= 8)
				{
					float zp[8];
					zp[0] = miss_vc[0]->vz;
					for (int m = 1; m < miss_count; ++m)
						zp[m] = zp[m - 1] * miss_vc[m]->vz;
					float inv_acc = 1.0f / zp[miss_count - 1];
					for (int m = miss_count - 1; m >= 0; --m)
					{
						sw_bsp_vcache_t *vc = miss_vc[m];
						const float iz = (m > 0) ? (zp[m - 1] * inv_acc) : inv_acc;
						inv_acc *= vc->vz;
						const float sx = cx + vc->vx * projection_x * iz;
						const float sy = cy - vc->vy * projection_y * iz;
						vc->inv_z = iz;
						vc->sx = sx;
						vc->sy = sy;
						byte oc = 0;
						if (sx < 0.0f) oc |= 1;
						else if (sx >= fw) oc |= 2;
						if (sy < 0.0f) oc |= 4;
						else if (sy >= fh) oc |= 8;
						vc->outcode = oc;
						oc_all &= oc;
					}
				}
				else
				{
					for (int m = 0; m < miss_count; ++m)
					{
						sw_bsp_vcache_t *vc = miss_vc[m];
						const float iz = 1.0f / vc->vz;
						const float sx = cx + vc->vx * projection_x * iz;
						const float sy = cy - vc->vy * projection_y * iz;
						vc->inv_z = iz;
						vc->sx = sx;
						vc->sy = sy;
						byte oc = 0;
						if (sx < 0.0f) oc |= 1;
						else if (sx >= fw) oc |= 2;
						if (sy < 0.0f) oc |= 4;
						else if (sy >= fh) oc |= 8;
						vc->outcode = oc;
						oc_all &= oc;
					}
				}
				inside_count += miss_count;
			}
			if (inside_count == 0 || (oc_all & 15) != 0)
				return;
			pv = packet->verts;
			if (inside_count == edge_count)
			{
				clipped_count = edge_count;
				for (int i = 0; i < edge_count; ++i, pv += 5)
				{
					const sw_bsp_vcache_t *vc = &sw_bsp_vcache[vidx[i]];
					const float iz = vc->inv_z;
					projected[i].x = vc->sx;
					projected[i].y = vc->sy;
					projected[i].inverse_z = iz;
					projected[i].s_over_z = pv[3] * iz;
					projected[i].t_over_z = pv[4] * iz;
					projected[i].light_s_over_z = projected[i].s_over_z;
					projected[i].light_t_over_z = projected[i].t_over_z;
				}
			}
			else
			{
				for (int i = 0; i < edge_count; ++i, pv += 5)
				{
					const sw_bsp_vcache_t *vc = &sw_bsp_vcache[vidx[i]];
					view_vertices[i].x = vc->vx;
					view_vertices[i].y = vc->vy;
					view_vertices[i].z = vc->vz;
					view_vertices[i].s = pv[3];
					view_vertices[i].t = pv[4];
					view_vertices[i].light_s = pv[3];
					view_vertices[i].light_t = pv[4];
				}
				sw_vertex_t clipped[SW_MAX_FACE_VERTS + 2];
				clipped_count = clip_near(view_vertices, edge_count, clipped);
				if (clipped_count < 3)
					return;
				for (int i = 0; i < clipped_count; ++i)
					projected[i] = project(clipped[i]);
			}
		}
		else
		{
			int inside_count = 0;
			const float *pv = packet->verts;
			for (int i = 0; i < edge_count; ++i, pv += 5)
			{
				const float dx = pv[0] - vox;
				const float dy = pv[1] - voy;
				const float dz = pv[2] - voz;
				const float vz = dx * ffx + dy * ffy + dz * ffz;
				view_vertices[i].x = dx * frx + dy * fry + dz * frz;
				view_vertices[i].y = dx * fux + dy * fuy + dz * fuz;
				view_vertices[i].z = vz;
				view_vertices[i].s = pv[3];
				view_vertices[i].t = pv[4];
				view_vertices[i].light_s = pv[3];
				view_vertices[i].light_t = pv[4];
				if (vz >= SW_NEAR_CLIP)
					++inside_count;
			}
			if (inside_count == 0)
				return;
			if (inside_count == edge_count)
			{
				clipped_count = edge_count;
				for (int i = 0; i < edge_count; ++i)
				{
					const float iz = 1.0f / view_vertices[i].z;
					projected[i].x = cx + view_vertices[i].x * projection_x * iz;
					projected[i].y = cy - view_vertices[i].y * projection_y * iz;
					projected[i].inverse_z = iz;
					projected[i].s_over_z = view_vertices[i].s * iz;
					projected[i].t_over_z = view_vertices[i].t * iz;
					projected[i].light_s_over_z = projected[i].s_over_z;
					projected[i].light_t_over_z = projected[i].t_over_z;
				}
			}
			else
			{
				sw_vertex_t clipped[SW_MAX_FACE_VERTS + 2];
				clipped_count = clip_near(view_vertices, edge_count, clipped);
				if (clipped_count < 3)
					return;
				for (int i = 0; i < clipped_count; ++i)
					projected[i] = project(clipped[i]);
			}
		}
	}
	else if (packet == NULL || packet->verts == NULL || packet->num_verts != edge_count)
	{
	for (int i = 0; i < edge_count; ++i)
	{
		const int surface_edge = LittleLong(bsp->surfedges[first_edge + i]);
		if (surface_edge == INT_MIN)
			return;
		const int edge_index = abs(surface_edge);
		if (edge_index >= bsp->num_edges)
			return;
		const int vertex_index = little_ushort(bsp->edges[edge_index].v[surface_edge >= 0 ? 0 : 1]);
		if (vertex_index < 0 || vertex_index >= bsp->num_vertices)
			return;
		vec3_t local;
		vec3_t point;
		for (int axis = 0; axis < 3; ++axis)
		{
			local[axis] = LittleFloat(bsp->vertices[vertex_index].point[axis]);
			point[axis] = local[axis] + origin[axis];
			if (!isfinite(point[axis]))
				return;
		}
		// Texture and lightmap coordinates belong to the model's local BSP
		// geometry; translating a brush model must move its position only, not
		// swim its texture or shift its quantized lightmap minima.
		const float base_s = local[0] * LittleFloat(texture->vecs[0][0]) +
			local[1] * LittleFloat(texture->vecs[0][1]) + local[2] * LittleFloat(texture->vecs[0][2]) +
			LittleFloat(texture->vecs[0][3]);
		const float base_t = local[0] * LittleFloat(texture->vecs[1][0]) +
			local[1] * LittleFloat(texture->vecs[1][1]) + local[2] * LittleFloat(texture->vecs[1][2]) +
			LittleFloat(texture->vecs[1][3]);
		if (!isfinite(base_s) || !isfinite(base_t))
			return;
		if (flags & SURF_UNDULATE)
			point[2] += turbsin[TURBSIN_V0(local[0], local[1], sw_refdef.time)] * 0.25f +
				turbsin[TURBSIN_V1(local[0], local[1], sw_refdef.time)] * 0.125f;
		if (quake_amount != 0.0f)
			point[2] += turbsin[TURBSIN_V0(local[0], local[1], sw_refdef.time)] * quake_amount * 0.5f +
				turbsin[TURBSIN_V1(local[0], local[1], sw_refdef.time)] * quake_amount * 0.25f;
		float s = base_s + flowing_scroll;
		float t = base_t;
		if (flags & SURF_WARP)
		{
			s = (base_s + turbsin[(int)((base_t * 0.125f + sw_refdef.time) * TURBSCALE) & 255] +
				flowing_scroll) * image->width / 64.0f;
			t = (base_t + turbsin[(int)((base_s * 0.125f + sw_refdef.time) * TURBSCALE) & 255]) *
				image->height / 64.0f;
		}
		minimum_s = min(minimum_s, base_s);
		minimum_t = min(minimum_t, base_t);
		maximum_s = max(maximum_s, base_s);
		maximum_t = max(maximum_t, base_t);
		view_vertices[i] = world_to_view(point, s, t);
		view_vertices[i].light_s = base_s;
		view_vertices[i].light_t = base_t;
	}
	minimum_s = floorf(minimum_s / 16.0f) * 16.0f;
	minimum_t = floorf(minimum_t / 16.0f) * 16.0f;
	{
		const float light_width_value = (ceilf(maximum_s / 16.0f) * 16.0f - minimum_s) / 16.0f + 1.0f;
		const float light_height_value = (ceilf(maximum_t / 16.0f) * 16.0f - minimum_t) / 16.0f + 1.0f;
		if (!isfinite(light_width_value) || !isfinite(light_height_value) ||
			light_width_value < 1.0f || light_height_value < 1.0f ||
			light_width_value > 4096.0f || light_height_value > 4096.0f)
			return;
		light_width = (int)light_width_value;
		light_height = (int)light_height_value;
	}
	}
	else // E58: baked render packet available
	{
		const float vox = sw_refdef.vieworg[0] - origin[0];
		const float voy = sw_refdef.vieworg[1] - origin[1];
		const float voz = sw_refdef.vieworg[2] - origin[2];
		const float frx = view_right[0], fry = view_right[1], frz = view_right[2];
		const float fux = view_up[0], fuy = view_up[1], fuz = view_up[2];
		const float ffx = view_forward[0], ffy = view_forward[1], ffz = view_forward[2];
		const float wscale = (float)image->width * (1.0f / 64.0f);
		const float hscale = (float)image->height * (1.0f / 64.0f);
		const float cur_time = sw_refdef.time;
		const qboolean is_undulate = (flags & SURF_UNDULATE) != 0;
		const qboolean is_warp = (flags & SURF_WARP) != 0;
		const qboolean has_quake = quake_amount != 0.0f;
		int inside_count = 0;
		const float *pv = packet->verts;
		for (int i = 0; i < edge_count; ++i, pv += 5)
		{
			const float px = pv[0];
			const float py = pv[1];
			float pz = pv[2];
			const float base_s = pv[3];
			const float base_t = pv[4];
			if (is_undulate)
				pz += turbsin[TURBSIN_V0(px, py, cur_time)] * 0.25f +
					turbsin[TURBSIN_V1(px, py, cur_time)] * 0.125f;
			if (has_quake)
				pz += turbsin[TURBSIN_V0(px, py, cur_time)] * quake_amount * 0.5f +
					turbsin[TURBSIN_V1(px, py, cur_time)] * quake_amount * 0.25f;
			float s = base_s + flowing_scroll;
			float t = base_t;
			if (is_warp)
			{
				s = (s + turbsin[(int)((base_t * 0.125f + cur_time) * TURBSCALE) & 255]) * wscale;
				t = (base_t + turbsin[(int)((base_s * 0.125f + cur_time) * TURBSCALE) & 255]) * hscale;
			}
			const float dx = px - vox;
			const float dy = py - voy;
			const float dz = pz - voz;
			const float vz = dx * ffx + dy * ffy + dz * ffz;
			view_vertices[i].x = dx * frx + dy * fry + dz * frz;
			view_vertices[i].y = dx * fux + dy * fuy + dz * fuz;
			view_vertices[i].z = vz;
			view_vertices[i].s = s;
			view_vertices[i].t = t;
			view_vertices[i].light_s = base_s;
			view_vertices[i].light_t = base_t;
			if (vz >= SW_NEAR_CLIP)
				++inside_count;
		}
		if (inside_count == 0)
			return;
		minimum_s = packet->light_min_s;
		minimum_t = packet->light_min_t;
		light_width = packet->light_width;
		light_height = packet->light_height;
		if (inside_count == edge_count && edge_count <= 8)
		{
			// Montgomery batch inversion: invert all edge_count vertex depths with 1 fdiv!
			float zprod[SW_MAX_FACE_VERTS];
			zprod[0] = view_vertices[0].z;
			for (int i = 1; i < edge_count; ++i)
				zprod[i] = zprod[i - 1] * view_vertices[i].z;
			float inv_acc = 1.0f / zprod[edge_count - 1];
			const float cx = sw_refdef.x + sw_refdef.width * 0.5f;
			const float cy = sw_refdef.y + sw_refdef.height * 0.5f;
			const float fw = (float)sw_width;
			const float fh = (float)sw_height;
			byte oc_all = 0xFF;
			for (int i = edge_count - 1; i >= 0; --i)
			{
				const float iz = (i > 0) ? (zprod[i - 1] * inv_acc) : inv_acc;
				inv_acc *= view_vertices[i].z;
				const float sx = cx + view_vertices[i].x * projection_x * iz;
				const float sy = cy - view_vertices[i].y * projection_y * iz;
				projected[i].x = sx;
				projected[i].y = sy;
				projected[i].inverse_z = iz;
				projected[i].s_over_z = view_vertices[i].s * iz;
				projected[i].t_over_z = view_vertices[i].t * iz;
				projected[i].light_s_over_z = view_vertices[i].light_s * iz;
				projected[i].light_t_over_z = view_vertices[i].light_t * iz;
				byte oc = 0;
				if (sx < 0.0f) oc |= 1;
				else if (sx >= fw) oc |= 2;
				if (sy < 0.0f) oc |= 4;
				else if (sy >= fh) oc |= 8;
				oc_all &= oc;
			}
			if (oc_all != 0)
				return;
			clipped_count = edge_count;
		}
	}
	if (!static_world_fast && clipped_count == 0)
	{
		sw_vertex_t clipped[SW_MAX_FACE_VERTS + 2];
		clipped_count = clip_near(view_vertices, edge_count, clipped);
		if (clipped_count < 3)
			return;
		for (int i = 0; i < clipped_count; ++i)
			projected[i] = project(clipped[i]);
	}
	float alpha = 1.0f;
	if (flags & SURF_TRANS33)
		alpha = 0.33f;
	else if (flags & SURF_TRANS66)
		alpha = 0.66f;
	const dface_t *lighting_face = (flags & SURF_FULLBRIGHT) ? NULL : face;
	if (sw_dbg_tag_x >= 0 && sw_dbg_tag_y >= 0)
		sw_tag_report_face(projected, clipped_count, image, face_index, flags);
	const qboolean tag_this_face = (face_index == sw_dbg_tag_face);
	if (sw_spans_enabled_frame &&
		(lighting_face == NULL || (light_width <= SW_LIGHT_CACHE_MAX && light_height <= SW_LIGHT_CACHE_MAX)))
		draw_face_spans(projected, clipped_count, image, bsp, lighting_face, minimum_s,
			minimum_t, light_width, light_height, alpha, face_index,
			(flags & SURF_ALPHA_TEXTURE) != 0, static_world_fast);
	else
	{
		sw_tag_face_paint_count = 0;
		for (int i = 1; i + 1 < clipped_count; ++i)
		{
			if (sw_dbg_tag_x >= 0 && sw_dbg_tag_y >= 0)
			{
				const float px = sw_dbg_tag_x + 0.5f, py = sw_dbg_tag_y + 0.5f;
				const screen_vertex_t a = projected[0], b = projected[i], c = projected[i + 1];
				const float e0 = edge(a, b, px, py), e1 = edge(b, c, px, py), e2 = edge(c, a, px, py);
				if (!((e0 < 0.0f || e1 < 0.0f || e2 < 0.0f) && (e0 > 0.0f || e1 > 0.0f || e2 > 0.0f)))
					sw_ri.Con_Printf(PRINT_ALL, "tagxy worldtri bf=%u face=%d tri=%d v0=(%g,%g,w=%g) v1=(%g,%g,w=%g) v2=(%g,%g,w=%g)\n",
						sw_stats.bench_frames, face_index, i, a.x, a.y, a.inverse_z, b.x, b.y, b.inverse_z, c.x, c.y, c.inverse_z);
			}
			raster_triangle(projected[0], projected[i], projected[i + 1], image,
				bsp, lighting_face, minimum_s, minimum_t, light_width, light_height, alpha);
		}
		sw_tag_face_paint_count = -1; // naive path: paints via SW_PutPixel (see tagxy lines)
	}
	if (tag_this_face)
		sw_ri.Con_Printf(PRINT_ALL, "tagface bf=%u face=%d painted=%d\n",
			sw_stats.bench_frames, face_index, sw_tag_face_paint_count);
	if (animation_frames > 1) ++sw_stats.animated_faces;
	if (flags & SURF_FLOWING) ++sw_stats.flowing_faces;
	if (flags & SURF_WARP) ++sw_stats.turbulent_faces;
	if (flags & SURF_UNDULATE) ++sw_stats.undulate_faces;
	if (quake_amount != 0.0f) ++sw_stats.quake_faces;
	++sw_stats.world_faces;
}

static int point_leaf(const sw_bsp_t *bsp, const vec3_t point)
{
	int node_index = 0;
	int steps = 0;
	while (node_index >= 0)
	{
		if (node_index >= bsp->num_nodes || ++steps > bsp->num_nodes)
			return 0;
		const dnode_t *node = &bsp->nodes[node_index];
		const int plane_index = LittleLong(node->planenum);
		if (plane_index < 0 || plane_index >= bsp->num_planes)
			return 0;
		const dplane_t *plane = &bsp->planes[plane_index];
		const float distance = point[0] * LittleFloat(plane->normal[0]) + point[1] * LittleFloat(plane->normal[1]) +
			point[2] * LittleFloat(plane->normal[2]) - LittleFloat(plane->dist);
		node_index = LittleLong(node->children[distance >= 0.0f ? 0 : 1]);
	}
	return -1 - node_index;
}

static byte sw_pvs_row[(MAX_MAP_LEAFS + 7) / 8];
static const sw_bsp_t *pvs_cache_bsp;
static int pvs_cache_cluster;
static qboolean pvs_cache_has_areabits;
static byte pvs_cache_areabits[MAX_MAP_AREAS / 8];

void SW_PvsCacheInvalidate(void)
{
	pvs_cache_bsp = NULL;
}
static byte sw_visible_faces[MAX_MAP_FACES];

static qboolean decompress_pvs_row(const sw_bsp_t *bsp, const int view_cluster,
	byte *output, int *clusters_out)
{
	if (view_cluster < 0 || bsp->visibility_length < 4)
		return false;
	const int clusters = read_little_int(bsp->visibility);
	if (clusters <= 0 || clusters > (bsp->visibility_length - 4) / 8 ||
		clusters > MAX_MAP_LEAFS || view_cluster >= clusters)
		return false;
	int offset = read_little_int(bsp->visibility + 4 + view_cluster * 8);
	if (offset < 0 || offset >= bsp->visibility_length)
		return false;
	int written = 0;
	const int row = (clusters + 7) / 8;
	while (written < row && offset < bsp->visibility_length)
	{
		const byte value = bsp->visibility[offset++];
		if (value != 0)
			output[written++] = value;
		else
		{
			if (offset >= bsp->visibility_length)
				return false;
			const int run = bsp->visibility[offset++];
			if (run <= 0 || run > row - written)
				return false;
			memset(output + written, 0, (size_t)run);
			written += run;
		}
	}
	if (written != row)
		return false;
	*clusters_out = clusters;
	return true;
}

static void rotate_sky_direction(const vec3_t input, vec3_t output)
{
	vec3_t axis = { sw_sky_axis[0], sw_sky_axis[1], sw_sky_axis[2] };
	const float length_squared = dot3(axis, axis);
	if (sw_sky_rotate == 0.0f || !isfinite(length_squared) || length_squared < 0.000001f)
	{
		VectorCopy(input, output);
		return;
	}
	const float inverse_length = 1.0f / sqrtf(length_squared);
	VectorScale(axis, inverse_length, axis);
	const float angle = sw_refdef.time * sw_sky_rotate * (float)M_PI / 180.0f;
	const float cosine = cosf(angle);
	const float sine = -sinf(angle);
	vec3_t cross;
	CrossProduct(axis, input, cross);
	const float along_axis = dot3(axis, input) * (1.0f - cosine);
	for (int component = 0; component < 3; ++component)
		output[component] = input[component] * cosine + cross[component] * sine + axis[component] * along_axis;
}

static int sky_coordinates(const vec3_t direction, float *s, float *t)
{
	const float x = direction[0];
	const float y = direction[1];
	const float z = direction[2];
	const float ax = fabsf(x);
	const float ay = fabsf(y);
	const float az = fabsf(z);
	float cube_s;
	float cube_t;
	float major;
	int face;
	if (ax >= ay && ax >= az)
	{
		major = ax;
		if (x >= 0.0f) { face = 0; cube_s = -y / major; cube_t = z / major; }
		else { face = 2; cube_s = y / major; cube_t = z / major; }
	}
	else if (ay >= az)
	{
		major = ay;
		if (y >= 0.0f) { face = 1; cube_s = x / major; cube_t = z / major; }
		else { face = 3; cube_s = -x / major; cube_t = z / major; }
	}
	else
	{
		major = az;
		if (z >= 0.0f) { face = 4; cube_s = -y / major; cube_t = -x / major; }
		else { face = 5; cube_s = -y / major; cube_t = x / major; }
	}
	*s = Clamp((cube_s + 1.0f) * 0.5f, 0.0f, 1.0f);
	*t = Clamp(1.0f - (cube_t + 1.0f) * 0.5f, 0.0f, 1.0f);
	return face;
}

typedef struct sky_cache_key_s {
	int framebuffer_width;
	int framebuffer_height;
	int x;
	int y;
	int width;
	int height;
	float fov_x;
	float fov_y;
	vec3_t viewangles;
	float rotation_angle;
	unsigned generation;
	qboolean valid;
} sky_cache_key_t;

static uint16_t *sky_cache;
static size_t sky_cache_pixels;
static sky_cache_key_t sky_cache_key;
static unsigned sky_cache_face_mask;

void SW_SkyCacheShutdown(void)
{
	free(sky_cache);
	sky_cache = NULL;
	sky_cache_pixels = 0;
	memset(&sky_cache_key, 0, sizeof(sky_cache_key));
	sky_cache_face_mask = 0;
}

static float sw_canon_angle(const float a)
{
	float c = fmodf(a, 360.0f);
	if (c < 0.0f)
		c += 360.0f;
	return c;
}

static qboolean sky_cache_matches(const refdef_t *fd, const float rotation_angle)
{
	return sky_cache_key.valid && sky_cache_key.generation == sw_sky_generation &&
		sky_cache_key.framebuffer_width == sw_width && sky_cache_key.framebuffer_height == sw_height &&
		sky_cache_key.x == fd->x && sky_cache_key.y == fd->y &&
		sky_cache_key.width == fd->width && sky_cache_key.height == fd->height &&
		sky_cache_key.fov_x == fd->fov_x && sky_cache_key.fov_y == fd->fov_y &&
		sky_cache_key.viewangles[0] == sw_canon_angle(fd->viewangles[0]) &&
		sky_cache_key.viewangles[1] == sw_canon_angle(fd->viewangles[1]) &&
		sky_cache_key.viewangles[2] == sw_canon_angle(fd->viewangles[2]) &&
		sky_cache_key.rotation_angle == rotation_angle;
}

static qboolean sw_sparse_zclear_ran;

void SW_RasterSky(const refdef_t *fd)
{
	sw_init_inv_width();
	if ((fd->rdflags & RDF_NOWORLDMODEL) || sw_sky_images[0] == NULL)
		return;
	for (int face = 0; face < 6; ++face)
		if (sw_sky_images[face] == NULL)
			return;
	const int minimum_x = ClampI(fd->x, 0, sw_width);
	int minimum_y = ClampI(fd->y, 0, sw_height);
	const int maximum_x = (int)min((long long)sw_width, (long long)fd->x + fd->width);
	int maximum_y = (int)min((long long)sw_height, (long long)fd->y + fd->height);
	if (sw_tile_y0 >= 0)
	{
		minimum_y = max(minimum_y, sw_tile_y0);
		maximum_y = min(maximum_y, sw_tile_y1);
	}
	else if (sw_world_model != NULL && sw_world_model->bsp != NULL &&
		!sw_scan2_active() && sw_cover_first_open > sw_cover_last_open)
		return;
	if (sw_width <= 0 || sw_height <= 0 || (size_t)sw_width > SIZE_MAX / (size_t)sw_height ||
		(size_t)sw_width * (size_t)sw_height > SIZE_MAX / sizeof(*sky_cache))
		return;
	const size_t required_pixels = (size_t)sw_width * (size_t)sw_height;
	if (required_pixels > sky_cache_pixels)
	{
		uint16_t *replacement = realloc(sky_cache, required_pixels * sizeof(*replacement));
		if (replacement != NULL)
		{
			sky_cache = replacement;
			sky_cache_pixels = required_pixels;
			sky_cache_key.valid = false;
		}
	}
	const float rotation_angle = sw_sky_rotate == 0.0f ? 0.0f : sw_refdef.time * sw_sky_rotate;
	const qboolean rotating = sw_sky_rotate != 0.0f;
	const qboolean sky_checker2 = sw_scan2_active();
	const size_t drawn_pixels = (size_t)max(0, maximum_x - minimum_x) * (size_t)max(0, maximum_y - minimum_y);
	// Tile round-robin renders one band per frame, so the whole-frame sky
	// cache is never uniformly valid; always take the render path (which
	// is band-clamped above) while tiled.
	if (sw_tile_y0 < 0 && !rotating && sky_cache != NULL && sky_cache_matches(fd, rotation_angle))
	{
		++sw_stats.sky_cache_hits;
		if (sw_dbg_skydiag)
			sw_ri.Con_Printf(PRINT_ALL, "sky: hit rframe=%u mask=%02x angles=%.4f %.4f %.4f holes=%u\n",
				sw_stats.bench_frames, sky_cache_face_mask, fd->viewangles[0], fd->viewangles[1],
				fd->viewangles[2], sw_stats.bench_holes_topband);
		if (sw_sparse_zclear_ran && minimum_x == 0 && maximum_x == sw_width && sw_dbg_tag_x < 0)
		{
			const int y0 = max(minimum_y, sw_cover_first_open);
			const int y1 = min(maximum_y - 1, sw_cover_last_open);
			const int nwords = (sw_width + 31) >> 5;
			unsigned holes = 0;
			for (int y = y0; y <= y1; ++y)
			{
				const uint32_t *const cw = sw_covermask[y];
				const uint16_t *const src = sky_cache + (size_t)y * (size_t)sw_width;
				uint16_t *const dst = sw_color + (size_t)y * (size_t)sw_width;
				for (int w = 0; w < nwords; ++w)
				{
					const uint32_t inv = ~cw[w];
					if (inv == 0)
						continue;
					const int x0 = w << 5;
					if (inv == 0xFFFFFFFFu)
					{
						const int cnt = min(32, sw_width - x0);
						memcpy(dst + x0, src + x0, (size_t)cnt * sizeof(uint16_t));
						holes += (unsigned)cnt;
					}
					else
					{
						uint32_t m = inv;
						while (m != 0)
						{
							const int b = __builtin_ctz(m);
							const int px = x0 + b;
							if (px < sw_width)
							{
								dst[px] = src[px];
								++holes;
							}
							m &= m - 1u;
						}
					}
				}
			}
			sw_stats.bench_sky_holes += holes;
		}
		else
		{
			const int miss_y0 = (sw_sparse_zclear_ran && sw_tile_y0 < 0) ? max(minimum_y, sw_cover_first_open) : minimum_y;
	const int miss_y1 = (sw_sparse_zclear_ran && sw_tile_y0 < 0) ? min(maximum_y, sw_cover_last_open + 1) : maximum_y;
	for (int y = miss_y0; y < miss_y1; ++y)
			{
				const uint32_t *zb_row = sw_depth + (size_t)y * sw_width;
				const uint16_t *src = sky_cache + y * sw_width + minimum_x;
				uint16_t *dst = sw_color + y * sw_width + minimum_x;
				for (int x = 0; x < maximum_x - minimum_x; ++x)
					if (zb_row[minimum_x + x] == 0)
					{
						dst[x] = src[x];
						++sw_stats.bench_sky_holes;
						if (sw_dbg_tag_x == minimum_x + x && sw_dbg_tag_y == y)
							sw_ri.Con_Printf(PRINT_ALL, "tagxy sky-cache bf=%u color=%04x\n", sw_stats.bench_frames, src[x]);
					}
			}
		}
		sw_stats.sky_pixels += (unsigned)drawn_pixels;
		sw_stats.sky_face_mask |= sky_cache_face_mask;
		return;
	}
	++sw_stats.sky_cache_misses;
	if (sw_dbg_skydiag)
		sw_ri.Con_Printf(PRINT_ALL, "sky: MISS/rebuild rframe=%u angles=%.4f %.4f %.4f holes=%u\n",
			sw_stats.bench_frames, fd->viewangles[0], fd->viewangles[1], fd->viewangles[2],
			sw_stats.bench_holes_topband);
	// Rotating the per-pixel direction by the swirl rotation is linear, so the
	// whole transform folds into the basis vectors once per frame. Direction is
	// then stepped incrementally across each scanline (3 adds per pixel) instead
	// of a full matrix rebuild.
	vec3_t basis_forward, basis_right, basis_up;
	if (rotating)
	{
		rotate_sky_direction(view_forward, basis_forward);
		rotate_sky_direction(view_right, basis_right);
		rotate_sky_direction(view_up, basis_up);
	}
	else
	{
		VectorCopy(view_forward, basis_forward);
		VectorCopy(view_right, basis_right);
		VectorCopy(view_up, basis_up);
	}
	const float horizontal_step = 1.0f / projection_x;
	const float vertical_step = 1.0f / projection_y;
	const float center_x = fd->x + fd->width * 0.5f;
	const float center_y = fd->y + fd->height * 0.5f;
	uint16_t *const cache_dst = (!rotating && sky_cache != NULL) ? sky_cache : NULL;
	unsigned rendered_face_mask = 0;
	const int miss_y0 = (sw_sparse_zclear_ran && sw_tile_y0 < 0) ? max(minimum_y, sw_cover_first_open) : minimum_y;
	const int miss_y1 = (sw_sparse_zclear_ran && sw_tile_y0 < 0) ? min(maximum_y, sw_cover_last_open + 1) : maximum_y;
	for (int y = miss_y0; y < miss_y1; ++y)
	{
		// S-buffer row-coverage proof: every pixel painted => no sky px here.
		const uint32_t *cw = sw_covermask[y];
		qboolean full = true;
		for (int w = minimum_x >> 5; w <= (maximum_x - 1) >> 5; ++w)
			if (cw[w] != 0xFFFFFFFFu)
			{
				full = false;
				break;
			}
		if (full)
			continue;
		const float vertical = (center_y - (y + 0.5f)) * vertical_step;
		vec3_t direction;
		vec3_t step;
		const float horizontal0 = (minimum_x + 0.5f - center_x) * horizontal_step;
		for (int component = 0; component < 3; ++component)
		{
			direction[component] = basis_forward[component] + basis_right[component] * horizontal0 +
				basis_up[component] * vertical;
			step[component] = basis_right[component] * horizontal_step;
		}
		uint16_t *fb_row = sw_color + y * sw_width;
		const uint32_t *zb_row = sw_depth + (size_t)y * sw_width;
		uint16_t *cache_row = cache_dst != NULL ? cache_dst + y * sw_width : NULL;
		int x = minimum_x;
		while (x < maximum_x)
		{
			const int block = min(SW_SPAN_STEP - (x & (SW_SPAN_STEP - 1)), maximum_x - x);
			if ((x & 31) == 0 && block == 32 && cw[x >> 5] == 0xFFFFFFFFu)
			{
				direction[0] += step[0] * 32.0f;
				direction[1] += step[1] * 32.0f;
				direction[2] += step[2] * 32.0f;
				x += 32;
				continue;
			}
			// Exact coordinates at both block endpoints; if the whole block stays
			// on one sky face, s/t step linearly inside it. Mixed-face blocks fall
			// back to exact per-pixel classification (cube edges are rare).
			float s0, t0, s1, t1;
			const int face0 = sky_coordinates(direction, &s0, &t0);
			vec3_t direction_end;
			direction_end[0] = direction[0] + step[0] * (block - 1);
			direction_end[1] = direction[1] + step[1] * (block - 1);
			direction_end[2] = direction[2] + step[2] * (block - 1);
			const int face1 = sky_coordinates(direction_end, &s1, &t1);
			if (face0 == face1)
			{
				const sw_image_t *image = sw_sky_images[face0];
				const float wscale = (float)(image->width - 1);
				const float hscale = (float)(image->height - 1);
				int is = (int)(s0 * wscale * 65536.0f);
				int it = (int)(t0 * hscale * 65536.0f);
				const int ds = (int)((s1 - s0) * wscale * 65536.0f * SW_INV_WIDTH(block - 1));
				const int dt = (int)((t1 - t0) * hscale * 65536.0f * SW_INV_WIDTH(block - 1));
				const int x_end = x + block;
				while (x < x_end)
				{
					if (zb_row[x] == 0 && (!sky_checker2 || ((x >> 1) & 1) == sw_scan_phase))
					{
						const int texture_x = ClampI(is >> 16, 0, image->width - 1);
						const int texture_y = ClampI(it >> 16, 0, image->height - 1);
						const uint16_t color = image->pixels[texture_y * image->width + texture_x];
						if (sw_dbg_tag_x == x && sw_dbg_tag_y == y)
							sw_ri.Con_Printf(PRINT_ALL, "tagxy sky bf=%u face=%d color=%04x\n",
								sw_stats.bench_frames, face0, color);
						fb_row[x] = color;
						++sw_stats.bench_sky_holes;
						if (cache_row != NULL)
							cache_row[x] = color;
					}
					is += ds; it += dt; ++x;
				}
				rendered_face_mask |= 1u << face0;
			}
			else
			{
				for (int i = 0; i < block; ++i, ++x)
				{
					if (zb_row[x] == 0 && (!sky_checker2 || ((x >> 1) & 1) == sw_scan_phase))
					{
						float s, t;
						const int face = sky_coordinates(direction, &s, &t);
						const sw_image_t *image = sw_sky_images[face];
						const int texture_x = ClampI((int)(s * (image->width - 1)), 0, image->width - 1);
						const int texture_y = ClampI((int)(t * (image->height - 1)), 0, image->height - 1);
						const uint16_t color = image->pixels[texture_y * image->width + texture_x];
						fb_row[x] = color;
						++sw_stats.bench_sky_holes;
						if (cache_row != NULL)
							cache_row[x] = color;
						rendered_face_mask |= 1u << face;
					}
					direction[0] += step[0];
					direction[1] += step[1];
					direction[2] += step[2];
				}
			}
			direction[0] = direction_end[0] + step[0];
			direction[1] = direction_end[1] + step[1];
			direction[2] = direction_end[2] + step[2];
		}
	}
	sw_stats.sky_pixels += (unsigned)drawn_pixels;
	sw_stats.sky_face_mask |= rendered_face_mask;
	if (cache_dst != NULL)
	{
		sky_cache_key.framebuffer_width = sw_width;
		sky_cache_key.framebuffer_height = sw_height;
		sky_cache_key.x = fd->x;
		sky_cache_key.y = fd->y;
		sky_cache_key.width = fd->width;
		sky_cache_key.height = fd->height;
		sky_cache_key.fov_x = fd->fov_x;
		sky_cache_key.fov_y = fd->fov_y;
		sky_cache_key.viewangles[0] = sw_canon_angle(fd->viewangles[0]);
		sky_cache_key.viewangles[1] = sw_canon_angle(fd->viewangles[1]);
		sky_cache_key.viewangles[2] = sw_canon_angle(fd->viewangles[2]);
		sky_cache_key.rotation_angle = rotation_angle;
		sky_cache_key.generation = sw_sky_generation;
		sky_cache_key.valid = true;
		sky_cache_face_mask = rendered_face_mask;
	}
}

void SW_RasterWorldTrans(void)
{
	sw_deferral_bypass = true;
	for (int i = 0; i < sw_deferred_face_count; ++i)
	{
		const sw_deferred_face_t *entry = &sw_deferred_faces[i];
		draw_face(entry->bsp, entry->face_index, entry->origin, entry->entity_frame);
	}
	sw_deferred_face_count = 0;
	sw_deferral_bypass = false;
}

// E59: front-to-back BSP traversal. Node face lists partition the BSP, so
// walking near-subtree -> node faces -> far-subtree draws every PVS-marked
// face exactly once while making nearer content win the z-test FIRST: a
// later far-face candidate is rejected at the zb compare before any texel or
// light work, converting shaded-then-overwritten pixels into cheap rejects.
// Depth writes are unchanged, so entity/sky gating and coplanar-tie semantics
// stay z-domain (first painter wins an exact key tie; gates arbitrate).
static byte sw_visible_nodes[MAX_MAP_NODES];

static byte mark_visible_nodes(const sw_bsp_t *bsp, const int node_index)
{
	if (node_index < 0 || node_index >= bsp->num_nodes || node_index >= MAX_MAP_NODES)
		return 0;
	const dnode_t *node = &bsp->nodes[node_index];
	byte vis = mark_visible_nodes(bsp, LittleLong(node->children[0])) |
		mark_visible_nodes(bsp, LittleLong(node->children[1]));
	if (!vis)
	{
		const int first = little_ushort(node->firstface);
		const int count = little_ushort(node->numfaces);
		for (int i = 0; i < count; ++i)
		{
			if (sw_visible_faces[first + i])
			{
				vis = 1;
				break;
			}
		}
	}
	sw_visible_nodes[node_index] = vis;
	return vis;
}

static void draw_world_node_ftb(const sw_bsp_t *bsp, const int node_index, const vec3_t vieworg,
	const byte *visible_faces, const int entity_frame)
{
	if (node_index < 0 || !sw_visible_nodes[node_index] || sw_cover_first_open > sw_cover_last_open)
		return; // leaf, PVS-empty subtree, or viewport 100% covered
	// Frustum pruning: the node bbox sphere bounds the whole subtree, so a
	// fully-outside node cannot contribute a visible face. Pruning here
	// skips the recursion, every descendant draw_face entry, and its
	// backface/plane setup, not just the per-vertex work.
	if (bsp->node_spheres != NULL)
	{
		const float *sphere = &bsp->node_spheres[node_index * 4];
		if (sphere[3] >= 0.0f)
		{
			const vec3_t center = { sphere[0], sphere[1], sphere[2] };
			if (sphere_outside_frustum(center, sphere[3]))
				return;
		}
	}
	const dnode_t *node = &bsp->nodes[node_index];
	const dplane_t *plane = &bsp->planes[LittleLong(node->planenum)];
	const float distance = vieworg[0] * LittleFloat(plane->normal[0]) +
		vieworg[1] * LittleFloat(plane->normal[1]) + vieworg[2] * LittleFloat(plane->normal[2]) -
		LittleFloat(plane->dist);
	const int side = distance < 0.0f ? 1 : 0;
	draw_world_node_ftb(bsp, LittleLong(node->children[side]), vieworg, visible_faces, entity_frame);
	if (sw_cover_first_open > sw_cover_last_open)
		return;
	const int first = little_ushort(node->firstface);
	const int count = little_ushort(node->numfaces);
	for (int i = 0; i < count; ++i)
	{
		const int index = first + i;
		if (visible_faces[index])
		{
			const vec3_t zero = { 0.0f, 0.0f, 0.0f };
			draw_face(bsp, index, zero, entity_frame);
			if (sw_cover_first_open > sw_cover_last_open)
				return;
		}
	}
	draw_world_node_ftb(bsp, LittleLong(node->children[side ^ 1]), vieworg, visible_faces, entity_frame);
}

static qboolean sw_bsp_check_all_pow2(const sw_bsp_t *bsp)
{
	static const sw_bsp_t *checked_bsp;
	if (checked_bsp == bsp)
		return sw_world_all_pow2;
	checked_bsp = bsp;
	sw_world_all_pow2 = true;
	if (bsp == NULL || bsp->texinfo_images == NULL)
	{
		sw_world_all_pow2 = false;
		return false;
	}
	for (int i = 0; i < bsp->num_texinfo; ++i)
	{
		const sw_image_t *img = bsp->texinfo_images[i];
		if (img != NULL && (((img->width & (img->width - 1)) != 0) ||
			((img->height & (img->height - 1)) != 0)))
		{
			sw_world_all_pow2 = false;
			break;
		}
	}
	return sw_world_all_pow2;
}

void SW_RasterWorld(const refdef_t *fd)
{
	if (sw_world_model == NULL || sw_world_model->bsp == NULL || (fd->rdflags & RDF_NOWORLDMODEL))
		return;
	sw_tile_world_pass = sw_tile_bands > 0;
	memset(sw_covermask, 0, (size_t)sw_height * sizeof(sw_covermask[0]));
	sw_cover_first_open = 0;
	sw_cover_last_open = sw_height - 1;
	// Per-face stores are keyed by face index into this BSP; invalidate all of
	// them when the world changes so a new map cannot reuse stale light.
	if (sw_face_light_world != sw_world_model->bsp)
	{
		sw_face_light_world = sw_world_model->bsp;
		sw_surfcache_reset();
		++sw_face_light_generation;
		if (sw_face_light_generation == 0)
		{
			for (int i = 0; i < sw_face_light_store_count; ++i)
				sw_face_light_stores[i].generation = 0;
			sw_face_light_generation = 1;
		}
	}
	const sw_bsp_t *bsp = sw_world_model->bsp;
	if (bsp->num_vertices > sw_bsp_vcache_count)
	{
		sw_bsp_vcache_t *grown = realloc(sw_bsp_vcache, sizeof(*sw_bsp_vcache) * (size_t)bsp->num_vertices);
		if (grown != NULL)
		{
			memset(grown + sw_bsp_vcache_count, 0, sizeof(*grown) * (size_t)(bsp->num_vertices - sw_bsp_vcache_count));
			sw_bsp_vcache = grown;
			sw_bsp_vcache_count = bsp->num_vertices;
		}
	}
	if (sw_bsp_vcache != NULL && bsp->num_vertices <= sw_bsp_vcache_count)
	{
		sw_bsp_vcache_bsp = bsp;
		if (++sw_bsp_vcache_stamp == 0)
		{
			memset(sw_bsp_vcache, 0, sizeof(*sw_bsp_vcache) * (size_t)sw_bsp_vcache_count);
			sw_bsp_vcache_stamp = 1;
		}
	}
	else
		sw_bsp_vcache_bsp = NULL;
	const int leaf_index = point_leaf(bsp, fd->vieworg);
	const int view_cluster = leaf_index >= 0 && leaf_index < bsp->num_leaves ? LittleShort(bsp->leaves[leaf_index].cluster) : -1;
	// The visible-face set is a pure function of (bsp, view cluster, areabits);
	// while all three are unchanged the previous set in sw_visible_faces is
	// already exact, so skip the clear, PVS decompression, and leaf rescan.
	const qboolean pvs_cache_hit = pvs_cache_bsp == bsp && pvs_cache_cluster == view_cluster &&
		pvs_cache_has_areabits == (fd->areabits != NULL) &&
		(fd->areabits == NULL || memcmp(pvs_cache_areabits, fd->areabits, sizeof(pvs_cache_areabits)) == 0);
	if (!pvs_cache_hit)
	{
	memset(sw_visible_faces, 0, (size_t)bsp->num_faces);
	int pvs_clusters = 0;
	const qboolean have_pvs = decompress_pvs_row(bsp, view_cluster, sw_pvs_row, &pvs_clusters);
	for (int i = 0; i < bsp->num_leaves; ++i)
	{
		const dleaf_t *leaf = &bsp->leaves[i];
		const int cluster = LittleShort(leaf->cluster);
		const int area = LittleShort(leaf->area);
		const qboolean cluster_is_visible = !have_pvs || cluster < 0 || cluster >= pvs_clusters ||
			(sw_pvs_row[cluster >> 3] & (1u << (cluster & 7))) != 0;
		if (!cluster_is_visible ||
			(fd->areabits != NULL && area >= 0 && !(fd->areabits[area >> 3] & (1 << (area & 7)))))
			continue;
		const int first = little_ushort(leaf->firstleafface);
		const int count = little_ushort(leaf->numleaffaces);
		if (first < 0 || count < 0 || first + count > bsp->num_leaffaces)
			continue;
		for (int face = 0; face < count; ++face)
		{
			const int index = little_ushort(bsp->leaffaces[first + face]);
			if (index >= 0 && index < bsp->num_faces)
				sw_visible_faces[index] = 1;
		}
	}
	if (bsp->submodels != NULL && bsp->num_submodels > 0)
	{
		const int head_node = LittleLong(bsp->submodels[0].headnode);
		if (head_node >= 0 && head_node < bsp->num_nodes)
			mark_visible_nodes(bsp, head_node);
	}
	pvs_cache_bsp = bsp;
	pvs_cache_cluster = view_cluster;
	pvs_cache_has_areabits = fd->areabits != NULL;
	if (fd->areabits != NULL)
		memcpy(pvs_cache_areabits, fd->areabits, sizeof(pvs_cache_areabits));
	}
	if (bsp->submodels != NULL && bsp->num_submodels > 0)
	{
		sw_world_ftb_mask_active = true;
		const int head_node = LittleLong(bsp->submodels[0].headnode);
		if (head_node >= 0 && head_node < bsp->num_nodes)
			draw_world_node_ftb(bsp, head_node, fd->vieworg, sw_visible_faces, (int)(fd->time * 2.0f));
		else
		{
			const vec3_t zero = { 0.0f, 0.0f, 0.0f };
			for (int i = 0; i < bsp->num_faces; ++i)
				if (sw_visible_faces[i])
					draw_face(bsp, i, zero, (int)(fd->time * 2.0f));
		}
		sw_world_ftb_mask_active = false;
	}
	sw_scan_phase ^= 1;
	sw_tile_world_pass = false;
	if (sw_tile_bands > 0)
		sw_tile_phase = (sw_tile_phase + 1) % sw_tile_bands;
}

static qboolean project_point(const vec3_t point, int *x, int *y, float *depth)
{
	const sw_vertex_t vertex = world_to_view(point, 0.0f, 0.0f);
	if (vertex.z < SW_NEAR_CLIP)
		return false;
	const screen_vertex_t screen = project(vertex);
	if (!isfinite(screen.x) || !isfinite(screen.y) || screen.x < INT_MIN || screen.x > INT_MAX ||
		screen.y < INT_MIN || screen.y > INT_MAX)
		return false;
	*x = (int)screen.x;
	*y = (int)screen.y;
	*depth = vertex.z;
	return true;
}

// Production-faithful sprite rendering (mirrors src/ref_gl1/src/gl1_Sprite.c).
// All sprite kinds are emitted as world-space quads/polygons through the
// perspective-correct triangle path (draw_flex_triangle).
// ---------------------------------------------------------------------------

static uint16_t sw_white_pixel_storage;
static sw_image_t sw_white_image = {
	.name = "vertex-color",
	.width = 1,
	.height = 1,
	.num_frames = 1,
	.pixels = &sw_white_pixel_storage,
	.has_alpha = false,
	.synthetic_fallback = true,
	.registration_sequence = 0,
};

// RF_FIXED sprites are oriented by entity angles; others face the camera.
static void sprite_basis(const entity_t *entity, vec3_t up, vec3_t right)
{
	if (entity->flags & RF_FIXED)
	{
		vec3_t dir;
		DirAndUpFromAngles(entity->angles, dir, up);
		CrossProduct(up, dir, right);
		VectorNormalize(right);
	}
	else
	{
		for (int axis = 0; axis < 3; ++axis)
		{
			up[axis] = view_up[axis];
			right[axis] = view_right[axis];
		}
	}
}

// Mirrors R_HandleTransparency semantics: blend class + alpha handling.
static qboolean sprite_blend(const entity_t *entity, float color[4])
{
	if (entity->flags & (RF_TRANS_ADD | RF_TRANS_ADD_ALPHA))
	{
		if (entity->flags & RF_ALPHA_TEXTURE)
		{
			// GL_SRC_ALPHA, GL_ONE: per-texel alpha attenutation, full color.
			color[0] = entity->color.r / 255.0f;
			color[1] = entity->color.g / 255.0f;
			color[2] = entity->color.b / 255.0f;
			color[3] = 1.0f;
		}
		else if (entity->flags & RF_TRANS_ADD_ALPHA)
		{
			// GL_ONE, GL_ONE with rgb premultiplied by (a/255)^2 (see gl1_Misc.c).
			const float scaler = (entity->color.a / 255.0f) / 255.0f;
			color[0] = entity->color.r * scaler;
			color[1] = entity->color.g * scaler;
			color[2] = entity->color.b * scaler;
			color[3] = 1.0f;
		}
		else
		{
			// GL_ONE, GL_ONE with raw color.
			color[0] = entity->color.r / 255.0f;
			color[1] = entity->color.g / 255.0f;
			color[2] = entity->color.b / 255.0f;
			color[3] = 1.0f;
		}
		return true;
	}
	color[0] = entity->color.r / 255.0f;
	color[1] = entity->color.g / 255.0f;
	color[2] = entity->color.b / 255.0f;
	if (entity->flags & RF_TRANS_GHOST)
		// GL_DST_COLOR, GL_ZERO subtractive-style blend; approximate with half
		// alpha source-over to stay single-pass on the DOS sw rasterizer.
		color[3] = entity->color.a / 255.0f * 0.5f;
	else
		color[3] = entity->color.a / 255.0f;
	return false;
}

static const sw_image_t *sprite_variant_image(const entity_t *entity,
					      const sw_model_t *model)
{
	if (model != NULL && model->kind == SW_MODEL_SPRITE && model->num_frames > 0 &&
		model->sprite_frames != NULL)
	{
		const int frame = ((entity->frame % model->num_frames) + model->num_frames) %
			model->num_frames;
		if (model->sprite_frames[frame].image != NULL)
			return model->sprite_frames[frame].image;
	}
	sw_white_pixel_storage = SW_RGB565(entity->color.r, entity->color.g, entity->color.b);
	return &sw_white_image;
}

// counter_index: 0=dynamic, 1=variable, 2=line, other=standard (no extra counter).
static void draw_sprite_poly(const entity_t *entity, const vec3_t points[],
			     const float uv[][2], const int count,
			     const sw_image_t *image, const unsigned counter_index)
{
	float color[4];
	const qboolean additive = sprite_blend(entity, color);
	sw_bench_tri_category = 2;
	sw_sprite_no_depth_test = (entity->flags & RF_NODEPTHTEST) != 0;
	const qboolean depth_write = !additive && entity->color.a == 255 &&
		!sw_sprite_no_depth_test;
	for (int i = 1; i + 1 < count; ++i)
	{
		vec3_t tri[3];
		float tri_uv[3][2];
		float tri_color[3][4];
		const int indices[3] = { 0, i, i + 1 };
		for (int corner = 0; corner < 3; ++corner)
		{
			for (int axis = 0; axis < 3; ++axis)
				tri[corner][axis] = points[indices[corner]][axis];
			tri_uv[corner][0] = uv[indices[corner]][0];
			tri_uv[corner][1] = uv[indices[corner]][1];
			for (int channel = 0; channel < 4; ++channel)
				tri_color[corner][channel] = color[channel];
		}
		draw_flex_triangle(tri, tri_uv, tri_color, image, depth_write, additive);
	}
	sw_sprite_no_depth_test = false;
	sw_bench_tri_category = 0;
	++sw_stats.sprite_entities;
	if (counter_index == 0)
		++sw_stats.dynamic_sprites;
	else if (counter_index == 1)
		++sw_stats.variable_sprites;
	else if (counter_index == 2)
		++sw_stats.line_sprites;
}

typedef struct sw_spr_ctx_s {
	uint16_t *dst;        /*  0 */
	const uint32_t *zbr;  /*  4 */
	const void *trow;     /*  8 */
	const uint32_t *tab;  /* 12 */
	uint32_t key;         /* 16 */
	int count;            /* 20 */
	int iu;               /* 24 */
	int du;               /* 28 */
} sw_spr_ctx_t;

typedef char sw_spr_ctx_size_check[sizeof(sw_spr_ctx_t) == 32 ? 1 : -1];
sw_spr_ctx_t sw_spr_ctx;
uint32_t sw_spr_add_lut[128]; // [0..31]=R, [32..95]=G, [96..127]=B in 0x07E0F81F layout
static int sw_spr_add_lut_cr = -1, sw_spr_add_lut_cg = -1, sw_spr_add_lut_cb = -1;
static unsigned sw_spr_add_lut_sa = 0xFFFFFFFFu;
static uint32_t sw_spr_add_m8_tab[256];
extern void sw_spr_add_m8_pmmx(void);
extern void sw_spr_add_565_pmmx(void);

static inline void sw_ensure_spr_add_lut(const int cr, const int cg, const int cb, const unsigned sa)
{
	if (sw_spr_add_lut_cr == cr && sw_spr_add_lut_cg == cg &&
		sw_spr_add_lut_cb == cb && sw_spr_add_lut_sa == sa)
		return;
	const byte *const rlut = sw_flex5lut[cr];
	const byte *const glut = sw_flex6lut[cg];
	const byte *const blut = sw_flex5lut[cb];
	if (sa == 255u)
	{
		for (int c = 0; c < 32; ++c)
		{
			sw_spr_add_lut[c] = (uint32_t)rlut[c] << 11;
			sw_spr_add_lut[96 + c] = (uint32_t)blut[c];
		}
		for (int c = 0; c < 64; ++c)
			sw_spr_add_lut[32 + c] = (uint32_t)glut[c] << 21;
	}
	else
	{
		for (int c = 0; c < 32; ++c)
		{
			sw_spr_add_lut[c] = (((unsigned)rlut[c] * sa * 0x8081u) >> 23) << 11;
			sw_spr_add_lut[96 + c] = ((unsigned)blut[c] * sa * 0x8081u) >> 23;
		}
		for (int c = 0; c < 64; ++c)
			sw_spr_add_lut[32 + c] = (((unsigned)glut[c] * sa * 0x8081u) >> 23) << 21;
	}
	sw_spr_add_lut_cr = cr;
	sw_spr_add_lut_cg = cg;
	sw_spr_add_lut_cb = cb;
	sw_spr_add_lut_sa = sa;
}

typedef struct sw_fadd_ctx_s {
	uint16_t *fb;          /*  0 */
	const uint32_t *zb;    /*  4 */
	const uint16_t *tex;   /*  8 */
	int iw;                /* 12 */
	int count;             /* 16 */
	int iu;                /* 20 */
	int it;                /* 24 */
	int du;                /* 28 */
	int dt;                /* 32 */
	uint32_t ikey;         /* 36 */
	int ikey_step;         /* 40 */
	const uint16_t *rhi;   /* 44 */
	const uint16_t *gmid;  /* 48 */
	const byte *blut;      /* 52 */
} sw_fadd_ctx_t;

sw_fadd_ctx_t sw_fadd_ctx;
extern void sw_flex_add_span_pmmx(void);

__asm__(
	".intel_syntax noprefix\n"
	".p2align 4\n"
	".globl _sw_flex_add_span_pmmx\n"
	"_sw_flex_add_span_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"mov edi, DWORD PTR [_sw_fadd_ctx+0]\n"
	"mov esi, DWORD PTR [_sw_fadd_ctx+4]\n"
	"mov ebx, DWORD PTR [_sw_fadd_ctx+20]\n"
	"mov ecx, DWORD PTR [_sw_fadd_ctx+24]\n"
	"mov ebp, DWORD PTR [_sw_fadd_ctx+36]\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja sw_fa_rej_enter\n"
	"sw_fa_px1:\n"
	"mov eax, ecx\n"
	"sar eax, 16\n"
	"imul eax, DWORD PTR [_sw_fadd_ctx+12]\n"
	"mov edx, ebx\n"
	"sar edx, 16\n"
	"add eax, edx\n"
	"mov edx, DWORD PTR [_sw_fadd_ctx+8]\n"
	"movzx edx, WORD PTR [edx+eax*2]\n"
	"test edx, edx\n"
	"jz sw_fa_step1\n"
	"push ecx\n"
	"mov eax, edx\n"
	"shr eax, 11\n"
	"mov ecx, DWORD PTR [_sw_fadd_ctx+44]\n"
	"movzx eax, WORD PTR [ecx+eax*2]\n"
	"mov ecx, edx\n"
	"shr ecx, 5\n"
	"and ecx, 63\n"
	"push edx\n"
	"mov edx, DWORD PTR [_sw_fadd_ctx+48]\n"
	"movzx ecx, WORD PTR [edx+ecx*2]\n"
	"shl ecx, 16\n"
	"or eax, ecx\n"
	"pop edx\n"
	"and edx, 31\n"
	"mov ecx, DWORD PTR [_sw_fadd_ctx+52]\n"
	"movzx ecx, BYTE PTR [ecx+edx]\n"
	"or eax, ecx\n"
	"test eax, eax\n"
	"jz sw_fa_pop_step\n"
	"movzx edx, WORD PTR [edi]\n"
	"mov ecx, edx\n"
	"shl ecx, 16\n"
	"or edx, ecx\n"
	"and edx, 0x07e0f81f\n"
	"add edx, eax\n"
	"mov eax, edx\n"
	"and eax, 0x08010020\n"
	"jz sw_fa_nosat\n"
	"mov ecx, eax\n"
	"shr ecx, 5\n"
	"sub eax, ecx\n"
	"shr ecx, 1\n"
	"or eax, ecx\n"
	"or edx, eax\n"
	"and edx, 0x07e0f81f\n"
	"sw_fa_nosat:\n"
	"mov eax, edx\n"
	"shr eax, 16\n"
	"or eax, edx\n"
	"mov WORD PTR [edi], ax\n"
	"sw_fa_pop_step:\n"
	"pop ecx\n"
	"sw_fa_step1:\n"
	"add ebx, DWORD PTR [_sw_fadd_ctx+28]\n"
	"add ecx, DWORD PTR [_sw_fadd_ctx+32]\n"
	"add ebp, DWORD PTR [_sw_fadd_ctx+40]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [_sw_fadd_ctx+16]\n"
	"jz sw_fa_done\n"
	"cmp DWORD PTR [esi], ebp\n"
	"jbe sw_fa_px1\n"
	"sw_fa_rej_enter:\n"
	"mov eax, DWORD PTR [_sw_fadd_ctx+40]\n"
	"mov edx, DWORD PTR [_sw_fadd_ctx+16]\n"
	"push edx\n"
	"sw_fa_rej_loop:\n"
	"add ebp, eax\n"
	"add esi, 4\n"
	"dec edx\n"
	"jz sw_fa_rej_done\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja sw_fa_rej_loop\n"
	"pop eax\n"
	"sub eax, edx\n"
	"mov DWORD PTR [_sw_fadd_ctx+16], edx\n"
	"lea edi, [edi+eax*2]\n"
	"mov edx, eax\n"
	"imul edx, DWORD PTR [_sw_fadd_ctx+28]\n"
	"add ebx, edx\n"
	"imul eax, DWORD PTR [_sw_fadd_ctx+32]\n"
	"add ecx, eax\n"
	"jmp sw_fa_px1\n"
	"sw_fa_rej_done:\n"
	"add esp, 4\n"
	"sw_fa_done:\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".att_syntax prefix\n");

__asm__(
	".intel_syntax noprefix\n"
	".p2align 4\n"
	".globl _sw_spr_add_m8_pmmx\n"
	"_sw_spr_add_m8_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"mov edi, DWORD PTR [_sw_spr_ctx+0]\n"
	"mov esi, DWORD PTR [_sw_spr_ctx+4]\n"
	"mov ebp, DWORD PTR [_sw_spr_ctx+16]\n"
	"mov ebx, DWORD PTR [_sw_spr_ctx+24]\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja sw_sam8_rej_enter\n"
	"sw_sam8_px1:\n"
	"mov edx, ebx\n"
	"sar edx, 16\n"
	"mov eax, DWORD PTR [_sw_spr_ctx+8]\n"
	"movzx edx, BYTE PTR [eax+edx]\n"
	"mov ecx, DWORD PTR [_sw_spr_ctx+12]\n"
	"mov ecx, DWORD PTR [ecx+edx*4]\n"
	"test ecx, ecx\n"
	"jz sw_sam8_step1\n"
	"movzx eax, WORD PTR [edi]\n"
	"mov edx, eax\n"
	"shl edx, 16\n"
	"or eax, edx\n"
	"and eax, 0x07e0f81f\n"
	"add eax, ecx\n"
	"mov edx, eax\n"
	"and edx, 0x08010020\n"
	"jz sw_sam8_nosat\n"
	"mov ecx, edx\n"
	"shr ecx, 5\n"
	"sub edx, ecx\n"
	"shr ecx, 1\n"
	"or edx, ecx\n"
	"or eax, edx\n"
	"and eax, 0x07e0f81f\n"
	"sw_sam8_nosat:\n"
	"mov edx, eax\n"
	"shr edx, 16\n"
	"or eax, edx\n"
	"mov WORD PTR [edi], ax\n"
	"sw_sam8_step1:\n"
	"add ebx, DWORD PTR [_sw_spr_ctx+28]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [_sw_spr_ctx+20]\n"
	"jz sw_sam8_done\n"
	"cmp DWORD PTR [esi], ebp\n"
	"jbe sw_sam8_px1\n"
	"sw_sam8_rej_enter:\n"
	"mov ecx, DWORD PTR [_sw_spr_ctx+20]\n"
	"mov eax, DWORD PTR [_sw_spr_ctx+28]\n"
	"mov edx, eax\n"
	"shl edx, 2\n"
	"sw_sam8_rej4:\n"
	"cmp ecx, 4\n"
	"jl sw_sam8_rej1\n"
	"cmp DWORD PTR [esi+0], ebp\n"
	"jbe sw_sam8_to_px1\n"
	"cmp DWORD PTR [esi+4], ebp\n"
	"jbe sw_sam8_to_px1_1\n"
	"cmp DWORD PTR [esi+8], ebp\n"
	"jbe sw_sam8_to_px1_2\n"
	"cmp DWORD PTR [esi+12], ebp\n"
	"jbe sw_sam8_to_px1_3\n"
	"add ebx, edx\n"
	"add edi, 8\n"
	"add esi, 16\n"
	"sub ecx, 4\n"
	"jnz sw_sam8_rej4\n"
	"jmp sw_sam8_done\n"
	"sw_sam8_to_px1_3:\n"
	"lea ebx, DWORD PTR [ebx+eax*2]\n"
	"add ebx, eax\n"
	"add edi, 6\n"
	"add esi, 12\n"
	"sub ecx, 3\n"
	"mov DWORD PTR [_sw_spr_ctx+20], ecx\n"
	"jmp sw_sam8_px1\n"
	"sw_sam8_to_px1_2:\n"
	"lea ebx, DWORD PTR [ebx+eax*2]\n"
	"add edi, 4\n"
	"add esi, 8\n"
	"sub ecx, 2\n"
	"mov DWORD PTR [_sw_spr_ctx+20], ecx\n"
	"jmp sw_sam8_px1\n"
	"sw_sam8_to_px1_1:\n"
	"add ebx, eax\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec ecx\n"
	"sw_sam8_to_px1:\n"
	"mov DWORD PTR [_sw_spr_ctx+20], ecx\n"
	"jmp sw_sam8_px1\n"
	"sw_sam8_rej1:\n"
	"cmp DWORD PTR [esi], ebp\n"
	"jbe sw_sam8_to_px1\n"
	"add ebx, eax\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec ecx\n"
	"jnz sw_sam8_rej1\n"
	"sw_sam8_done:\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	"\n"
	".p2align 4\n"
	".globl _sw_spr_add_565_pmmx\n"
	"_sw_spr_add_565_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"mov edi, DWORD PTR [_sw_spr_ctx+0]\n"
	"mov esi, DWORD PTR [_sw_spr_ctx+4]\n"
	"mov ebp, DWORD PTR [_sw_spr_ctx+16]\n"
	"mov ebx, DWORD PTR [_sw_spr_ctx+24]\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja sw_sa565_rej_enter\n"
	"sw_sa565_px1:\n"
	"mov edx, ebx\n"
	"sar edx, 16\n"
	"mov eax, DWORD PTR [_sw_spr_ctx+8]\n"
	"movzx edx, WORD PTR [eax+edx*2]\n"
	"test edx, edx\n"
	"jz sw_sa565_step1\n"
	"mov eax, edx\n"
	"shr eax, 11\n"
	"mov ecx, DWORD PTR [_sw_spr_add_lut+eax*4]\n"
	"mov eax, edx\n"
	"shr eax, 5\n"
	"and eax, 63\n"
	"or ecx, DWORD PTR [_sw_spr_add_lut+128+eax*4]\n"
	"and edx, 31\n"
	"or ecx, DWORD PTR [_sw_spr_add_lut+384+edx*4]\n"
	"test ecx, ecx\n"
	"jz sw_sa565_step1\n"
	"movzx eax, WORD PTR [edi]\n"
	"mov edx, eax\n"
	"shl edx, 16\n"
	"or eax, edx\n"
	"and eax, 0x07e0f81f\n"
	"add eax, ecx\n"
	"mov edx, eax\n"
	"and edx, 0x08010020\n"
	"jz sw_sa565_nosat\n"
	"mov ecx, edx\n"
	"shr ecx, 5\n"
	"sub edx, ecx\n"
	"shr ecx, 1\n"
	"or edx, ecx\n"
	"or eax, edx\n"
	"and eax, 0x07e0f81f\n"
	"sw_sa565_nosat:\n"
	"mov edx, eax\n"
	"shr edx, 16\n"
	"or eax, edx\n"
	"mov WORD PTR [edi], ax\n"
	"sw_sa565_step1:\n"
	"add ebx, DWORD PTR [_sw_spr_ctx+28]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [_sw_spr_ctx+20]\n"
	"jz sw_sa565_done\n"
	"cmp DWORD PTR [esi], ebp\n"
	"jbe sw_sa565_px1\n"
	"sw_sa565_rej_enter:\n"
	"mov ecx, DWORD PTR [_sw_spr_ctx+20]\n"
	"mov eax, DWORD PTR [_sw_spr_ctx+28]\n"
	"mov edx, eax\n"
	"shl edx, 2\n"
	"sw_sa565_rej4:\n"
	"cmp ecx, 4\n"
	"jl sw_sa565_rej1\n"
	"cmp DWORD PTR [esi+0], ebp\n"
	"jbe sw_sa565_to_px1\n"
	"cmp DWORD PTR [esi+4], ebp\n"
	"jbe sw_sa565_to_px1_1\n"
	"cmp DWORD PTR [esi+8], ebp\n"
	"jbe sw_sa565_to_px1_2\n"
	"cmp DWORD PTR [esi+12], ebp\n"
	"jbe sw_sa565_to_px1_3\n"
	"add ebx, edx\n"
	"add edi, 8\n"
	"add esi, 16\n"
	"sub ecx, 4\n"
	"jnz sw_sa565_rej4\n"
	"jmp sw_sa565_done\n"
	"sw_sa565_to_px1_3:\n"
	"lea ebx, DWORD PTR [ebx+eax*2]\n"
	"add ebx, eax\n"
	"add edi, 6\n"
	"add esi, 12\n"
	"sub ecx, 3\n"
	"mov DWORD PTR [_sw_spr_ctx+20], ecx\n"
	"jmp sw_sa565_px1\n"
	"sw_sa565_to_px1_2:\n"
	"lea ebx, DWORD PTR [ebx+eax*2]\n"
	"add edi, 4\n"
	"add esi, 8\n"
	"sub ecx, 2\n"
	"mov DWORD PTR [_sw_spr_ctx+20], ecx\n"
	"jmp sw_sa565_px1\n"
	"sw_sa565_to_px1_1:\n"
	"add ebx, eax\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec ecx\n"
	"sw_sa565_to_px1:\n"
	"mov DWORD PTR [_sw_spr_ctx+20], ecx\n"
	"jmp sw_sa565_px1\n"
	"sw_sa565_rej1:\n"
	"cmp DWORD PTR [esi], ebp\n"
	"jbe sw_sa565_to_px1\n"
	"add ebx, eax\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec ecx\n"
	"jnz sw_sa565_rej1\n"
	"sw_sa565_done:\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".att_syntax prefix\n");

static void draw_billboard_rect(const entity_t *entity, const sw_image_t *image,
	const float minx, const float maxx, const float miny, const float maxy,
	const float inv_z, const float u_tl, const float v_tl, const float u_br, const float v_br)
{
	float color[4];
	const qboolean additive = sprite_blend(entity, color);
	const int xa = ClampI(sw_ceil_int(minx - 0.5f), 0, sw_width - 1);
	const int xb = ClampI(sw_ceil_int(maxx - 0.5f) - 1, 0, sw_width - 1);
	const int ya = ClampI(sw_ceil_int(miny - 0.5f), 0, sw_height - 1);
	const int yb = ClampI(sw_ceil_int(maxy - 0.5f) - 1, 0, sw_height - 1);
	if (xa > xb || ya > yb)
		return;
	if (!sw_flexlut_ready)
		sw_flex_lut_init();
	const unsigned sa = (unsigned)ClampI(sw_lrint(color[3] * 255.0f), 0, 255);
	if (sa == 0)
		return;
	const uint32_t dkey = sw_depth_key(inv_z);
	const qboolean depth_write = !additive && entity->color.a == 255;
	const float qw = maxx - minx;
	const float qh = maxy - miny;
	const float du_dx = (u_br - u_tl) / qw;
	const float dv_dy = (v_br - v_tl) / qh;
	const int du = sw_lrint(du_dx * 65536.0f);
	const int dv = sw_lrint(dv_dy * 65536.0f);
	const int iu0 = sw_lrint((u_tl + ((float)xa + 0.5f - minx) * du_dx) * 65536.0f);
	int iv = sw_lrint((v_tl + ((float)ya + 0.5f - miny) * dv_dy) * 65536.0f);
	const int iw = image->width;
	const int ih = image->height;
	const int span_w = xb - xa + 1;
	const int rows = yb - ya + 1;
	const int area = span_w * rows;
	const int iu_last = iu0 + (span_w - 1) * du;
	const qboolean u_in = iu0 >= 0 && (iu0 >> 16) < iw && iu_last >= 0 && (iu_last >> 16) < iw;

	const int cr = ClampI(sw_lrint(color[0] * 256.0f), 0, 512);
	const int cg = ClampI(sw_lrint(color[1] * 256.0f), 0, 512);
	const int cb = ClampI(sw_lrint(color[2] * 256.0f), 0, 512);
	const byte *const rlut = sw_flex5lut[cr];
	const byte *const glut = sw_flex6lut[cg];
	const byte *const blut = sw_flex5lut[cb];
	const uint16_t *const rhi = sw_flex5r_hi[cr];
	const uint16_t *const gmid = sw_flex6g_mid[cg];

	sw_stats.bench_flex_spans += (unsigned)rows;
	sw_stats.bench_flex_blocks += (unsigned)rows;
	sw_stats.bench_pixels_flex += (unsigned)area;

	if (additive)
	{
		if (u_in && image->src8 != NULL && area >= 128)
		{
			const uint16_t *const pal = image->pal565;
			if (sa == 255u)
			{
				for (int i = 0; i < 256; ++i)
				{
					const uint16_t t = pal[i];
					if (t == 0) { sw_spr_add_m8_tab[i] = 0; continue; }
					sw_spr_add_m8_tab[i] =
						((uint32_t)glut[(t >> 5) & 63u] << 21) |
						((uint32_t)rlut[(t >> 11) & 31u] << 11) |
						(uint32_t)blut[t & 31u];
				}
			}
			else
			{
				for (int i = 0; i < 256; ++i)
				{
					const uint16_t t = pal[i];
					if (t == 0) { sw_spr_add_m8_tab[i] = 0; continue; }
					const uint32_t r5 = ((unsigned)rlut[(t >> 11) & 31u] * sa * 0x8081u) >> 23;
					const uint32_t g6 = ((unsigned)glut[(t >> 5) & 63u] * sa * 0x8081u) >> 23;
					const uint32_t b5 = ((unsigned)blut[t & 31u] * sa * 0x8081u) >> 23;
					sw_spr_add_m8_tab[i] = (g6 << 21) | (r5 << 11) | b5;
				}
			}
			const byte *const src8 = image->src8;
			sw_spr_ctx.tab = sw_spr_add_m8_tab;
			sw_spr_ctx.key = dkey;
			sw_spr_ctx.du = du;
			uint16_t *fb_row = sw_color + (size_t)ya * (size_t)sw_width + (size_t)xa;
			uint32_t *zb_row = sw_depth + (size_t)ya * (size_t)sw_width + (size_t)xa;
			for (int y = ya; y <= yb; ++y, iv += dv, fb_row += sw_width, zb_row += sw_width)
			{
				const int ty = ClampI(iv >> 16, 0, ih - 1);
				sw_spr_ctx.dst = fb_row;
				sw_spr_ctx.zbr = zb_row;
				sw_spr_ctx.trow = src8 + ty * iw;
				sw_spr_ctx.count = span_w;
				sw_spr_ctx.iu = iu0;
				sw_spr_add_m8_pmmx();
			}
		}
		else
		{
			sw_ensure_spr_add_lut(cr, cg, cb, sa);
			const uint16_t *const tex = image->pixels;
			if (u_in)
			{
				sw_spr_ctx.key = dkey;
				sw_spr_ctx.du = du;
				uint16_t *fb_row = sw_color + (size_t)ya * (size_t)sw_width + (size_t)xa;
				uint32_t *zb_row = sw_depth + (size_t)ya * (size_t)sw_width + (size_t)xa;
				for (int y = ya; y <= yb; ++y, iv += dv, fb_row += sw_width, zb_row += sw_width)
				{
					const int ty = ClampI(iv >> 16, 0, ih - 1);
					sw_spr_ctx.dst = fb_row;
					sw_spr_ctx.zbr = zb_row;
					sw_spr_ctx.trow = tex + ty * iw;
					sw_spr_ctx.count = span_w;
					sw_spr_ctx.iu = iu0;
					sw_spr_add_565_pmmx();
				}
			}
			else
			{
				for (int y = ya; y <= yb; ++y, iv += dv)
				{
					const int ty = ClampI(iv >> 16, 0, ih - 1);
					const uint16_t *const trow = tex + ty * iw;
					uint16_t *const fb_row = sw_color + (size_t)y * (size_t)sw_width;
					uint32_t *const zb_row = sw_depth + (size_t)y * (size_t)sw_width;
					int iu = iu0;
					for (int x = xa; x <= xb; ++x, iu += du)
					{
						if (dkey < zb_row[x])
							continue;
						const uint16_t texel = trow[ClampI(iu >> 16, 0, iw - 1)];
						if (texel == 0)
							continue;
						const uint32_t add = sw_spr_add_lut[(texel >> 11) & 31u] |
							sw_spr_add_lut[32 + ((texel >> 5) & 63u)] |
							sw_spr_add_lut[96 + (texel & 31u)];
						if (add == 0)
							continue;
						const uint32_t d = fb_row[x];
						uint32_t s = ((d | (d << 16)) & 0x07E0F81Fu) + add;
						const uint32_t c = s & 0x08010020u;
						if (c != 0)
							s = (s | ((c - (c >> 5)) | (c >> 6))) & 0x07E0F81Fu;
						fb_row[x] = (uint16_t)(s | (s >> 16));
					}
				}
			}
		}
	}
	else if (sa == 255u)
	{
		const uint16_t *const tex = image->pixels;
		const int du4 = du << 2;
		unsigned writes = 0;
		for (int y = ya; y <= yb; ++y, iv += dv)
		{
			const int ty = ClampI(iv >> 16, 0, ih - 1);
			const uint16_t *const trow = tex + ty * iw;
			uint16_t *const fb_row = sw_color + (size_t)y * (size_t)sw_width;
			uint32_t *const zb_row = sw_depth + (size_t)y * (size_t)sw_width;
			int iu = iu0;
			int x = xa;
			while (x <= xb)
			{
				if (dkey < zb_row[x])
				{
					while (x + 4 <= xb && dkey < zb_row[x] && dkey < zb_row[x + 1] &&
						dkey < zb_row[x + 2] && dkey < zb_row[x + 3])
					{
						x += 4;
						iu += du4;
					}
					if (x <= xb && dkey < zb_row[x])
					{
						++x; iu += du;
						continue;
					}
					if (x > xb)
						break;
				}
				const uint16_t texel = u_in ? trow[iu >> 16] : trow[ClampI(iu >> 16, 0, iw - 1)];
				if (texel != 0)
				{
					fb_row[x] = (uint16_t)(rhi[(texel >> 11) & 31u] |
						gmid[(texel >> 5) & 63u] | blut[texel & 31u]);
					if (depth_write)
					{
						zb_row[x] = dkey;
						++writes;
					}
				}
				++x; iu += du;
			}
		}
		sw_stats.depth_writes += writes;
	}
	else
	{
		const unsigned dw = 255u - sa;
		uint16_t sr_t[32], sg_t[64], sb_t[32];
		uint16_t dr_t[32], dg_t[64], db_t[32];
		for (int c = 0; c < 32; ++c)
		{
			sr_t[c] = (uint16_t)((unsigned)rlut[c] * sa + 1u);
			sb_t[c] = (uint16_t)((unsigned)blut[c] * sa + 1u);
			dr_t[c] = (uint16_t)((unsigned)c * dw);
			db_t[c] = (uint16_t)((unsigned)c * dw);
		}
		for (int c = 0; c < 64; ++c)
		{
			sg_t[c] = (uint16_t)((unsigned)glut[c] * sa + 1u);
			dg_t[c] = (uint16_t)((unsigned)c * dw);
		}
		const uint16_t *const tex = image->pixels;
		const int du4 = du << 2;
		for (int y = ya; y <= yb; ++y, iv += dv)
		{
			const int ty = ClampI(iv >> 16, 0, ih - 1);
			const uint16_t *const trow = tex + ty * iw;
			uint16_t *const fb_row = sw_color + (size_t)y * (size_t)sw_width;
			uint32_t *const zb_row = sw_depth + (size_t)y * (size_t)sw_width;
			int iu = iu0;
			int x = xa;
			while (x <= xb)
			{
				if (dkey < zb_row[x])
				{
					while (x + 4 <= xb && dkey < zb_row[x] && dkey < zb_row[x + 1] &&
						dkey < zb_row[x + 2] && dkey < zb_row[x + 3])
					{
						x += 4;
						iu += du4;
					}
					if (x <= xb && dkey < zb_row[x])
					{
						++x; iu += du;
						continue;
					}
					if (x > xb)
						break;
				}
				const uint16_t texel = u_in ? trow[iu >> 16] : trow[ClampI(iu >> 16, 0, iw - 1)];
				if (texel != 0)
				{
					const uint16_t dst = fb_row[x];
					const unsigned ra = (unsigned)sr_t[(texel >> 11) & 31u] + (unsigned)dr_t[(dst >> 11) & 31u];
					const unsigned ga = (unsigned)sg_t[(texel >> 5) & 63u] + (unsigned)dg_t[(dst >> 5) & 63u];
					const unsigned ba = (unsigned)sb_t[texel & 31u] + (unsigned)db_t[dst & 31u];
					const unsigned r = (ra + (ra >> 8)) >> 8;
					const unsigned g = (ga + (ga >> 8)) >> 8;
					const unsigned b = (ba + (ba >> 8)) >> 8;
					fb_row[x] = (uint16_t)((r << 11) | (g << 5) | b);
				}
				++x; iu += du;
			}
		}
	}
}

static void draw_sprite_entity(const entity_t *entity, const sw_model_t *model)
{
	if (model->num_frames == 0 || model->sprite_frames == NULL)
		return;
	const sw_sprite_frame_t *frame = &model->sprite_frames[
		((entity->frame % model->num_frames) + model->num_frames) % model->num_frames];
	if (frame->image == NULL)
		return;
	const float scale = entity->scale > 0.0f ? entity->scale : 1.0f;
	const float xl = (float)-frame->origin_x * scale;
	const float xr = (float)(frame->width - frame->origin_x) * scale;
	const float yt = (float)-frame->origin_y * scale;
	const float yb = (float)(frame->height - frame->origin_y) * scale;
	if (!(entity->flags & RF_FIXED) && !(entity->flags & RF_NODEPTHTEST) &&
		frame->image->pixels != NULL && sw_dbg_tag_x < 0)
	{
		const vec3_t delta = {
			entity->origin[0] - sw_refdef.vieworg[0],
			entity->origin[1] - sw_refdef.vieworg[1],
			entity->origin[2] - sw_refdef.vieworg[2]
		};
		const float vz = dot3(delta, view_forward);
		if (vz < SW_NEAR_CLIP)
		{
			++sw_stats.sprite_entities;
			return;
		}
		const float vx = dot3(delta, view_right);
		const float vy = dot3(delta, view_up);
		const float inv_z = 1.0f / vz;
		const float px_z = projection_x * inv_z;
		const float py_z = projection_y * inv_z;
		const float cx = sw_refdef.x + sw_refdef.width * 0.5f + vx * px_z;
		const float cy = sw_refdef.y + sw_refdef.height * 0.5f - vy * py_z;
		const float minx = cx + xl * px_z;
		const float maxx = cx + xr * px_z;
		const float miny = cy - yb * py_z;
		const float maxy = cy - yt * py_z;
		if (maxx < 0.0f || minx >= (float)sw_width || maxy < 0.0f || miny >= (float)sw_height)
		{
			++sw_stats.sprite_entities;
			return;
		}
		if (maxx - minx >= 0.5f && maxy - miny >= 0.5f)
		{
			draw_billboard_rect(entity, frame->image, minx, maxx, miny, maxy, inv_z,
				0.0f, (float)frame->image->height, (float)frame->image->width, 0.0f);
			++sw_stats.sprite_entities;
			return;
		}
	}
	vec3_t up, right;
	sprite_basis(entity, up, right);
	vec3_t points[4];
	const float xoff[4] = { xl, xl, xr, xr };
	const float yoff[4] = { yt, yb, yb, yt };
	const float uv[4][2] = { { 0.0f, 0.0f }, { 0.0f, 1.0f }, { 1.0f, 1.0f }, { 1.0f, 0.0f } };
	for (int i = 0; i < 4; ++i)
		for (int axis = 0; axis < 3; ++axis)
			points[i][axis] = entity->origin[axis] + yoff[i] * up[axis] + xoff[i] * right[axis];
	draw_sprite_poly(entity, (const vec3_t *)points, uv, 4, frame->image, 3);
}

static void draw_dynamic_sprite(const entity_t *entity, const sw_model_t *model)
{
	vec3_t up, right;
	sprite_basis(entity, up, right);
	const sw_image_t *image = sprite_variant_image(entity, model);
	// Fast constant-Z rectangular billboard path: non-RF_FIXED dynamic sprites
	// lie in a single view-Z plane, so depth is constant and UVs are screen-linear.
	if (!(entity->flags & RF_FIXED) && !(entity->flags & RF_NODEPTHTEST) &&
		image != NULL && image->pixels != NULL && sw_dbg_tag_x < 0 &&
		isfinite(entity->verts[0].x) && isfinite(entity->verts[0].y) &&
		isfinite(entity->verts[1].x) && isfinite(entity->verts[1].y) &&
		isfinite(entity->verts[2].x) && isfinite(entity->verts[2].y) &&
		isfinite(entity->verts[3].x) && isfinite(entity->verts[3].y))
	{
		const vec3_t delta = {
			entity->origin[0] - sw_refdef.vieworg[0],
			entity->origin[1] - sw_refdef.vieworg[1],
			entity->origin[2] - sw_refdef.vieworg[2]
		};
		const float vz = dot3(delta, view_forward);
		if (vz < SW_NEAR_CLIP)
		{
			++sw_stats.sprite_entities;
			++sw_stats.dynamic_sprites;
			return;
		}
		const float vx = dot3(delta, view_right);
		const float vy = dot3(delta, view_up);
		const float inv_z = 1.0f / vz;
		const float cx = sw_refdef.x + sw_refdef.width * 0.5f + vx * projection_x * inv_z;
		const float cy = sw_refdef.y + sw_refdef.height * 0.5f - vy * projection_y * inv_z;
		const float sx_scale = entity->scale * projection_x * inv_z;
		const float sy_scale = entity->scale * projection_y * inv_z;
		float px[4], py[4];
		float minx = FLT_MAX, maxx = -FLT_MAX, miny = FLT_MAX, maxy = -FLT_MAX;
		for (int i = 0; i < 4; ++i)
		{
			px[i] = cx + entity->verts[i].x * sx_scale;
			py[i] = cy - entity->verts[i].y * sy_scale;
			if (px[i] < minx) minx = px[i];
			if (px[i] > maxx) maxx = px[i];
			if (py[i] < miny) miny = py[i];
			if (py[i] > maxy) maxy = py[i];
		}
		if (maxx < 0.0f || minx >= (float)sw_width || maxy < 0.0f || miny >= (float)sw_height)
		{
			++sw_stats.sprite_entities;
			++sw_stats.dynamic_sprites;
			return;
		}
		// Check axis-aligned quad (verts pair up on minx/maxx and miny/maxy).
		const float qw = maxx - minx;
		const float qh = maxy - miny;
		if (qw >= 0.5f && qh >= 0.5f)
		{
			int tl = -1, br = -1;
			qboolean rect = true;
			for (int i = 0; i < 4; ++i)
			{
				const qboolean at_l = fabsf(px[i] - minx) < 0.05f;
				const qboolean at_r = fabsf(px[i] - maxx) < 0.05f;
				const qboolean at_t = fabsf(py[i] - miny) < 0.05f;
				const qboolean at_b = fabsf(py[i] - maxy) < 0.05f;
				if ((!at_l && !at_r) || (!at_t && !at_b)) { rect = false; break; }
				if (at_l && at_t) tl = i;
				if (at_r && at_b) br = i;
			}
			if (rect && tl >= 0 && br >= 0)
			{
				draw_billboard_rect(entity, image, minx, maxx, miny, maxy, inv_z,
					entity->verts[tl].s * (float)image->width,
					entity->verts[tl].t * (float)image->height,
					entity->verts[br].s * (float)image->width,
					entity->verts[br].t * (float)image->height);
				++sw_stats.sprite_entities;
				++sw_stats.dynamic_sprites;
				return;
			}
		}
	}
	vec3_t points[4];
	float uv[4][2];
	for (int i = 0; i < 4; ++i)
	{
		if (!isfinite(entity->verts[i].x) || !isfinite(entity->verts[i].y) ||
			!isfinite(entity->verts[i].s) || !isfinite(entity->verts[i].t))
			return;
		for (int axis = 0; axis < 3; ++axis)
			points[i][axis] = entity->origin[axis] +
				entity->scale * entity->verts[i].y * up[axis] +
				entity->scale * entity->verts[i].x * right[axis];
		uv[i][0] = entity->verts[i].s;
		uv[i][1] = entity->verts[i].t;
	}
	draw_sprite_poly(entity, (const vec3_t *)points, (const float (*)[2])uv, 4, image, 0);
}

#define SW_MAX_VARIABLE_VERTS 32
static void draw_variable_sprite(const entity_t *entity, const sw_model_t *model)
{
	if (entity->verts_p == NULL || entity->numVerts < 3 ||
		entity->numVerts > SW_MAX_VARIABLE_VERTS)
		return;
	vec3_t up, right;
	sprite_basis(entity, up, right);
	vec3_t points[SW_MAX_VARIABLE_VERTS];
	float uv[SW_MAX_VARIABLE_VERTS][2];
	for (int i = 0; i < entity->numVerts; ++i)
	{
		if (!isfinite(entity->verts_p[i].x) || !isfinite(entity->verts_p[i].y) ||
			!isfinite(entity->verts_p[i].s) || !isfinite(entity->verts_p[i].t))
			return;
		for (int axis = 0; axis < 3; ++axis)
			points[i][axis] = entity->origin[axis] +
				entity->scale * entity->verts_p[i].y * up[axis] +
				entity->scale * entity->verts_p[i].x * right[axis];
		uv[i][0] = entity->verts_p[i].s;
		uv[i][1] = entity->verts_p[i].t;
	}
	draw_sprite_poly(entity, (const vec3_t *)points, (const float (*)[2])uv,
			entity->numVerts, sprite_variant_image(entity, model), 1);
}

typedef struct sw_line_vtx_s {
	float x, y, iz, u, v;
} sw_line_vtx_t;

typedef struct {
	uint16_t *fb_row;      /*  0 */
	const uint32_t *zb_row;/*  4 */
	int rows;              /*  8 */
	int left_ix;           /* 12 */
	int left_istep;        /* 16 */
	int right_ix;          /* 20 */
	int right_istep;       /* 24 */
	int x_ref;             /* 28 */
	int iu_ref;            /* 32 */
	int it_ref;            /* 36 */
	int du;                /* 40 */
	int dt;                /* 44 */
	int du_y;              /* 48 */
	int dt_y;              /* 52 */
	uint32_t ikey_ref;     /* 56 */
	int ikey_dx;           /* 60 */
	int ikey_dy;           /* 64 */
	const uint16_t *tex;   /* 68 */
	int iw;                /* 72 */
	int iwm1;              /* 76 */
	int ihm1;              /* 80 */
	const uint16_t *rhi;   /* 84 */
	const uint16_t *gmid;  /* 88 */
	const byte *blut;      /* 92 */
	int fb_stride;         /* 96 */
	int zb_stride;         /*100 */
	int width_m1;          /*104 */
	unsigned px_acc;       /*108 */
	unsigned blk_acc;      /*112 */
} sw_line_phase_ctx_t;

typedef char sw_lp_ctx_size_check[sizeof(sw_line_phase_ctx_t) == 116 ? 1 : -1];
typedef char sw_lp_ctx_tex_check[offsetof(sw_line_phase_ctx_t, tex) == 68 ? 1 : -1];
typedef char sw_lp_ctx_px_check[offsetof(sw_line_phase_ctx_t, px_acc) == 108 ? 1 : -1];

static sw_line_phase_ctx_t sw_lp_ctx;
extern void sw_line_phase_add_pmmx(void);

__asm__(
	".intel_syntax noprefix\n"
	".p2align 4\n"
	".globl _sw_line_phase_add_pmmx\n"
	"_sw_line_phase_add_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"sub esp, 12\n"
	"sw_lpa_row:\n"
	"mov eax, DWORD PTR [_sw_lp_ctx+12]\n"
	"mov edx, DWORD PTR [_sw_lp_ctx+20]\n"
	"mov ecx, eax\n"
	"add ecx, DWORD PTR [_sw_lp_ctx+16]\n"
	"mov DWORD PTR [_sw_lp_ctx+12], ecx\n"
	"mov ecx, edx\n"
	"add ecx, DWORD PTR [_sw_lp_ctx+24]\n"
	"mov DWORD PTR [_sw_lp_ctx+20], ecx\n"
	"cmp eax, edx\n"
	"jle sw_lpa_ordered\n"
	"xchg eax, edx\n"
	"sw_lpa_ordered:\n"
	"add eax, 0x7FFF\n"
	"sar eax, 16\n"
	"test eax, eax\n"
	"jns sw_lpa_xa_ge0\n"
	"xor eax, eax\n"
	"sw_lpa_xa_ge0:\n"
	"mov ecx, DWORD PTR [_sw_lp_ctx+104]\n"
	"cmp eax, ecx\n"
	"jle sw_lpa_xa_ok\n"
	"mov eax, ecx\n"
	"sw_lpa_xa_ok:\n"
	"add edx, 0x7FFF\n"
	"sar edx, 16\n"
	"dec edx\n"
	"test edx, edx\n"
	"jns sw_lpa_xb_ge0\n"
	"xor edx, edx\n"
	"sw_lpa_xb_ge0:\n"
	"cmp edx, ecx\n"
	"jle sw_lpa_xb_ok\n"
	"mov edx, ecx\n"
	"sw_lpa_xb_ok:\n"
	"sub edx, eax\n"
	"jl sw_lpa_next_row\n"
	"inc edx\n"
	"mov DWORD PTR [esp+0], edx\n"          /* rem = span_len */
	"inc DWORD PTR [_sw_lp_ctx+112]\n"      /* blk_acc++ */
	"add DWORD PTR [_sw_lp_ctx+108], edx\n" /* px_acc += span_len */
	"mov edi, DWORD PTR [_sw_lp_ctx+0]\n"
	"lea edi, [edi+eax*2]\n"                /* fb = fb_row + xa */
	"mov esi, DWORD PTR [_sw_lp_ctx+4]\n"
	"lea esi, [esi+eax*4]\n"                /* zb = zb_row + xa */
	"sub eax, DWORD PTR [_sw_lp_ctx+28]\n"  /* dx = xa - x_ref */
	"mov ecx, DWORD PTR [_sw_lp_ctx+32]\n"  /* iu_ref */
	"mov ebx, DWORD PTR [_sw_lp_ctx+36]\n"  /* it_ref */
	"mov ebp, DWORD PTR [_sw_lp_ctx+56]\n"  /* ikey_ref */
	"test eax, eax\n"
	"jz sw_lpa_dx0\n"
	"mov edx, eax\n"
	"imul edx, DWORD PTR [_sw_lp_ctx+40]\n"
	"add ecx, edx\n"
	"mov edx, eax\n"
	"imul edx, DWORD PTR [_sw_lp_ctx+44]\n"
	"add ebx, edx\n"
	"imul eax, DWORD PTR [_sw_lp_ctx+60]\n"
	"add ebp, eax\n"
	"sw_lpa_dx0:\n"
	"mov DWORD PTR [esp+4], ecx\n"          /* iu */
	"mov DWORD PTR [esp+8], ebx\n"          /* it */
	"sw_lpa_px:\n"
	"cmp ebp, DWORD PTR [esi]\n"
	"jb sw_lpa_skip\n"
	"mov eax, DWORD PTR [esp+4]\n"          /* iu */
	"sar eax, 16\n"
	"mov edx, DWORD PTR [_sw_lp_ctx+76]\n"  /* iwm1 */
	"cmp eax, edx\n"
	"jbe sw_lpa_tx_ok\n"
	"sar eax, 31\n"
	"not eax\n"
	"and eax, edx\n"
	"sw_lpa_tx_ok:\n"
	"mov ecx, DWORD PTR [esp+8]\n"          /* it */
	"sar ecx, 16\n"
	"mov edx, DWORD PTR [_sw_lp_ctx+80]\n"  /* ihm1 */
	"cmp ecx, edx\n"
	"jbe sw_lpa_ty_ok\n"
	"sar ecx, 31\n"
	"not ecx\n"
	"and ecx, edx\n"
	"sw_lpa_ty_ok:\n"
	"imul ecx, DWORD PTR [_sw_lp_ctx+72]\n" /* ty * iw */
	"add eax, ecx\n"
	"mov edx, DWORD PTR [_sw_lp_ctx+68]\n"  /* tex */
	"movzx eax, WORD PTR [edx+eax*2]\n"     /* texel */
	"test eax, eax\n"
	"jz sw_lpa_skip\n"
	"mov edx, eax\n"
	"and edx, 31\n"
	"mov ecx, DWORD PTR [_sw_lp_ctx+92]\n"  /* blut */
	"movzx ebx, BYTE PTR [ecx+edx]\n"
	"mov edx, eax\n"
	"shr edx, 11\n"
	"mov ecx, DWORD PTR [_sw_lp_ctx+84]\n"  /* rhi */
	"or bx, WORD PTR [ecx+edx*2]\n"
	"shr eax, 5\n"
	"and eax, 63\n"
	"mov ecx, DWORD PTR [_sw_lp_ctx+88]\n"  /* gmid */
	"movzx eax, WORD PTR [ecx+eax*2]\n"
	"shl eax, 16\n"
	"or eax, ebx\n"
	"jz sw_lpa_skip\n"
	"movzx edx, WORD PTR [edi]\n"
	"add eax, DWORD PTR [_sw_rgb565_unpack+edx*4]\n"
	"mov edx, eax\n"
	"and edx, 0x08010020\n"
	"jz sw_lpa_no_ov\n"
	"mov ebx, edx\n"
	"shr ebx, 5\n"
	"sub edx, ebx\n"
	"shr ebx, 1\n"
	"or edx, ebx\n"
	"or eax, edx\n"
	"and eax, 0x07E0F81F\n"
	"sw_lpa_no_ov:\n"
	"mov edx, eax\n"
	"shr edx, 16\n"
	"or eax, edx\n"
	"mov WORD PTR [edi], ax\n"
	"sw_lpa_skip:\n"
	"mov eax, DWORD PTR [_sw_lp_ctx+40]\n"
	"add DWORD PTR [esp+4], eax\n"
	"mov eax, DWORD PTR [_sw_lp_ctx+44]\n"
	"add DWORD PTR [esp+8], eax\n"
	"add ebp, DWORD PTR [_sw_lp_ctx+60]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [esp+0]\n"
	"jnz sw_lpa_px\n"
	"sw_lpa_next_row:\n"
	"mov eax, DWORD PTR [_sw_lp_ctx+96]\n"
	"add DWORD PTR [_sw_lp_ctx+0], eax\n"
	"mov eax, DWORD PTR [_sw_lp_ctx+100]\n"
	"add DWORD PTR [_sw_lp_ctx+4], eax\n"
	"mov eax, DWORD PTR [_sw_lp_ctx+48]\n"
	"add DWORD PTR [_sw_lp_ctx+32], eax\n"
	"mov eax, DWORD PTR [_sw_lp_ctx+52]\n"
	"add DWORD PTR [_sw_lp_ctx+36], eax\n"
	"mov eax, DWORD PTR [_sw_lp_ctx+64]\n"
	"add DWORD PTR [_sw_lp_ctx+56], eax\n"
	"dec DWORD PTR [_sw_lp_ctx+8]\n"
	"jnz sw_lpa_row\n"
	"add esp, 12\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".att_syntax prefix\n");

static void sw_line_tri_fast(const sw_line_vtx_t *a, const sw_line_vtx_t *b, const sw_line_vtx_t *c,
	const sw_image_t *image, const uint16_t *rhi, const uint16_t *gmid, const byte *blut,
	const byte *rlut, const byte *glut, const unsigned salpha,
	const qboolean additive, const qboolean depth_write, const qboolean no_depth_test)
{
	if ((a->x < 0.0f && b->x < 0.0f && c->x < 0.0f) ||
		(a->x >= (float)sw_width && b->x >= (float)sw_width && c->x >= (float)sw_width) ||
		(a->y < 0.0f && b->y < 0.0f && c->y < 0.0f) ||
		(a->y >= (float)sw_height && b->y >= (float)sw_height && c->y >= (float)sw_height))
	{
		++sw_stats.bench_flex_tris_bbox;
		return;
	}
	const float x10 = b->x - a->x, y10 = b->y - a->y;
	const float x20 = c->x - a->x, y20 = c->y - a->y;
	const float denom = x10 * y20 - x20 * y10;
	if (!isfinite(denom) || fabsf(denom) < 0.0001f)
		return;
	const sw_line_vtx_t *verts[3] = { a, b, c };
	int top = 0, bottom = 0;
	if (verts[1]->y < verts[top]->y) top = 1;
	if (verts[2]->y < verts[top]->y) top = 2;
	if (verts[1]->y > verts[bottom]->y) bottom = 1;
	if (verts[2]->y > verts[bottom]->y) bottom = 2;
	const int scan_first = ClampI(sw_ceil_int(verts[top]->y - 0.5f), 0, sw_height - 1);
	const int scan_last = ClampI(sw_ceil_int(verts[bottom]->y - 0.5f) - 1, 0, sw_height - 1);
	if (scan_first > scan_last)
		return;

	const float inv = 1.0f / denom;
	const float gu_x = ((b->u - a->u) * y20 - (c->u - a->u) * y10) * inv;
	const float gu_y = ((c->u - a->u) * x10 - (b->u - a->u) * x20) * inv;
	const float gv_x = ((b->v - a->v) * y20 - (c->v - a->v) * y10) * inv;
	const float gv_y = ((c->v - a->v) * x10 - (b->v - a->v) * x20) * inv;
	const float gw_x = ((b->iz - a->iz) * y20 - (c->iz - a->iz) * y10) * inv;
	const float gw_y = ((c->iz - a->iz) * x10 - (b->iz - a->iz) * x20) * inv;

	const int du = sw_lrint(gu_x * 65536.0f);
	const int dt = sw_lrint(gv_x * 65536.0f);
	const int du_y = sw_lrint(gu_y * 65536.0f);
	const int dt_y = sw_lrint(gv_y * 65536.0f);
	const int ikey_dx = sw_lrint(gw_x * SW_DEPTH_SCALE);
	const int ikey_dy = sw_lrint(gw_y * SW_DEPTH_SCALE);
	const float u0_fp = a->u * 65536.0f;
	const float v0_fp = a->v * 65536.0f;
	const float gux_fp = gu_x * 65536.0f, guy_fp = gu_y * 65536.0f;
	const float gvx_fp = gv_x * 65536.0f, gvy_fp = gv_y * 65536.0f;
	const qboolean int_step_ok =
		fabsf(gux_fp) < 4e6f && fabsf(guy_fp) < 4e6f &&
		fabsf(gvx_fp) < 4e6f && fabsf(gvy_fp) < 4e6f &&
		fabsf(gw_x * SW_DEPTH_SCALE) < 4e6f && fabsf(gw_y * SW_DEPTH_SCALE) < 4e6f;

	const int iw = image->width;
	const int ih = image->height;
	const int iwm1 = iw - 1;
	const int ihm1 = ih - 1;
	const uint16_t *const tex = image->pixels;
	const qboolean single_texel = (iw == 1 && ih == 1);
	const unsigned dw = 255u - salpha;
	uint32_t const_add = 0;
	if (single_texel && additive && tex[0] != 0)
	{
		const uint16_t t0 = tex[0];
		if (salpha == 255u)
			const_add = ((uint32_t)gmid[(t0 >> 5) & 63u] << 16) |
				(uint32_t)rhi[(t0 >> 11) & 31u] | (uint32_t)blut[t0 & 31u];
		else
			const_add = ((((unsigned)glut[(t0 >> 5) & 63u] * salpha * 0x8081u) >> 23) << 21) |
				((((unsigned)rlut[(t0 >> 11) & 31u] * salpha * 0x8081u) >> 23) << 11) |
				(((unsigned)blut[t0 & 31u] * salpha * 0x8081u) >> 23);
	}

	int left_prev = top, left_cur = top, right_prev = top, right_cur = top;
	float left_x = 0.0f, right_x = 0.0f, left_slope = 0.0f, right_slope = 0.0f;
	int left_ix = 0, right_ix = 0, left_istep = 0, right_istep = 0;
	qboolean edges_fixed = false;
	int y = scan_first;
	while (left_cur != bottom && verts[left_cur]->y <= (y + 0.5f))
	{
		left_prev = left_cur;
		if (++left_cur == 3) left_cur = 0;
	}
	while (right_cur != bottom && verts[right_cur]->y <= (y + 0.5f))
	{
		right_prev = right_cur;
		if (--right_cur < 0) right_cur = 2;
	}
	{
		const sw_line_vtx_t *lp0 = verts[left_prev], *lp1 = verts[left_cur];
		const sw_line_vtx_t *rp0 = verts[right_prev], *rp1 = verts[right_cur];
		left_slope = (lp1->y > lp0->y) ? (lp1->x - lp0->x) / (lp1->y - lp0->y) : 0.0f;
		left_x = lp0->x + (lp1->y > lp0->y ? ((y + 0.5f) - lp0->y) * left_slope : 0.0f);
		right_slope = (rp1->y > rp0->y) ? (rp1->x - rp0->x) / (rp1->y - rp0->y) : 0.0f;
		right_x = rp0->x + (rp1->y > rp0->y ? ((y + 0.5f) - rp0->y) * right_slope : 0.0f);
		edges_fixed = fabsf(left_x) < 16000.0f && fabsf(left_slope) < 8192.0f &&
			fabsf(right_x) < 16000.0f && fabsf(right_slope) < 8192.0f;
		if (edges_fixed)
		{
			left_ix = sw_lrint(left_x * 65536.0f);
			left_istep = sw_lrint(left_slope * 65536.0f);
			right_ix = sw_lrint(right_x * 65536.0f);
			right_istep = sw_lrint(right_slope * 65536.0f);
		}
	}
	unsigned writes = 0;
	while (y <= scan_last)
	{
		if (left_cur == bottom && right_cur == bottom && verts[bottom]->y < (y + 0.5f) - 1.0f)
			break;
		int phase_last = scan_last;
		if (left_cur != bottom)
			phase_last = min(phase_last, sw_ceil_int(verts[left_cur]->y - 0.5f) - 1);
		if (right_cur != bottom)
			phase_last = min(phase_last, sw_ceil_int(verts[right_cur]->y - 0.5f) - 1);
		if (phase_last < y)
			phase_last = y;
		int x_ref = 0, iu_ref = 0, it_ref = 0;
		uint32_t ikey_ref = 0;
		qboolean phase_int = false;
		if (edges_fixed && int_step_ok)
		{
			const int min_ix0 = left_ix < right_ix ? left_ix : right_ix;
			x_ref = ClampI((min_ix0 + 0x7FFF) >> 16, 0, sw_width - 1);
			const float yc0 = (float)y + 0.5f - a->y;
			const float xc0 = (float)x_ref + 0.5f - a->x;
			const float w0 = a->iz + gw_x * xc0 + gw_y * yc0;
			const float u0_c = u0_fp + gux_fp * xc0 + guy_fp * yc0;
			const float v0_c = v0_fp + gvx_fp * xc0 + gvy_fp * yc0;
			if (w0 > 0.0f && fabsf(u0_c) < 1e9f && fabsf(v0_c) < 1e9f)
			{
				iu_ref = sw_lrint(u0_c);
				it_ref = sw_lrint(v0_c);
				ikey_ref = sw_depth_key(w0);
				phase_int = true;
			}
		}
		if (phase_int && additive && salpha == 255u && !single_texel && !no_depth_test)
		{
			const int rows = phase_last - y + 1;
			sw_stats.bench_flex_spans += (unsigned)rows;
			sw_lp_ctx.fb_row = sw_color + (size_t)y * (size_t)sw_width;
			sw_lp_ctx.zb_row = sw_depth + (size_t)y * (size_t)sw_width;
			sw_lp_ctx.rows = rows;
			sw_lp_ctx.left_ix = left_ix;
			sw_lp_ctx.left_istep = left_istep;
			sw_lp_ctx.right_ix = right_ix;
			sw_lp_ctx.right_istep = right_istep;
			sw_lp_ctx.x_ref = x_ref;
			sw_lp_ctx.iu_ref = iu_ref;
			sw_lp_ctx.it_ref = it_ref;
			sw_lp_ctx.du = du;
			sw_lp_ctx.dt = dt;
			sw_lp_ctx.du_y = du_y;
			sw_lp_ctx.dt_y = dt_y;
			sw_lp_ctx.ikey_ref = ikey_ref;
			sw_lp_ctx.ikey_dx = ikey_dx;
			sw_lp_ctx.ikey_dy = ikey_dy;
			sw_lp_ctx.tex = tex;
			sw_lp_ctx.iw = iw;
			sw_lp_ctx.iwm1 = iwm1;
			sw_lp_ctx.ihm1 = ihm1;
			sw_lp_ctx.rhi = rhi;
			sw_lp_ctx.gmid = gmid;
			sw_lp_ctx.blut = blut;
			sw_lp_ctx.fb_stride = sw_width * 2;
			sw_lp_ctx.zb_stride = sw_width * 4;
			sw_lp_ctx.width_m1 = sw_width - 1;
			sw_lp_ctx.px_acc = 0;
			sw_lp_ctx.blk_acc = 0;
			sw_line_phase_add_pmmx();
			y = phase_last + 1;
			left_ix = sw_lp_ctx.left_ix;
			right_ix = sw_lp_ctx.right_ix;
			sw_stats.bench_flex_blocks += sw_lp_ctx.blk_acc;
			sw_stats.bench_pixels_flex += sw_lp_ctx.px_acc;
		}
		else
		for (; y <= phase_last; ++y)
		{
			++sw_stats.bench_flex_spans;
			int xa, xb;
			if (edges_fixed)
			{
				const int min_ix = left_ix < right_ix ? left_ix : right_ix;
				const int max_ix = left_ix > right_ix ? left_ix : right_ix;
				xa = ClampI((min_ix + 0x7FFF) >> 16, 0, sw_width - 1);
				xb = ClampI(((max_ix + 0x7FFF) >> 16) - 1, 0, sw_width - 1);
				left_ix += left_istep;
				right_ix += right_istep;
			}
			else
			{
				xa = ClampI(sw_ceil_int(min(left_x, right_x) - 0.5f), 0, sw_width - 1);
				xb = ClampI(sw_ceil_int(max(left_x, right_x) - 0.5f) - 1, 0, sw_width - 1);
				left_x += left_slope;
				right_x += right_slope;
			}
			if (xa > xb)
				continue;
			const float yc = (float)y + 0.5f - a->y;
			const float xc = (float)xa + 0.5f - a->x;
			const float w = a->iz + gw_x * xc + gw_y * yc;
			if (w <= 0.0f)
				continue;
			uint32_t ikey = sw_depth_key(w);
			const int span_len = xb - xa + 1;
			++sw_stats.bench_flex_blocks;
			sw_stats.bench_pixels_flex += (unsigned)span_len;
			uint16_t *const fb_row = sw_color + (size_t)y * (size_t)sw_width;
			uint32_t *const zb_row = sw_depth + (size_t)y * (size_t)sw_width;
			if (additive)
			{
				if (single_texel)
				{
					if (const_add != 0)
					{
						for (int x = xa; x <= xb; ++x, ikey += (uint32_t)ikey_dx)
						{
							if (no_depth_test || ikey >= zb_row[x])
							{
								const uint32_t d = fb_row[x];
								uint32_t s = ((d | (d << 16)) & 0x07E0F81Fu) + const_add;
								const uint32_t ov = s & 0x08010020u;
								if (ov != 0)
									s = (s | ((ov - (ov >> 5)) | (ov >> 6))) & 0x07E0F81Fu;
								fb_row[x] = (uint16_t)(s | (s >> 16));
							}
						}
					}
				}
				else if (salpha == 255u)
				{
					int iu = sw_lrint(u0_fp + gux_fp * xc + guy_fp * yc);
					int it = sw_lrint(v0_fp + gvx_fp * xc + gvy_fp * yc);
					for (int x = xa; x <= xb; ++x, iu += du, it += dt, ikey += (uint32_t)ikey_dx)
					{
						if (no_depth_test || ikey >= zb_row[x])
						{
							int tx = iu >> 16;
							int ty = it >> 16;
							if ((unsigned)tx >= (unsigned)iw) tx = tx < 0 ? 0 : iwm1;
							if ((unsigned)ty >= (unsigned)ih) ty = ty < 0 ? 0 : ihm1;
							const uint16_t texel = tex[ty * iw + tx];
							if (texel != 0)
							{
								const uint32_t add = ((uint32_t)gmid[(texel >> 5) & 63u] << 16) |
									(uint32_t)rhi[(texel >> 11) & 31u] |
									(uint32_t)blut[texel & 31u];
								if (add != 0)
								{
									const uint32_t d = fb_row[x];
									uint32_t s = ((d | (d << 16)) & 0x07E0F81Fu) + add;
									const uint32_t ov = s & 0x08010020u;
									if (ov != 0)
										s = (s | ((ov - (ov >> 5)) | (ov >> 6))) & 0x07E0F81Fu;
									fb_row[x] = (uint16_t)(s | (s >> 16));
								}
							}
						}
					}
				}
				else
				{
					int iu = sw_lrint(u0_fp + gux_fp * xc + guy_fp * yc);
					int it = sw_lrint(v0_fp + gvx_fp * xc + gvy_fp * yc);
					for (int x = xa; x <= xb; ++x, iu += du, it += dt, ikey += (uint32_t)ikey_dx)
					{
						if (no_depth_test || ikey >= zb_row[x])
						{
							int tx = iu >> 16;
							int ty = it >> 16;
							if ((unsigned)tx >= (unsigned)iw) tx = tx < 0 ? 0 : iwm1;
							if ((unsigned)ty >= (unsigned)ih) ty = ty < 0 ? 0 : ihm1;
							const uint16_t texel = tex[ty * iw + tx];
							if (texel != 0)
							{
								const uint32_t add =
									((((unsigned)glut[(texel >> 5) & 63u] * salpha * 0x8081u) >> 23) << 21) |
									((((unsigned)rlut[(texel >> 11) & 31u] * salpha * 0x8081u) >> 23) << 11) |
									(((unsigned)blut[texel & 31u] * salpha * 0x8081u) >> 23);
								if (add != 0)
								{
									const uint32_t d = fb_row[x];
									uint32_t s = ((d | (d << 16)) & 0x07E0F81Fu) + add;
									const uint32_t ov = s & 0x08010020u;
									if (ov != 0)
										s = (s | ((ov - (ov >> 5)) | (ov >> 6))) & 0x07E0F81Fu;
									fb_row[x] = (uint16_t)(s | (s >> 16));
								}
							}
						}
					}
				}
			}
			else if (salpha == 255u)
			{
				int iu = sw_lrint(u0_fp + gux_fp * xc + guy_fp * yc);
				int it = sw_lrint(v0_fp + gvx_fp * xc + gvy_fp * yc);
				for (int x = xa; x <= xb; ++x, iu += du, it += dt, ikey += (uint32_t)ikey_dx)
				{
					if (no_depth_test || ikey >= zb_row[x])
					{
						int tx = iu >> 16;
						int ty = it >> 16;
						if ((unsigned)tx >= (unsigned)iw) tx = tx < 0 ? 0 : iwm1;
						if ((unsigned)ty >= (unsigned)ih) ty = ty < 0 ? 0 : ihm1;
						const uint16_t texel = tex[ty * iw + tx];
						if (texel != 0)
						{
							fb_row[x] = (uint16_t)(rhi[(texel >> 11) & 31u] |
								gmid[(texel >> 5) & 63u] | blut[texel & 31u]);
							if (depth_write && !no_depth_test)
							{
								zb_row[x] = ikey;
								++writes;
							}
						}
					}
				}
			}
			else
			{
				int iu = sw_lrint(u0_fp + gux_fp * xc + guy_fp * yc);
				int it = sw_lrint(v0_fp + gvx_fp * xc + gvy_fp * yc);
				for (int x = xa; x <= xb; ++x, iu += du, it += dt, ikey += (uint32_t)ikey_dx)
				{
					if (no_depth_test || ikey >= zb_row[x])
					{
						int tx = iu >> 16;
						int ty = it >> 16;
						if ((unsigned)tx >= (unsigned)iw) tx = tx < 0 ? 0 : iwm1;
						if ((unsigned)ty >= (unsigned)ih) ty = ty < 0 ? 0 : ihm1;
						const uint16_t texel = tex[ty * iw + tx];
						if (texel != 0)
						{
							const uint16_t dst = fb_row[x];
							const unsigned ra = (unsigned)rlut[(texel >> 11) & 31u] * salpha + 1u + ((dst >> 11) & 31u) * dw;
							const unsigned ga = (unsigned)glut[(texel >> 5) & 63u] * salpha + 1u + ((dst >> 5) & 63u) * dw;
							const unsigned ba = (unsigned)blut[texel & 31u] * salpha + 1u + (dst & 31u) * dw;
							fb_row[x] = (uint16_t)((((ra + (ra >> 8)) >> 8) << 11) |
								(((ga + (ga >> 8)) >> 8) << 5) | ((ba + (ba >> 8)) >> 8));
						}
					}
				}
			}
		}
		if (y > scan_last)
			break;
		qboolean left_changed = false, right_changed = false;
		if (left_cur != bottom && verts[left_cur]->y <= (y + 0.5f))
		{
			do {
				left_prev = left_cur;
				if (++left_cur == 3) left_cur = 0;
			} while (left_cur != bottom && verts[left_cur]->y <= (y + 0.5f));
			const sw_line_vtx_t *lp0 = verts[left_prev], *lp1 = verts[left_cur];
			left_slope = (lp1->y > lp0->y) ? (lp1->x - lp0->x) / (lp1->y - lp0->y) : 0.0f;
			left_x = lp0->x + (lp1->y > lp0->y ? ((y + 0.5f) - lp0->y) * left_slope : 0.0f);
			left_changed = true;
		}
		if (right_cur != bottom && verts[right_cur]->y <= (y + 0.5f))
		{
			do {
				right_prev = right_cur;
				if (--right_cur < 0) right_cur = 2;
			} while (right_cur != bottom && verts[right_cur]->y <= (y + 0.5f));
			const sw_line_vtx_t *rp0 = verts[right_prev], *rp1 = verts[right_cur];
			right_slope = (rp1->y > rp0->y) ? (rp1->x - rp0->x) / (rp1->y - rp0->y) : 0.0f;
			right_x = rp0->x + (rp1->y > rp0->y ? ((y + 0.5f) - rp0->y) * right_slope : 0.0f);
			right_changed = true;
		}
		if (left_changed || right_changed)
		{
			const qboolean was_fixed = edges_fixed;
			if (was_fixed)
			{
				if (!left_changed)
					left_x = (float)left_ix * (1.0f / 65536.0f);
				if (!right_changed)
					right_x = (float)right_ix * (1.0f / 65536.0f);
			}
			edges_fixed = fabsf(left_x) < 16000.0f && fabsf(left_slope) < 8192.0f &&
				fabsf(right_x) < 16000.0f && fabsf(right_slope) < 8192.0f;
			if (edges_fixed)
			{
				if (left_changed || !was_fixed)
				{
					left_ix = sw_lrint(left_x * 65536.0f);
					left_istep = sw_lrint(left_slope * 65536.0f);
				}
				if (right_changed || !was_fixed)
				{
					right_ix = sw_lrint(right_x * 65536.0f);
					right_istep = sw_lrint(right_slope * 65536.0f);
				}
			}
		}
	}
	sw_stats.depth_writes += writes;
	++sw_stats.triangles;
	++sw_stats.flex_triangles;
}

static void draw_line_sprite(const entity_t *entity, const sw_model_t *model)
{
	// Quick near-clip & frustum reject before CrossProduct/sqrtf/draw_sprite_poly.
	const vec3_t ds = {
		entity->startpos[0] - sw_refdef.vieworg[0],
		entity->startpos[1] - sw_refdef.vieworg[1],
		entity->startpos[2] - sw_refdef.vieworg[2]
	};
	const vec3_t de = {
		entity->endpos[0] - sw_refdef.vieworg[0],
		entity->endpos[1] - sw_refdef.vieworg[1],
		entity->endpos[2] - sw_refdef.vieworg[2]
	};
	const float zs = dot3(ds, view_forward);
	const float ze = dot3(de, view_forward);
	if (zs < SW_NEAR_CLIP && ze < SW_NEAR_CLIP)
	{
		++sw_stats.sprite_entities;
		++sw_stats.line_sprites;
		return;
	}
	if (zs >= SW_NEAR_CLIP && ze >= SW_NEAR_CLIP)
	{
		const float half_w = max(fabsf(entity->scale), fabsf(entity->scale2)) * 0.5f;
		const float inv_zprod = 1.0f / (zs * ze);
		const float inv_zs = ze * inv_zprod, inv_ze = zs * inv_zprod;
		const float pad_x = half_w * projection_x * max(inv_zs, inv_ze) + 2.0f;
		const float pad_y = half_w * projection_y * max(inv_zs, inv_ze) + 2.0f;
		const float cx = sw_refdef.x + sw_refdef.width * 0.5f;
		const float cy = sw_refdef.y + sw_refdef.height * 0.5f;
		const float sx0 = cx + dot3(ds, view_right) * projection_x * inv_zs;
		const float sx1 = cx + dot3(de, view_right) * projection_x * inv_ze;
		if ((sx0 + pad_x < 0.0f && sx1 + pad_x < 0.0f) ||
			(sx0 - pad_x >= (float)sw_width && sx1 - pad_x >= (float)sw_width))
		{
			++sw_stats.sprite_entities;
			++sw_stats.line_sprites;
			return;
		}
		const float sy0 = cy - dot3(ds, view_up) * projection_y * inv_zs;
		const float sy1 = cy - dot3(de, view_up) * projection_y * inv_ze;
		if ((sy0 + pad_y < 0.0f && sy1 + pad_y < 0.0f) ||
			(sy0 - pad_y >= (float)sw_height && sy1 - pad_y >= (float)sw_height))
		{
			++sw_stats.sprite_entities;
			++sw_stats.line_sprites;
			return;
		}
		// Fast direct screen-space projection + integer affine rasterizer:
		// dir is perpendicular to view_forward, so corner Z equals zs/ze
		// identically without world_to_view, clip_near, or per-span 1/w.
		const float z_tol = (entity->flags & (RF_TRANS_ADD | RF_TRANS_ADD_ALPHA)) ? 0.50f : 0.15f;
		if (sw_spans_enabled_frame && sw_dbg_tag_x < 0 &&
			fabsf(inv_zs - inv_ze) <= z_tol * max(inv_zs, inv_ze))
		{
			vec3_t diff;
			diff[0] = entity->endpos[0] - entity->startpos[0];
			diff[1] = entity->endpos[1] - entity->startpos[1];
			diff[2] = entity->endpos[2] - entity->startpos[2];
			vec3_t dir;
			CrossProduct(diff, view_forward, dir);
			if (!normalize_checked(dir))
				return;
			const sw_image_t *image = sprite_variant_image(entity, model);
			if (image != NULL && image->pixels != NULL)
			{
				float color[4];
				const qboolean additive = sprite_blend(entity, color);
				const qboolean no_depth_test = (entity->flags & RF_NODEPTHTEST) != 0;
				const qboolean depth_write = !additive && entity->color.a == 255 && !no_depth_test;
				if (!sw_flexlut_ready)
					sw_flex_lut_init();
				const int cr = ClampI(sw_lrint(color[0] * 256.0f), 0, 512);
				const int cg = ClampI(sw_lrint(color[1] * 256.0f), 0, 512);
				const int cb = ClampI(sw_lrint(color[2] * 256.0f), 0, 512);
				const int ca = ClampI(sw_lrint(color[3] * 256.0f), 0, 512);
				const unsigned salpha = min(255u, (255u * (unsigned)ca + 128u) >> 8);
				if (salpha != 0u)
				{
					const float dx_v = dot3(dir, view_right);
					const float dy_v = dot3(dir, view_up);
					const float s0_half = entity->scale * 0.5f;
					const float s1_half = entity->scale2 * 0.5f;
					const float hx0 = dx_v * s0_half * projection_x * inv_zs;
					const float hy0 = -dy_v * s0_half * projection_y * inv_zs;
					const float hx1 = dx_v * s1_half * projection_x * inv_ze;
					const float hy1 = -dy_v * s1_half * projection_y * inv_ze;
					const float tile = entity->tile > 0.0f ? entity->tile : 1.0f;
					const float fw = (float)image->width;
					const float fh = (float)image->height;
					const float vt0 = entity->tileoffset * fh;
					const float vt1 = (entity->tileoffset + tile) * fh;
					const sw_line_vtx_t v0 = { sx0 - hx0, sy0 - hy0, inv_zs, 0.0f, vt0 };
					const sw_line_vtx_t v1 = { sx0 + hx0, sy0 + hy0, inv_zs, fw, vt0 };
					const sw_line_vtx_t v2 = { sx1 + hx1, sy1 + hy1, inv_ze, fw, vt1 };
					int cr_eff = cr, cg_eff = cg, cb_eff = cb;
					unsigned salpha_eff = salpha;
					if (additive && salpha != 255u)
					{
						cr_eff = (int)(((unsigned)cr * salpha + 127u) / 255u);
						cg_eff = (int)(((unsigned)cg * salpha + 127u) / 255u);
						cb_eff = (int)(((unsigned)cb * salpha + 127u) / 255u);
						salpha_eff = 255u;
					}
					const uint16_t *const rhi = sw_flex5r_hi[cr_eff];
					const uint16_t *const gmid = sw_flex6g_mid[cg_eff];
					const byte *const blut = sw_flex5lut[cb_eff];
					const byte *const rlut = sw_flex5lut[cr_eff];
					const byte *const glut = sw_flex6lut[cg_eff];
					sw_line_tri_fast(&v0, &v1, &v2, image, rhi, gmid, blut, rlut, glut,
						salpha_eff, additive, depth_write, no_depth_test);
					if (s1_half != 0.0f)
					{
						const sw_line_vtx_t v3 = { sx1 - hx1, sy1 - hy1, inv_ze, 0.0f, vt1 };
						sw_line_tri_fast(&v0, &v2, &v3, image, rhi, gmid, blut, rlut, glut,
							salpha_eff, additive, depth_write, no_depth_test);
					}
				}
				++sw_stats.sprite_entities;
				++sw_stats.line_sprites;
				return;
			}
		}
	}
	vec3_t diff;
	for (int axis = 0; axis < 3; ++axis)
		diff[axis] = entity->endpos[axis] - entity->startpos[axis];
	vec3_t dir;
	CrossProduct(diff, view_forward, dir);
	if (!normalize_checked(dir))
		return;
	const float tile = entity->tile > 0.0f ? entity->tile : 1.0f;
	vec3_t points[4];
	for (int axis = 0; axis < 3; ++axis)
	{
		const float start_offset = dir[axis] * entity->scale * 0.5f;
		const float end_offset = dir[axis] * entity->scale2 * 0.5f;
		points[0][axis] = entity->startpos[axis] - start_offset;
		points[1][axis] = entity->startpos[axis] + start_offset;
		points[2][axis] = entity->endpos[axis] + end_offset;
		points[3][axis] = entity->endpos[axis] - end_offset;
	}
	const float uv[4][2] = {
		{ 0.0f, entity->tileoffset },
		{ 1.0f, entity->tileoffset },
		{ 1.0f, entity->tileoffset + tile },
		{ 0.0f, entity->tileoffset + tile }
	};
	draw_sprite_poly(entity, (const vec3_t *)points, uv, 4,
			sprite_variant_image(entity, model), 2);
}

typedef struct flex_raster_vertex_s {
	float x;
	float y;
	float z;
	float s;
	float t;
	float red;
	float green;
	float blue;
	float alpha;
} flex_raster_vertex_t;

typedef struct flex_opaque_vertex_s {
	float x;
	float y;
	float inverse_z;
	float s;
	float t;
	float intensity;
} flex_opaque_vertex_t;

static float sw_flex_affine_base[3];

typedef struct flex_screen_vertex_s {
	float x;
	float y;
	float inverse_z;
	float s_over_z;
	float t_over_z;
	float red_over_z;
	float green_over_z;
	float blue_over_z;
	union
	{
		float alpha_over_z;
		// E4 (ideas #4): gouraud scalar for the CLUT path, written ONLY by the
		// opaque tri setup (which never reads alpha_over_z); no size growth.
		float intensity_over_z;
	};
} flex_screen_vertex_t;

static qboolean normalize_checked(vec3_t vector)
{
	const float length_squared = dot3(vector, vector);
	if (!isfinite(length_squared) || length_squared < 0.000001f)
		return false;
	const float inverse_length = 1.0f / sqrtf(length_squared);
	for (int axis = 0; axis < 3; ++axis)
		vector[axis] *= inverse_length;
	return true;
}

static qboolean face_point_inside(const sw_bsp_t *bsp, const dface_t *face, const vec3_t point, const vec3_t normal)
{
	const int first = LittleLong(face->firstedge);
	const int count = LittleShort(face->numedges);
	float sign = 0.0f;
	for (int i = 0; i < count; ++i)
	{
		const int surface_edge = LittleLong(bsp->surfedges[first + i]);
		const int next_surface_edge = LittleLong(bsp->surfedges[first + (i + 1) % count]);
		const int edge_index = abs(surface_edge);
		const int next_edge_index = abs(next_surface_edge);
		const int vertex_index = little_ushort(bsp->edges[edge_index].v[surface_edge >= 0 ? 0 : 1]);
		const int next_vertex_index = little_ushort(bsp->edges[next_edge_index].v[next_surface_edge >= 0 ? 0 : 1]);
		vec3_t edge_vector;
		vec3_t point_vector;
		for (int axis = 0; axis < 3; ++axis)
		{
			edge_vector[axis] = LittleFloat(bsp->vertices[next_vertex_index].point[axis]) - LittleFloat(bsp->vertices[vertex_index].point[axis]);
			point_vector[axis] = point[axis] - LittleFloat(bsp->vertices[vertex_index].point[axis]);
		}
		vec3_t cross;
		CrossProduct(edge_vector, point_vector, cross);
		const float value = dot3(cross, normal);
		if (fabsf(value) <= 0.01f)
			continue;
		if (sign == 0.0f)
			sign = value;
		else if ((value > 0.0f) != (sign > 0.0f))
			return false;
	}
	return true;
}

static qboolean sample_bsp_light(const vec3_t origin, float *red, float *green, float *blue);

// Exact-match test for one world face: the vertical ray from origin downward
// (up to 2048 units, 0.01 upward tolerance) striking the face plane, then a
// point-in-polygon check. Selection keeps the minimum drop; exact ties keep
// the smallest face index (identical to the legacy ascending linear scan).
static qboolean sw_light_face_test(const sw_bsp_t *bsp, const dface_t *face, const vec3_t origin,
	float *nearest, const dface_t **nearest_face, int *nearest_index, vec3_t nearest_point, const int face_index)
{
	const int flags = LittleLong(bsp->texinfo[LittleShort(face->texinfo)].flags);
	if (flags & SURF_FULLBRIGHT)
		return false;
	const dplane_t *plane = &bsp->planes[little_ushort(face->planenum)];
	vec3_t normal = {
		LittleFloat(plane->normal[0]), LittleFloat(plane->normal[1]), LittleFloat(plane->normal[2])
	};
	float distance = LittleFloat(plane->dist);
	if (LittleShort(face->side))
	{
		VectorScale(normal, -1.0f, normal);
		distance = -distance;
	}
	if (fabsf(normal[2]) < 0.0001f)
		return false;
	const float drop = (dot3(normal, origin) - distance) / normal[2];
	if (!isfinite(drop) || drop < -0.01f || drop > 2048.0f)
		return false;
	if (drop > *nearest || (drop == *nearest && face_index >= *nearest_index))
		return false;
	vec3_t point = { origin[0], origin[1], origin[2] - drop };
	if (!face_point_inside(bsp, face, point, normal))
		return false;
	*nearest = drop;
	*nearest_face = face;
	*nearest_index = face_index;
	VectorCopy(point, nearest_point);
	return true;
}

// BSP descent replacement for the legacy full-face linear scan. The vertical
// ray column [origin.z + 0.01, origin.z - 2048] only intersects subtrees whose
// node plane the column crosses; other subtrees cannot contain an accepted
// point, so they are pruned exactly. Leaf faces are de-duplicated by the
// (drop, face_index) selection rule, which matches the linear scan's result.
static void sw_light_descend(const sw_bsp_t *bsp, const vec3_t origin, const int nodenum,
	float *nearest, const dface_t **nearest_face, int *nearest_index, vec3_t nearest_point)
{
	if (nodenum < 0)
	{
		const dleaf_t *leaf = &bsp->leaves[-1 - nodenum];
		const int first = little_ushort(leaf->firstleafface);
		const int count = little_ushort(leaf->numleaffaces);
		for (int i = 0; i < count; ++i)
		{
			const int face_index = little_ushort(bsp->leaffaces[first + i]);
			sw_light_face_test(bsp, &bsp->faces[face_index], origin, nearest, nearest_face, nearest_index, nearest_point, face_index);
		}
		return;
	}
	const dnode_t *node = &bsp->nodes[nodenum];
	const dplane_t *plane = &bsp->planes[LittleLong(node->planenum)];
	const float nz = LittleFloat(plane->normal[2]);
	const float dist = LittleFloat(plane->normal[0]) * origin[0] + LittleFloat(plane->normal[1]) * origin[1] +
		nz * origin[2] - LittleFloat(plane->dist);
	const int side = dist >= 0.0f ? 0 : 1;
	sw_light_descend(bsp, origin, LittleLong(node->children[side]), nearest, nearest_face, nearest_index, nearest_point);
	qboolean cross;
	if (fabsf(nz) >= 0.0001f)
	{
		const float t = dist / nz;
		cross = (t >= -0.5f && t <= 2048.5f);
	}
	else
		cross = (dist >= -0.5f && dist <= 0.5f);
	if (cross)
		sw_light_descend(bsp, origin, LittleLong(node->children[side ^ 1]), nearest, nearest_face, nearest_index, nearest_point);
}

#define SW_LIGHT_RAY_CACHE_SIZE 128
typedef struct sw_light_ray_entry_s {
	const sw_bsp_t *bsp;
	int qx, qy, qz;
	int face_index;
	float s, t;
	float min_s, min_t;
	int lw, lh;
} sw_light_ray_entry_t;
static sw_light_ray_entry_t sw_light_ray_cache[SW_LIGHT_RAY_CACHE_SIZE];

static qboolean sample_bsp_light(const vec3_t origin, float *red, float *green, float *blue)
{
	if (sw_world_model == NULL || sw_world_model->bsp == NULL)
		return false;
	const sw_bsp_t *bsp = sw_world_model->bsp;
	const int qx = sw_lrint(origin[0] * 0.5f);
	const int qy = sw_lrint(origin[1] * 0.5f);
	const int qz = sw_lrint(origin[2] * 0.5f);
	const unsigned slot = (unsigned)((qx * 73856093u) ^ (qy * 19349663u) ^ (qz * 83492791u)) & (SW_LIGHT_RAY_CACHE_SIZE - 1);
	sw_light_ray_entry_t *ent = &sw_light_ray_cache[slot];
	if (ent->bsp == bsp && ent->qx == qx && ent->qy == qy && ent->qz == qz)
	{
		if (ent->face_index < 0 || ent->face_index >= bsp->num_faces)
			return false;
		lightmap_color(bsp, &bsp->faces[ent->face_index], ent->s, ent->t,
			ent->min_s, ent->min_t, ent->lw, ent->lh, red, green, blue);
		return true;
	}
	float nearest = FLT_MAX;
	const dface_t *nearest_face = NULL;
	int nearest_index = bsp->num_faces;
	vec3_t nearest_point = { 0.0f, 0.0f, 0.0f };
	const qboolean descent_ok = bsp->nodes != NULL && bsp->num_nodes > 0 && bsp->leaves != NULL && bsp->leaffaces != NULL;
	if (descent_ok)
		sw_light_descend(bsp, origin, 0, &nearest, &nearest_face, &nearest_index, nearest_point);
	else
	{
		for (int face_index = 0; face_index < bsp->num_faces; ++face_index)
		{
			const dface_t *face = &bsp->faces[face_index];
			if (sw_light_face_test(bsp, face, origin, &nearest, &nearest_face, &nearest_index, nearest_point, face_index))
				continue;
		}
	}
	if (nearest_face == NULL)
	{
		ent->bsp = bsp; ent->qx = qx; ent->qy = qy; ent->qz = qz; ent->face_index = -1;
		return false;
	}
	const texinfo_t *texture = &bsp->texinfo[LittleShort(nearest_face->texinfo)];
	const float s = nearest_point[0] * LittleFloat(texture->vecs[0][0]) + nearest_point[1] * LittleFloat(texture->vecs[0][1]) +
		nearest_point[2] * LittleFloat(texture->vecs[0][2]) + LittleFloat(texture->vecs[0][3]);
	const float t = nearest_point[0] * LittleFloat(texture->vecs[1][0]) + nearest_point[1] * LittleFloat(texture->vecs[1][1]) +
		nearest_point[2] * LittleFloat(texture->vecs[1][2]) + LittleFloat(texture->vecs[1][3]);
	float minimum_s;
	float minimum_t;
	int light_width;
	int light_height;
	const sw_face_packet_t *packet = bsp->packets != NULL && nearest_index >= 0 && nearest_index < bsp->num_faces ?
		&bsp->packets[nearest_index] : NULL;
	if (packet != NULL && packet->verts != NULL)
	{
		minimum_s = packet->light_min_s;
		minimum_t = packet->light_min_t;
		light_width = packet->light_width;
		light_height = packet->light_height;
	}
	else
	{
		minimum_s = FLT_MAX;
		minimum_t = FLT_MAX;
		float maximum_s = -FLT_MAX;
		float maximum_t = -FLT_MAX;
		const int first = LittleLong(nearest_face->firstedge);
		const int count = LittleShort(nearest_face->numedges);
		for (int i = 0; i < count; ++i)
		{
			const int surface_edge = LittleLong(bsp->surfedges[first + i]);
			const int vertex_index = little_ushort(bsp->edges[abs(surface_edge)].v[surface_edge >= 0 ? 0 : 1]);
			const dvertex_t *vertex = &bsp->vertices[vertex_index];
			const float vs = LittleFloat(vertex->point[0]) * LittleFloat(texture->vecs[0][0]) +
				LittleFloat(vertex->point[1]) * LittleFloat(texture->vecs[0][1]) +
				LittleFloat(vertex->point[2]) * LittleFloat(texture->vecs[0][2]) + LittleFloat(texture->vecs[0][3]);
			const float vt = LittleFloat(vertex->point[0]) * LittleFloat(texture->vecs[1][0]) +
				LittleFloat(vertex->point[1]) * LittleFloat(texture->vecs[1][1]) +
				LittleFloat(vertex->point[2]) * LittleFloat(texture->vecs[1][2]) + LittleFloat(texture->vecs[1][3]);
			minimum_s = min(minimum_s, vs);
			minimum_t = min(minimum_t, vt);
			maximum_s = max(maximum_s, vs);
			maximum_t = max(maximum_t, vt);
		}
		minimum_s = floorf(minimum_s / 16.0f) * 16.0f;
		minimum_t = floorf(minimum_t / 16.0f) * 16.0f;
		light_width = (int)((ceilf(maximum_s / 16.0f) * 16.0f - minimum_s) / 16.0f + 1.0f);
		light_height = (int)((ceilf(maximum_t / 16.0f) * 16.0f - minimum_t) / 16.0f + 1.0f);
	}
	ent->bsp = bsp; ent->qx = qx; ent->qy = qy; ent->qz = qz;
	ent->face_index = nearest_index;
	ent->s = s; ent->t = t; ent->min_s = minimum_s; ent->min_t = minimum_t;
	ent->lw = light_width; ent->lh = light_height;
	lightmap_color(bsp, nearest_face, s, t, minimum_s, minimum_t, light_width, light_height, red, green, blue);
	return true;
}

static void flex_light(const entity_t *entity, float light[3])
{
	qboolean sampled = false;
	if (entity->flags & RF_TRANS_ADD_ALPHA)
	{
		light[0] = light[1] = light[2] = entity->color.a / 255.0f;
	}
	else if (entity->flags & RF_FULLBRIGHT)
	{
		light[0] = light[1] = light[2] = 1.0f;
	}
	else if (entity->absLight.r != 0 || entity->absLight.g != 0 || entity->absLight.b != 0)
	{
		light[0] = entity->absLight.r / 255.0f;
		light[1] = entity->absLight.g / 255.0f;
		light[2] = entity->absLight.b / 255.0f;
	}
	else
	{
		sampled = sample_bsp_light(entity->origin, &light[0], &light[1], &light[2]);
		if (!sampled)
			light[0] = light[1] = light[2] = 0.25f;
		for (int i = 0; sw_refdef.dlights != NULL && i < sw_refdef.num_dlights && i < MAX_DLIGHTS; ++i)
		{
			const dlight_t *dynamic = &sw_refdef.dlights[i];
			vec3_t delta;
			VectorSubtract(entity->origin, dynamic->origin, delta);
			const float distance_sq = max(0.0f, dot3(delta, delta));
			const float radius_sq = dynamic->intensity * dynamic->intensity;
			if (distance_sq >= radius_sq)
				continue;
			const float distance = sqrtf(distance_sq);
			const float contribution = max(dynamic->intensity - distance, 0.0f) / 256.0f;
			light[0] += dynamic->color.r / 255.0f * contribution;
			light[1] += dynamic->color.g / 255.0f * contribution;
			light[2] += dynamic->color.b / 255.0f * contribution;
		}
	}
	for (int channel = 0; channel < 3; ++channel)
		light[channel] *= entity->color.c_array[channel] / 255.0f;
	if ((entity->flags & RF_MINLIGHT) && light[0] <= 0.1f && light[1] <= 0.1f && light[2] <= 0.1f)
		light[0] = light[1] = light[2] = 0.1f;
	if (entity->flags & RF_GLOW)
		light[0] = light[1] = light[2] = sinf(sw_refdef.time * 7.0f) * 0.3f + 0.7f;
}

static void interpolate_flex_placement(const Placement_t *current, const Placement_t *old,
	const float move[3], const float front[3], const float back[3], Placement_t *output)
{
	for (int axis = 0; axis < 3; ++axis)
	{
		output->origin[axis] = current->origin[axis] * front[axis] + old->origin[axis] * back[axis] + move[axis];
		output->direction[axis] = current->direction[axis] * front[axis] + old->direction[axis] * back[axis] + move[axis];
		output->up[axis] = current->up[axis] * front[axis] + old->up[axis] * back[axis] + move[axis];
	}
}

static qboolean flex_joint_rotation(const Placement_t *placement, const vec3_t angles, matrix3_t rotation)
{
	vec3_t direction;
	vec3_t up;
	VectorSubtract(placement->direction, placement->origin, direction);
	VectorSubtract(placement->up, placement->origin, up);
	if (!normalize_checked(direction) || !normalize_checked(up))
		return false;
	matrix3_t to_world;
	matrix3_t partial_local;
	matrix3_t angle_rotation;
	matrix3_t temporary;
	vec3_t local_angles = { angles[0], angles[1], angles[2] };
	local_angles[ROLL] += (float)Matricies3FromDirAndUp(direction, up, to_world, partial_local);
	Matrix3FromAngles(local_angles, angle_rotation);
	Matrix3MultByMatrix3(angle_rotation, to_world, temporary);
	Matrix3MultByMatrix3(partial_local, temporary, rotation);
	return true;
}

static qboolean make_flex_rotations(const entity_t *entity, const int count,
	const Placement_t joints[SW_MAX_FLEX_JOINTS], matrix3_t rotations[SW_MAX_FLEX_JOINTS],
	int joint_indices[SW_MAX_FLEX_JOINTS])
{
	if (count < 1 || count > SW_MAX_FLEX_JOINTS || entity->rootJoint < 0 ||
		entity->rootJoint >= MAX_ARRAYED_SKELETAL_JOINTS || sw_ri.skeletalJoints == NULL ||
		sw_ri.jointNodes == NULL)
		return false;
	joint_indices[0] = entity->rootJoint;
	for (int joint = 1; joint < count; ++joint)
	{
		const int node = sw_ri.skeletalJoints[joint_indices[joint - 1]].children;
		if (node < 0 || node >= MAX_ARRAYED_JOINT_NODES)
			return false;
		joint_indices[joint] = sw_ri.jointNodes[node].data;
		if (joint_indices[joint] < 0 || joint_indices[joint] >= MAX_ARRAYED_SKELETAL_JOINTS)
			return false;
	}
	for (int joint = 0; joint < count; ++joint)
	{
		const vec3_t *angles = &sw_ri.skeletalJoints[joint_indices[joint]].angles;
		if (!isfinite((*angles)[0]) || !isfinite((*angles)[1]) || !isfinite((*angles)[2]) ||
			!flex_joint_rotation(&joints[joint], *angles, rotations[joint]))
			return false;
	}
	return true;
}

static unsigned sw_flex_vused[SW_MAX_FLEX_VERTS];
static unsigned sw_flex_vused_seq;

static void rotate_flex_clusters(const sw_flex_t *flex,
	const Placement_t joints[SW_MAX_FLEX_JOINTS],
	const matrix3_t rotations[SW_MAX_FLEX_JOINTS], vec3_t *vertices, const unsigned used_seq)
{
	for (int joint = flex->num_clusters - 1; joint >= 0; --joint)
		for (int index = 0; index < flex->cluster_counts[joint]; ++index)
		{
			const int vi = flex->cluster_vertices[joint][index];
			if (sw_flex_vused[vi] == used_seq)
				RotatePointAboutLocalOrigin(rotations[joint], joints[joint].origin, vertices[vi]);
		}
}

static void entity_transform_basis(const vec3_t origin, const float cr, const float sr, const float cp,
	const float sp, const float cy, const float sy, const vec3_t input, vec3_t output);

static void entity_transform(const entity_t *entity, const vec3_t input, vec3_t output)
{
	const float cr = cosf(-entity->angles[2]);
	const float sr = sinf(-entity->angles[2]);
	const float cp = cosf(-entity->angles[0]);
	const float sp = sinf(-entity->angles[0]);
	const float cy = cosf(entity->angles[1]);
	const float sy = sinf(entity->angles[1]);
	entity_transform_basis(entity->origin, cr, sr, cp, sp, cy, sy, input, output);
}

// View-space position + inverse-z for one flex vertex index, computed once per
// entity per frame (trig is hoisted to the entity level and the transform/order
// is identical to entity_transform + world_to_view + project_flex).
typedef struct flex_proj_cache_s {
	float x;
	float y;
	float z;
	float inverse_z;
	unsigned entity_seq;
} flex_proj_cache_t;
static flex_proj_cache_t sw_flex_proj_cache[SW_MAX_FLEX_VERTS];
static unsigned sw_flex_proj_cache_entity_seq;

static void flex_proj_cache_reset(void)
{
	++sw_flex_proj_cache_entity_seq;
	if (sw_flex_proj_cache_entity_seq == 0)
	{
		for (int i = 0; i < SW_MAX_FLEX_VERTS; ++i)
			sw_flex_proj_cache[i].entity_seq = 0;
		sw_flex_proj_cache_entity_seq = 1;
	}
}

static void entity_transform_basis(const vec3_t origin, const float cr, const float sr, const float cp,
	const float sp, const float cy, const float sy, const vec3_t input, vec3_t output)
{
	const vec3_t roll = { input[0], input[1] * cr - input[2] * sr, input[1] * sr + input[2] * cr };
	const vec3_t pitch = { roll[0] * cp + roll[2] * sp, roll[1], -roll[0] * sp + roll[2] * cp };
	output[0] = pitch[0] * cy - pitch[1] * sy + origin[0];
	output[1] = pitch[0] * sy + pitch[1] * cy + origin[1];
	output[2] = pitch[2] + origin[2];
}

// E7 (census decision from run #78): fuse View x Entity into one 3x3 per
// entity-frame: flex proj fills then cost 9 mul + 9 add per vertex instead of
// 21 mul + 18 add (entity_transform_basis roll/pitch/yaw + world_to_view).
// Reassociates FLOAT position chains only; 2LSB gates arbitrate acceptance.
static void flex_fused_view_matrix(const float cr, const float sr, const float cp, const float sp,
	const float cy, const float sy, const vec3_t origin, float m[3][3], float t[3])
{
	// R = Ryaw * Rpitch * Rroll, matching entity_transform_basis exactly.
	const float r00 = cy * cp;
	const float r01 = cy * sp * sr - sy * cr;
	const float r02 = cy * sp * cr + sy * sr;
	const float r10 = sy * cp;
	const float r11 = sy * sp * sr + cy * cr;
	const float r12 = sy * sp * cr - cy * sr;
	const float r20 = -sp;
	const float r21 = cp * sr;
	const float r22 = cp * cr;
	// M = Vrows . R, t = Vrows . (origin - vieworg)
	const vec3_t* vbasis[3] = { &view_right, &view_up, &view_forward };
	const float rcols[3][3] = {{r00, r01, r02}, {r10, r11, r12}, {r20, r21, r22}};
	const vec3_t o = { origin[0] - sw_refdef.vieworg[0], origin[1] - sw_refdef.vieworg[1],
		origin[2] - sw_refdef.vieworg[2] };
	for (int i = 0; i < 3; ++i)
	{
		const float *v = *vbasis[i];
		m[i][0] = v[0] * rcols[0][0] + v[1] * rcols[1][0] + v[2] * rcols[2][0];
		m[i][1] = v[0] * rcols[0][1] + v[1] * rcols[1][1] + v[2] * rcols[2][1];
		m[i][2] = v[0] * rcols[0][2] + v[1] * rcols[1][2] + v[2] * rcols[2][2];
		t[i] = dot3(v, o);
	}
}

static int clip_flex_near(const flex_raster_vertex_t input[3], flex_raster_vertex_t output[5])
{
	int output_count = 0;
	for (int i = 0; i < 3; ++i)
	{
		const flex_raster_vertex_t current = input[i];
		const flex_raster_vertex_t previous = input[(i + 2) % 3];
		const qboolean current_inside = current.z >= SW_NEAR_CLIP;
		const qboolean previous_inside = previous.z >= SW_NEAR_CLIP;
		if (current_inside != previous_inside)
		{
			const float fraction = (SW_NEAR_CLIP - previous.z) / (current.z - previous.z);
			flex_raster_vertex_t intersection;
			float *destination = &intersection.x;
			const float *from = &previous.x;
			const float *to = &current.x;
			for (int field = 0; field < 9; ++field)
				destination[field] = from[field] + (to[field] - from[field]) * fraction;
			intersection.z = SW_NEAR_CLIP;
			output[output_count++] = intersection;
		}
		if (current_inside)
			output[output_count++] = current;
	}
	return output_count;
}

static flex_screen_vertex_t project_flex(const flex_raster_vertex_t vertex)
{
	const float inverse_z = 1.0f / vertex.z;
	flex_screen_vertex_t output;
	output.x = sw_refdef.x + sw_refdef.width * 0.5f + vertex.x * projection_x * inverse_z;
	output.y = sw_refdef.y + sw_refdef.height * 0.5f - vertex.y * projection_y * inverse_z;
	output.inverse_z = inverse_z;
	output.s_over_z = vertex.s * inverse_z;
	output.t_over_z = vertex.t * inverse_z;
	output.red_over_z = vertex.red * inverse_z;
	output.green_over_z = vertex.green * inverse_z;
	output.blue_over_z = vertex.blue * inverse_z;
	output.alpha_over_z = vertex.alpha * inverse_z;
	return output;
}

static float flex_edge(const flex_screen_vertex_t a, const flex_screen_vertex_t b, const float x, const float y)
{
	return (x - a.x) * (b.y - a.y) - (y - a.y) * (b.x - a.x);
}

// Span-engine triangle raster for flex models and sprites: 32-pixel subdivided
// affine stepping of the five perspective attributes (s/t/r/g/b/a over z) plus
// affine inverse-z. Gouraud color and alpha are interpolated with the same
// fixed-point granularity as the world lightmap path (+/-1 LSB tolerance).
// ---------------------------------------------------------------------------
// E4 (ideas #4): intensity-shade CLUT for flex opaque spans.
// One table per current entity-light key: clut[level][skin8] = packed 565 of
// (texel_rgb x base_light x level_fraction) computed with EXACTLY the integer
// ops the per-pixel path uses, so at the quantization centers the result is
// bit-identical to the lerped vcolor path; error = intensity quantization only.
// env H2DOS_SW_CLUT=<levels> (16/32/64/128 for the fidelity sweep); unset = off.
#define SW_CLUT_MAX_LEVELS 128
#define SW_CLUT_SLOTS 16
static uint16_t sw_shade_clut[SW_CLUT_SLOTS][SW_CLUT_MAX_LEVELS][256];
static unsigned sw_clut_keys[SW_CLUT_SLOTS];
static const sw_image_t *sw_clut_skins[SW_CLUT_SLOTS];
static int sw_clut_levels = -1;
static int sw_clut_next_slot;
static qboolean sw_clut_frame;  // cached once per frame (hot branches must not re-parse)

static qboolean sw_clut_enabled(void)
{
	if (sw_clut_levels < 0)
	{
		const char *spec = getenv("H2DOS_SW_CLUT");
		int v = spec != NULL ? atoi(spec) : 0;
		if (v != 16 && v != 32 && v != 64 && v != 128)
			v = 0;
		sw_clut_levels = v;
	}
	return sw_clut_levels >= 16;
}

static unsigned sw_clut_key_of(const float base_light[3])
{
	// Quantize at 1/8 intensity for smooth lighting without rebuild storms.
	const int qr = ClampI(sw_lrint(base_light[0] * 8.0f), 0, 255);
	const int qg = ClampI(sw_lrint(base_light[1] * 8.0f), 0, 255);
	const int qb = ClampI(sw_lrint(base_light[2] * 8.0f), 0, 255);
	return ((unsigned)qr << 16) | ((unsigned)qg << 8) | (unsigned)qb;
}

static int sw_clut_build(const float base_light[3], const uint16_t pal565[256], const int levels, const int slot)
{
	const int bl_q[3] = {
		min(512, max(0, sw_lrint(base_light[0] * 256.0f))),
		min(512, max(0, sw_lrint(base_light[1] * 256.0f))),
		min(512, max(0, sw_lrint(base_light[2] * 256.0f))),
	};
	for (int level = 0; level < levels; ++level)
	{
		const int shade = (level * 512) / levels + (256 / levels);
		for (int idx = 0; idx < 256; ++idx)
		{
			const uint16_t texel = pal565[idx];
			const unsigned tr = (texel >> 8) & 0xF8u;
			const unsigned tg = (texel >> 3) & 0xFCu;
			const unsigned tb = (texel << 3) & 0xF8u;
			const unsigned mr = ((tr * (unsigned)bl_q[0] * (unsigned)shade + 32768u) >> 16);
			const unsigned mg = ((tg * (unsigned)bl_q[1] * (unsigned)shade + 32768u) >> 16);
			const unsigned mb = ((tb * (unsigned)bl_q[2] * (unsigned)shade + 32768u) >> 16);
			sw_shade_clut[slot][level][idx] = SW_RGB565(min(255u, mr), min(255u, mg), min(255u, mb));
		}
	}
	return slot;
}

static int sw_clut_cur;
static void sw_clut_select(const float base_light[3], const sw_image_t *skin)
{
	const unsigned key = sw_clut_key_of(base_light);
	for (int i = 0; i < SW_CLUT_SLOTS; ++i)
		if (sw_clut_skins[i] == skin && sw_clut_keys[i] == key)
		{
			sw_clut_cur = i;
			return;
		}
	const int slot = sw_clut_next_slot;
	sw_clut_next_slot = (sw_clut_next_slot + 1) & (SW_CLUT_SLOTS - 1);
	sw_clut_cur = sw_clut_build(base_light, skin->pal565, sw_clut_levels, slot);
	sw_clut_keys[slot] = key;
	sw_clut_skins[slot] = skin;
}

static void span_raster_flex_triangle(const flex_screen_vertex_t a, const flex_screen_vertex_t b,
	const flex_screen_vertex_t c, const sw_image_t *image, const qboolean depth_write, const qboolean additive)
{
	if (image == NULL || image->pixels == NULL)
		return;
	if ((a.x < 0.0f && b.x < 0.0f && c.x < 0.0f) || (a.x >= (float)sw_width && b.x >= (float)sw_width && c.x >= (float)sw_width) ||
		(a.y < 0.0f && b.y < 0.0f && c.y < 0.0f) || (a.y >= (float)sw_height && b.y >= (float)sw_height && c.y >= (float)sw_height))
	{
		++sw_stats.bench_flex_tris_bbox;
		return;
	}
	if (a.inverse_z <= 0.0f && b.inverse_z <= 0.0f && c.inverse_z <= 0.0f)
	{
		++sw_stats.bench_flex_tris_behind;
		return;
	}
	const float x10 = b.x - a.x, y10 = b.y - a.y;
	const float x20 = c.x - a.x, y20 = c.y - a.y;
	const float denom = x10 * y20 - x20 * y10;
	if (!isfinite(denom) || fabsf(denom) < 0.0001f)
		return;
	const float inv = 1.0f / denom;
	float guz_x, guz_y, gvz_x, gvz_y, gw_x, gw_y;
	float gr_x = 0.0f, gr_y = 0.0f, gg_x = 0.0f, gg_y = 0.0f, gb_x = 0.0f, gb_y = 0.0f, ga_x = 0.0f, ga_y = 0.0f;
#define SWF_GRAD(attr, ox, oy) do { \
		const float p10 = b.attr - a.attr; \
		const float p20 = c.attr - a.attr; \
		ox = (p10 * y20 - p20 * y10) * inv; \
		oy = (p20 * x10 - p10 * x20) * inv; \
	} while (0)
	SWF_GRAD(s_over_z, guz_x, guz_y);
	SWF_GRAD(t_over_z, gvz_x, gvz_y);
	SWF_GRAD(inverse_z, gw_x, gw_y);

	const flex_screen_vertex_t *verts[3] = { &a, &b, &c };
	int top = 0, bottom = 0;
	for (int i = 1; i < 3; ++i)
	{
		if (verts[i]->y < verts[top]->y) top = i;
		if (verts[i]->y > verts[bottom]->y) bottom = i;
	}
	const qboolean no_depth_test = sw_sprite_no_depth_test;
	const int scan_first = ClampI(sw_ceil_int(verts[top]->y - 0.5f), 0, sw_height - 1);
	const int scan_last = ClampI(sw_ceil_int(verts[bottom]->y - 0.5f) - 1, 0, sw_height - 1);
	if (scan_first > scan_last)
		return;
	const int face_ikey_step = sw_lrint(gw_x * SW_DEPTH_SCALE);
	// Constant-color fast path (all sprites and flat-colored decals): avoids
	// 4 perspective color gradients, per-block color stepping, and /255 divides.
	const float ia_w = a.inverse_z > 0.0f ? 1.0f / a.inverse_z : 0.0f;
	const float ib_w = b.inverse_z > 0.0f ? 1.0f / b.inverse_z : 0.0f;
	const float ic_w = c.inverse_z > 0.0f ? 1.0f / c.inverse_z : 0.0f;
	const float ca_r = a.red_over_z * ia_w, ca_g = a.green_over_z * ia_w, ca_b = a.blue_over_z * ia_w, ca_a = a.alpha_over_z * ia_w;
	const qboolean const_color = sw_dbg_tag_x < 0 &&
		fabsf(ca_r - b.red_over_z * ib_w) < 0.002f && fabsf(ca_r - c.red_over_z * ic_w) < 0.002f &&
		fabsf(ca_g - b.green_over_z * ib_w) < 0.002f && fabsf(ca_g - c.green_over_z * ic_w) < 0.002f &&
		fabsf(ca_b - b.blue_over_z * ib_w) < 0.002f && fabsf(ca_b - c.blue_over_z * ic_w) < 0.002f &&
		fabsf(ca_a - b.alpha_over_z * ib_w) < 0.002f && fabsf(ca_a - c.alpha_over_z * ic_w) < 0.002f;
	if (!const_color)
	{
		SWF_GRAD(red_over_z, gr_x, gr_y);
		SWF_GRAD(green_over_z, gg_x, gg_y);
		SWF_GRAD(blue_over_z, gb_x, gb_y);
		SWF_GRAD(alpha_over_z, ga_x, ga_y);
	}
#undef SWF_GRAD
	if (const_color)
	{
		if (!sw_flexlut_ready)
			sw_flex_lut_init();
		const int cr = ClampI(sw_lrint(ca_r * 256.0f), 0, 512);
		const int cg = ClampI(sw_lrint(ca_g * 256.0f), 0, 512);
		const int cb = ClampI(sw_lrint(ca_b * 256.0f), 0, 512);
		const int ca = ClampI(sw_lrint(ca_a * 256.0f), 0, 512);
		const unsigned salpha = min(255u, (255u * (unsigned)ca + 128u) >> 8);
		if (salpha == 0u)
			return;
		const unsigned dw = 255u - salpha;
		const byte *const rlut = sw_flex5lut[cr];
		const byte *const glut = sw_flex6lut[cg];
		const byte *const blut = sw_flex5lut[cb];
		const uint16_t *const rhi = sw_flex5r_hi[cr];
		const uint16_t *const gmid = sw_flex6g_mid[cg];
		const int iw = image->width;
		const int ih = image->height;
		const uint16_t *const tex = image->pixels;
		const qboolean flat_z = fabsf(gw_x) < 1e-7f;
		uint16_t sr_t[32], sg_t[64], sb_t[32], dr_t[32], dg_t[64], db_t[32];
		if (additive && salpha != 255u)
		{
			sw_ensure_spr_add_lut(cr, cg, cb, salpha);
		}
		else if (!additive && salpha != 255u)
		{
			for (int ci = 0; ci < 32; ++ci)
			{
				sr_t[ci] = (uint16_t)((unsigned)rlut[ci] * salpha + 1u);
				sb_t[ci] = (uint16_t)((unsigned)blut[ci] * salpha + 1u);
				dr_t[ci] = (uint16_t)((unsigned)ci * dw);
				db_t[ci] = (uint16_t)((unsigned)ci * dw);
			}
			for (int ci = 0; ci < 64; ++ci)
			{
				sg_t[ci] = (uint16_t)((unsigned)glut[ci] * salpha + 1u);
				dg_t[ci] = (uint16_t)((unsigned)ci * dw);
			}
		}
		int left_prev = top, left_cur = top, right_prev = top, right_cur = top;
		float left_x = 0.0f, right_x = 0.0f, left_slope = 0.0f, right_slope = 0.0f;
		for (int y = scan_first; y <= scan_last; ++y)
		{
			++sw_stats.bench_flex_spans;
			const float y_center = (float)y + 0.5f - a.y;
			const int old_left_prev = left_prev, old_right_prev = right_prev;
			while (left_cur != bottom && verts[left_cur]->y <= (y + 0.5f))
			{
				left_prev = left_cur;
				if (++left_cur == 3) left_cur = 0;
			}
			while (right_cur != bottom && verts[right_cur]->y <= (y + 0.5f))
			{
				right_prev = right_cur;
				if (--right_cur < 0) right_cur = 2;
			}
			const flex_screen_vertex_t *lp0 = verts[left_prev], *lp1 = verts[left_cur];
			const flex_screen_vertex_t *rp0 = verts[right_prev], *rp1 = verts[right_cur];
			if (left_prev != old_left_prev || y == scan_first)
			{
				left_slope = (lp1->y > lp0->y) ? (lp1->x - lp0->x) / (lp1->y - lp0->y) : 0.0f;
				left_x = lp0->x + (lp1->y > lp0->y ? ((y + 0.5f) - lp0->y) * left_slope : 0.0f);
			}
			else
				left_x += left_slope;
			if (right_prev != old_right_prev || y == scan_first)
			{
				right_slope = (rp1->y > rp0->y) ? (rp1->x - rp0->x) / (rp1->y - rp0->y) : 0.0f;
				right_x = rp0->x + (rp1->y > rp0->y ? ((y + 0.5f) - rp0->y) * right_slope : 0.0f);
			}
			else
				right_x += right_slope;
			const int xa = ClampI(sw_ceil_int(min(left_x, right_x) - 0.5f), 0, sw_width - 1);
			const int xb = ClampI(sw_ceil_int(max(left_x, right_x) - 0.5f) - 1, 0, sw_width - 1);
			if (xa > xb)
				continue;
			const float x_center = (float)xa + 0.5f - a.x;
			float uz = a.s_over_z + guz_x * x_center + guz_y * y_center;
			float vz = a.t_over_z + gvz_x * x_center + gvz_y * y_center;
			float w = a.inverse_z + gw_x * x_center + gw_y * y_center;
			if (w <= 0.0f)
				continue;
			uint16_t *const fb_row = sw_color + (size_t)y * sw_width;
			uint32_t *const zb_row = sw_depth + (size_t)y * sw_width;
			int x = xa;
			int remaining = xb - xa + 1;
			float iz0 = 1.0f / w;
			float u0 = uz * iz0;
			float v0b = vz * iz0;
			while (remaining > 0)
			{
				const qboolean span_flat = flat_z ||
					(remaining == 1) ||
					(remaining <= 16 && fabsf(gw_x * (float)remaining) < 0.005f * w);
				const int block = span_flat ? remaining : (remaining <= 64 ? remaining : 64);
				++sw_stats.bench_flex_blocks;
				if (w <= 0.0f)
					break;
				int iu = sw_lrint(u0 * 65536.0f);
				int it = sw_lrint(v0b * 65536.0f);
				int du = 0, dt = 0;
				float w_end = w, uz_next = uz, vz_next = vz, u1 = u0, v1b = v0b;
				if (block == 1)
				{
					// Single-pixel span: no step or second divide needed.
				}
				else if (span_flat)
				{
					du = sw_lrint(guz_x * iz0 * 65536.0f);
					dt = sw_lrint(gvz_x * iz0 * 65536.0f);
				}
				else
				{
					const float fblock = (float)block;
					w_end = w + gw_x * fblock;
					const float iz1 = 1.0f / max(w_end, 1e-20f);
					uz_next = uz + guz_x * fblock;
					vz_next = vz + gvz_x * fblock;
					u1 = uz_next * iz1;
					v1b = vz_next * iz1;
					const float inv_s = 65536.0f * SW_INV_WIDTH(block);
					du = sw_lrint((u1 - u0) * inv_s);
					dt = sw_lrint((v1b - v0b) * inv_s);
				}
				uint32_t ikey = sw_depth_key(w);
				sw_stats.bench_pixels_flex += (unsigned)block;
				unsigned writes = 0;
				const int x_end = x + block;
				const int iu_last = iu + (block - 1) * du;
				const int it_last = it + (block - 1) * dt;
				const qboolean uv_in = iu >= 0 && (iu >> 16) < iw && iu_last >= 0 && (iu_last >> 16) < iw &&
					it >= 0 && (it >> 16) < ih && it_last >= 0 && (it_last >> 16) < ih;
				if (additive)
				{
					if (salpha == 255u && !no_depth_test && uv_in && block >= 4)
					{
						sw_fadd_ctx.fb = fb_row + x;
						sw_fadd_ctx.zb = zb_row + x;
						sw_fadd_ctx.tex = tex;
						sw_fadd_ctx.iw = iw;
						sw_fadd_ctx.count = block;
						sw_fadd_ctx.iu = iu;
						sw_fadd_ctx.it = it;
						sw_fadd_ctx.du = du;
						sw_fadd_ctx.dt = dt;
						sw_fadd_ctx.ikey = ikey;
						sw_fadd_ctx.ikey_step = face_ikey_step;
						sw_fadd_ctx.rhi = rhi;
						sw_fadd_ctx.gmid = gmid;
						sw_fadd_ctx.blut = blut;
						sw_flex_add_span_pmmx();
						x = x_end;
					}
					else if (salpha == 255u)
					{
						for (; x < x_end; ++x)
						{
							if (no_depth_test || ikey >= zb_row[x])
							{
								const uint16_t texel = uv_in
									? tex[(it >> 16) * iw + (iu >> 16)]
									: tex[ClampI(it >> 16, 0, ih - 1) * iw + ClampI(iu >> 16, 0, iw - 1)];
								if (texel != 0)
								{
									const uint32_t add = ((uint32_t)gmid[(texel >> 5) & 63u] << 16) |
										(uint32_t)rhi[(texel >> 11) & 31u] |
										(uint32_t)blut[texel & 31u];
									if (add != 0)
									{
										const uint32_t d = fb_row[x];
										uint32_t s = ((d | (d << 16)) & 0x07E0F81Fu) + add;
										const uint32_t ov = s & 0x08010020u;
										if (ov != 0)
											s = (s | ((ov - (ov >> 5)) | (ov >> 6))) & 0x07E0F81Fu;
										fb_row[x] = (uint16_t)(s | (s >> 16));
									}
								}
							}
							iu += du; it += dt; ikey += (uint32_t)face_ikey_step;
						}
					}
					else
					{
						for (; x < x_end; ++x)
						{
							if (no_depth_test || ikey >= zb_row[x])
							{
								const uint16_t texel = uv_in
									? tex[(it >> 16) * iw + (iu >> 16)]
									: tex[ClampI(it >> 16, 0, ih - 1) * iw + ClampI(iu >> 16, 0, iw - 1)];
								if (texel != 0)
								{
									const uint32_t add = sw_spr_add_lut[(texel >> 11) & 31u] |
										sw_spr_add_lut[32 + ((texel >> 5) & 63u)] |
										sw_spr_add_lut[96 + (texel & 31u)];
									if (add != 0)
									{
										const uint32_t d = fb_row[x];
										uint32_t s = ((d | (d << 16)) & 0x07E0F81Fu) + add;
										const uint32_t ov = s & 0x08010020u;
										if (ov != 0)
											s = (s | ((ov - (ov >> 5)) | (ov >> 6))) & 0x07E0F81Fu;
										fb_row[x] = (uint16_t)(s | (s >> 16));
									}
								}
							}
							iu += du; it += dt; ikey += (uint32_t)face_ikey_step;
						}
					}
				}
				else if (salpha == 255u)
				{
					for (; x < x_end; ++x)
					{
						if (no_depth_test || ikey >= zb_row[x])
						{
							const uint16_t texel = uv_in
								? tex[(it >> 16) * iw + (iu >> 16)]
								: tex[ClampI(it >> 16, 0, ih - 1) * iw + ClampI(iu >> 16, 0, iw - 1)];
							if (texel != 0)
							{
								fb_row[x] = (uint16_t)(rhi[(texel >> 11) & 31u] |
									gmid[(texel >> 5) & 63u] | blut[texel & 31u]);
								if (depth_write && !no_depth_test)
								{
									zb_row[x] = ikey;
									++writes;
								}
							}
						}
						iu += du; it += dt; ikey += (uint32_t)face_ikey_step;
					}
				}
				else
				{
					for (; x < x_end; ++x)
					{
						if (no_depth_test || ikey >= zb_row[x])
						{
							const uint16_t texel = uv_in
								? tex[(it >> 16) * iw + (iu >> 16)]
								: tex[ClampI(it >> 16, 0, ih - 1) * iw + ClampI(iu >> 16, 0, iw - 1)];
							if (texel != 0)
							{
								const uint16_t dst = fb_row[x];
								const unsigned ra = (unsigned)sr_t[(texel >> 11) & 31u] + (unsigned)dr_t[(dst >> 11) & 31u];
								const unsigned ga = (unsigned)sg_t[(texel >> 5) & 63u] + (unsigned)dg_t[(dst >> 5) & 63u];
								const unsigned ba = (unsigned)sb_t[texel & 31u] + (unsigned)db_t[dst & 31u];
								const unsigned r = (ra + (ra >> 8)) >> 8;
								const unsigned g = (ga + (ga >> 8)) >> 8;
								const unsigned b_c = (ba + (ba >> 8)) >> 8;
								fb_row[x] = (uint16_t)((r << 11) | (g << 5) | b_c);
							}
						}
						iu += du; it += dt; ikey += (uint32_t)face_ikey_step;
					}
				}
				sw_stats.depth_writes += writes;
				uz = uz_next; vz = vz_next; u0 = u1; v0b = v1b; w = w_end;
				remaining -= block;
			}
		}
		++sw_stats.triangles;
		if (sw_bench_tri_category == 1)
			++sw_stats.flex_triangles;
		return;
	}
	int left_prev = top, left_cur = top, right_prev = top, right_cur = top;
	float left_x = 0.0f, right_x = 0.0f, left_slope = 0.0f, right_slope = 0.0f;
	for (int y = scan_first; y <= scan_last; ++y)
	{
		++sw_stats.bench_flex_spans;
		const float y_center = y + 0.5f - a.y;
		const int old_left_prev = left_prev, old_right_prev = right_prev;
		while (left_cur != bottom && verts[left_cur]->y <= (y + 0.5f))
		{
			left_prev = left_cur;
			left_cur = (left_cur + 1) % 3;
		}
		while (right_cur != bottom && verts[right_cur]->y <= (y + 0.5f))
		{
			right_prev = right_cur;
			right_cur = (right_cur + 3 - 1) % 3;
		}
		const flex_screen_vertex_t *lp0 = verts[left_prev], *lp1 = verts[left_cur];
		const flex_screen_vertex_t *rp0 = verts[right_prev], *rp1 = verts[right_cur];
		if (left_prev != old_left_prev || y == scan_first)
		{
			left_slope = (lp1->y > lp0->y) ? (lp1->x - lp0->x) / (lp1->y - lp0->y) : 0.0f;
			left_x = lp0->x + (lp1->y > lp0->y ? ((y + 0.5f) - lp0->y) * left_slope : 0.0f);
		}
		else
			left_x += left_slope;
		if (right_prev != old_right_prev || y == scan_first)
		{
			right_slope = (rp1->y > rp0->y) ? (rp1->x - rp0->x) / (rp1->y - rp0->y) : 0.0f;
			right_x = rp0->x + (rp1->y > rp0->y ? ((y + 0.5f) - rp0->y) * right_slope : 0.0f);
		}
		else
			right_x += right_slope;
		int xa = ClampI((int)ceilf(min(left_x, right_x) - 0.5f), 0, sw_width - 1);
		int xb = ClampI((int)ceilf(max(left_x, right_x) - 0.5f) - 1, 0, sw_width - 1);
		if (xa > xb)
			continue;
		const float x_center = xa + 0.5f - a.x;
		float uz = a.s_over_z + guz_x * x_center + guz_y * y_center;
		float vz = a.t_over_z + gvz_x * x_center + gvz_y * y_center;
		float w = a.inverse_z + gw_x * x_center + gw_y * y_center;
		float rz = a.red_over_z + gr_x * x_center + gr_y * y_center;
		float gz = a.green_over_z + gg_x * x_center + gg_y * y_center;
		float bz = a.blue_over_z + gb_x * x_center + gb_y * y_center;
		float az = a.alpha_over_z + ga_x * x_center + ga_y * y_center;
		uint16_t *const fb_row = sw_color + (size_t)y * sw_width;
		uint32_t *const zb_row = sw_depth + (size_t)y * sw_width;
		int x = xa;
		int remaining = xb - xa + 1;
		while (remaining > 0)
		{
			// Tiny tris: most spans fit one block; merging blocks that a 16px
			// x-boundary would split cuts one conversion-heavy prologue. Step
			// quantization differences stay inside the fixed-point budget.
			const int block = min(remaining, SW_SPAN_STEP);
			++sw_stats.bench_flex_blocks;
			if (w <= 0.0f)
				break;
			const float w_end = w + gw_x * block;
			const float iz0 = 1.0f / w;
			const float iz1 = 1.0f / max(w_end, 1e-20f);
			const float u0 = uz * iz0, u1 = (uz + guz_x * block) * iz1;
			const float v0b = vz * iz0, v1b = (vz + gvz_x * block) * iz1;
			const float r0 = rz * iz0, r1 = (rz + gr_x * block) * iz1;
			const float g0 = gz * iz0, g1 = (gz + gg_x * block) * iz1;
			const float b0c = bz * iz0, b1c = (bz + gb_x * block) * iz1;
			const float a0c = az * iz0, a1c = (az + ga_x * block) * iz1;
			int iu = (int)(u0 * 65536.0f);
			int it = (int)(v0b * 65536.0f);
			int ir = (int)(r0 * 131072.0f);
			int ig = (int)(g0 * 131072.0f);
			int ib = (int)(b0c * 131072.0f);
			int ia = (int)(a0c * 131072.0f);
			const int du = (int)((u1 - u0) * 65536.0f * SW_INV_WIDTH(block));
			const int dt = (int)((v1b - v0b) * 65536.0f * SW_INV_WIDTH(block));
			const int dr = (int)((r1 - r0) * 131072.0f * SW_INV_WIDTH(block));
			const int dg = (int)((g1 - g0) * 131072.0f * SW_INV_WIDTH(block));
			const int db = (int)((b1c - b0c) * 131072.0f * SW_INV_WIDTH(block));
			const int da = (int)((a1c - a0c) * 131072.0f * SW_INV_WIDTH(block));
			uint32_t ikey = (uint32_t)(w * SW_DEPTH_SCALE);
			uint32_t ikey_end = (uint32_t)(max(w_end, 0.0f) * SW_DEPTH_SCALE);
			const int ikey_step = ((int)ikey_end - (int)ikey) / block;
			for (int i = 0; i < block; ++i, ++x)
			{
				++sw_stats.bench_pixels_flex;
				const size_t idx = (size_t)x;
				if (sw_dbg_tag_x == x && sw_dbg_tag_y == y)
					sw_ri.Con_Printf(PRINT_ALL, "tagxy flexspan bf=%u cat=%d key=%u zb=%u iu=%d it=%d\n",
						sw_stats.bench_frames, sw_bench_tri_category, ikey, zb_row[idx], iu >> 16, it >> 16);
				if (!no_depth_test && ikey < zb_row[idx])
					goto advance;
				{
					const int tx = ClampI(iu >> 16, 0, image->width - 1);
					const int ty = ClampI(it >> 16, 0, image->height - 1);
					const uint16_t texel = image->pixels[ty * image->width + tx];
					const int cr = min(512, max(0, ir >> 9)); // fixed [0..512]: 256 == 1.0
					const int cg = min(512, max(0, ig >> 9));
					const int cb = min(512, max(0, ib >> 9));
					const int ca = min(512, max(0, ia >> 9));
					const unsigned mr = ((((texel >> 8) & 0xF8u) * (unsigned)cr + 128u) >> 8);
					const unsigned mg = ((((texel >> 3) & 0xFCu) * (unsigned)cg + 128u) >> 8);
					const unsigned mb = ((((texel << 3) & 0xF8u) * (unsigned)cb + 128u) >> 8);
					// 565 colorkey: texel 0x0000 is transparent; otherwise alpha is the
					// old (255 * ca + 128) >> 8 scale.
					const int salpha = texel != 0 ? (int)min(255u, (255u * (unsigned)ca + 128u) >> 8) : 0;
					if (salpha == 0)
						goto advance;
					if (additive)
					{
						const uint16_t dst = fb_row[idx];
						const uint16_t fpx = SW_RGB565(
							min(255u, (min(255u, mr) * (unsigned)salpha + (((unsigned)dst >> 8) & 0xF8u) * 255u) / 255u),
							min(255u, (min(255u, mg) * (unsigned)salpha + (((unsigned)dst >> 3) & 0xFCu) * 255u) / 255u),
							min(255u, (min(255u, mb) * (unsigned)salpha + (((unsigned)dst << 3) & 0xF8u) * 255u) / 255u));
						fb_row[idx] = fpx;
					}
					else if (salpha == 255)
					{
						const uint16_t fpx = SW_RGB565(min(255u, mr), min(255u, mg), min(255u, mb));
						fb_row[idx] = fpx;
						if (depth_write && !no_depth_test)
						{
							zb_row[idx] = ikey;
							++sw_stats.depth_writes;
						}
					}
					else
					{
						const uint16_t dst = fb_row[idx];
						const unsigned dw = 255u - (unsigned)salpha;
						const uint16_t fpx = SW_RGB565(
							min(255u, (min(255u, mr) * (unsigned)salpha + (((unsigned)dst >> 8) & 0xF8u) * dw) / 255u),
							min(255u, (min(255u, mg) * (unsigned)salpha + (((unsigned)dst >> 3) & 0xFCu) * dw) / 255u),
							min(255u, (min(255u, mb) * (unsigned)salpha + (((unsigned)dst << 3) & 0xF8u) * dw) / 255u));
						fb_row[idx] = fpx;
					}
				}
advance:
				(void)0;
				iu += du; it += dt; ir += dr; ig += dg; ib += db; ia += da; ikey += (uint32_t)ikey_step;
			}
			uz += guz_x * block;
			vz += gvz_x * block;
			rz += gr_x * block;
			gz += gg_x * block;
			bz += gb_x * block;
			az += ga_x * block;
			w = w_end;
			remaining -= block;
		}
	}
	++sw_stats.triangles;
	++sw_stats.flex_triangles;
}

// E55c: opaque fast path for skeleton-flex triangles, BIT-EXACT with the
// general span path wherever bits are observable: s/t/inverse_z and the
// gouraud r/g/b keep the identical per-block perspective float chain (same
// z-divided corner values, same endpoint math, same fixed-point conversion).
// Dropped: the alpha attribute entirely (entity is provably opaque solid —
// salpha evaluates to 255 deterministically), the colorkey blend branches
// (texel==0 test kept, semantics equal to salpha==0), and the per-triangle
// colors[][] rebuild (base_light*intensity premultiplied once per vertex —
// same two-operand product, bit-identical). Caller guarantees: entity
// opaque_depth && !additive, no per-node USE_COLOR, every corner in front of
// the near plane, skin non-NULL.
// E-A/ideas: exact universal flex shade LUT. Built from the exact scalar
// chain mr=(c*cr+128)>>8 clamped, so bit-identical per (texel,cr); the key
// is the lerped gouraud value itself (no light key to churn, no quant to
// drift) - sweep-verified offline over texel x (cr,cg,cb).
byte sw_flex5lut[513][32];
static byte sw_flex6lut[513][64];
uint16_t sw_flex5r_hi[513][32];
uint16_t sw_flex6g_mid[513][64];
uint32_t sw_rgb565_unpack[65536];
static qboolean sw_flexlut_ready;

extern uint32_t *sw_flex_skin_patch_sites[4];

__asm__(
	".data\n"
	".align 4\n"
	".globl _sw_flex_skin_patch_sites\n"
	"_sw_flex_skin_patch_sites:\n"
	".long .Lsw_flex_patch_width, .Lsw_flex_patch_pixels\n"
	".long .Lsw_flex_affine_patch_width, .Lsw_flex_affine_patch_pixels\n"
	".text\n");

static void sw_flex_patch_skin(const sw_image_t *image)
{
	static const uint16_t *patched_pixels;
	static int patched_width;
	if (patched_pixels == image->pixels && patched_width == image->width)
		return;
	*(volatile uint32_t *)sw_flex_skin_patch_sites[0] = (uint32_t)image->width;
	*(volatile uint32_t *)sw_flex_skin_patch_sites[1] = (uint32_t)(uintptr_t)image->pixels;
	*(volatile uint32_t *)sw_flex_skin_patch_sites[2] = (uint32_t)image->width;
	*(volatile uint32_t *)sw_flex_skin_patch_sites[3] = (uint32_t)(uintptr_t)image->pixels;
	patched_pixels = image->pixels;
	patched_width = image->width;
	__asm__ volatile("jmp 1f\n1:" ::: "memory");
}

static void sw_flex_lut_init(void)
{
	sw_flexlut_ready = true;
	for (int cr = 0; cr <= 512; ++cr)
	{
		for (int c = 0; c < 32; ++c)
		{
			unsigned v = (((unsigned)(c << 3)) * (unsigned)cr + 128u) >> 8;
			if (v > 255u) v = 255u;
			const byte q = (byte)((v & 0xF8u) >> 3);
			sw_flex5lut[cr][c] = q;
			sw_flex5r_hi[cr][c] = (uint16_t)((unsigned)q << 11);
		}
		for (int c = 0; c < 64; ++c)
		{
			unsigned v = (((unsigned)(c << 2)) * (unsigned)cr + 128u) >> 8;
			if (v > 255u) v = 255u;
			const byte q = (byte)((v & 0xFCu) >> 2);
			sw_flex6lut[cr][c] = q;
			sw_flex6g_mid[cr][c] = (uint16_t)((unsigned)q << 5);
		}
	}
	for (unsigned d = 0; d < 65536u; ++d)
		sw_rgb565_unpack[d] = (d | (d << 16)) & 0x07E0F81Fu;
}

#define SW_FLEX_MASK_CACHE_BITS 12
#define SW_FLEX_MASK_CACHE_SIZE (1 << SW_FLEX_MASK_CACHE_BITS)
#define SW_FLEX_MASK_MAX 9

typedef struct flex_mask_shape_s {
	unsigned key_plus_one;
	short offset[SW_FLEX_MASK_MAX * SW_FLEX_MASK_MAX];
	byte x[SW_FLEX_MASK_MAX * SW_FLEX_MASK_MAX];
	byte y[SW_FLEX_MASK_MAX * SW_FLEX_MASK_MAX];
	byte source[SW_FLEX_MASK_MAX * SW_FLEX_MASK_MAX];
	byte count;
	byte width, height;
} flex_mask_shape_t;

typedef struct flex_mask_vertex_s {
	int x, y;
	uint32_t depth;
	uint16_t color;
	qboolean paints;
} flex_mask_vertex_t;

static flex_mask_shape_t sw_flex_mask_cache[SW_FLEX_MASK_CACHE_SIZE];
static int sw_flex_mask_stride;
static float sw_flex_vcolor[SW_MAX_FLEX_VERTS][3];

static const flex_mask_shape_t *flex_mask_shape(const flex_mask_vertex_t vertices[3],
	const int origin_x, const int origin_y, const int width, const int height)
{
	if (sw_flex_mask_stride != sw_width)
	{
		memset(sw_flex_mask_cache, 0, sizeof(sw_flex_mask_cache));
		sw_flex_mask_stride = sw_width;
	}
	const int lx0 = vertices[0].x - origin_x, ly0 = vertices[0].y - origin_y;
	const int lx1 = vertices[1].x - origin_x, ly1 = vertices[1].y - origin_y;
	const int lx2 = vertices[2].x - origin_x, ly2 = vertices[2].y - origin_y;
	const unsigned p0 = (unsigned)(ly0 * (SW_FLEX_MASK_MAX + 1) + lx0);
	const unsigned p1 = (unsigned)(ly1 * (SW_FLEX_MASK_MAX + 1) + lx1);
	const unsigned p2 = (unsigned)(ly2 * (SW_FLEX_MASK_MAX + 1) + lx2);
	const unsigned key = (p0 * 100u + p1) * 100u + p2;
	flex_mask_shape_t *shape = &sw_flex_mask_cache[(key * 2654435761u) >> (32 - SW_FLEX_MASK_CACHE_BITS)];
	if (shape->key_plus_one == key + 1u)
		return shape;
	shape->key_plus_one = key + 1u;
	shape->count = 0;
	shape->width = (byte)width;
	shape->height = (byte)height;
	// Incremental integer edge functions: e_i(x,y) = (bx-ax)*(y-ay) - (by-ay)*(x-ax).
	const int dx0 = lx2 - lx1, dy0 = ly2 - ly1;
	const int dx1 = lx0 - lx2, dy1 = ly0 - ly2;
	const int dx2 = lx1 - lx0, dy2 = ly1 - ly0;
	int row_e0 = -dx0 * ly1 + dy0 * lx1;
	int row_e1 = -dx1 * ly2 + dy1 * lx2;
	int row_e2 = -dx2 * ly0 + dy2 * lx0;
	const int stride = sw_width;
	int row_off = 0;
	for (int y = 0; y < height; ++y, row_e0 += dx0, row_e1 += dx1, row_e2 += dx2, row_off += stride)
	{
		int e0 = row_e0, e1 = row_e1, e2 = row_e2;
		for (int x = 0; x < width; ++x, e0 -= dy0, e1 -= dy1, e2 -= dy2)
		{
			if ((e0 | e1 | e2) >= 0)
			{
				const int point = shape->count++;
				shape->x[point] = (byte)x;
				shape->y[point] = (byte)y;
				shape->offset[point] = (short)(row_off + x);
				shape->source[point] = (byte)(e0 >= e1 && e0 >= e2 ? 0 : (e1 >= e2 ? 1 : 2));
			}
		}
	}
	return shape;
}

typedef struct sw_flex_bproj_s {
	float x;            /*  0 */
	float y;            /*  4 */
	float inverse_z;    /*  8 */
	int ix;             /* 12 */
	int iy;             /* 16 */
	uint32_t depth_key; /* 20 */
	short cr, cg;       /* 24 */
	short cb;           /* 28 */
	byte outcode;       /* 30 */
	byte ilvl;          /* 31 */
} sw_flex_bproj_t;

typedef char sw_flex_bproj_size_check[sizeof(sw_flex_bproj_t) == 32 ? 1 : -1];
static sw_flex_bproj_t sw_flex_bproj[SW_MAX_FLEX_VERTS];
static unsigned sw_flex_bproj_seq_arr[SW_MAX_FLEX_VERTS];
static unsigned sw_flex_bproj_seq;

static qboolean flex_mask_opaque_fast(const sw_flex_bproj_t *p0, const sw_flex_bproj_t *p1,
	const sw_flex_bproj_t *p2, const sw_flex_rtri_t *triangle, const int v0, const int v1,
	const int v2, const sw_image_t *image, const qboolean all_inside, const qboolean use_clut)
{
	(void)v0; (void)v1; (void)v2;
	const int x0 = p0->ix, y0 = p0->iy;
	const int x1 = p1->ix, y1 = p1->iy;
	const int x2 = p2->ix, y2 = p2->iy;
	const int minimum_x = min(x0, min(x1, x2));
	const int maximum_x = max(x0, max(x1, x2));
	const int width = maximum_x - minimum_x;
	if (width < 1 || width > SW_FLEX_MASK_MAX)
		return false;
	const int minimum_y = min(y0, min(y1, y2));
	const int maximum_y = max(y0, max(y1, y2));
	const int height = maximum_y - minimum_y;
	if (height < 1 || height > SW_FLEX_MASK_MAX)
		return false;
	if ((x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0) <= 0)
		return false;
	const int iw = image->width;
	const int ih = image->height;
	const float fw = (float)iw;
	const float fh = (float)ih;
	const qboolean rect_inside = all_inside &&
		minimum_x >= 0 && minimum_x + width < sw_width &&
		minimum_y >= 0 && minimum_y + height < sw_height;
	if (!use_clut && width <= 2 && height <= 2 && rect_inside)
	{
		if (!sw_flexlut_ready)
			sw_flex_lut_init();
		const int tx = ClampI(sw_lrint(triangle->st[0][0] * fw - 0.5f), 0, iw - 1);
		const int ty = ClampI(sw_lrint(triangle->st[0][1] * fh - 0.5f), 0, ih - 1);
		const uint16_t texel = image->pixels[ty * iw + tx];
		if (texel != 0)
		{
			const uint16_t col = (uint16_t)(sw_flex5r_hi[p0->cr][(texel >> 11) & 31] |
				sw_flex6g_mid[p0->cg][(texel >> 5) & 63] | sw_flex5lut[p0->cb][texel & 31]);
			const uint32_t dk = p0->depth_key;
			const size_t idx = (size_t)minimum_y * (size_t)sw_width + (size_t)minimum_x;
			unsigned writes = 0;
			if (dk >= sw_depth[idx])
			{
				sw_color[idx] = col;
				sw_depth[idx] = dk;
				++writes;
			}
			if (width == 2 && dk >= sw_depth[idx + 1])
			{
				sw_color[idx + 1] = col;
				sw_depth[idx + 1] = dk;
				++writes;
			}
			if (height == 2 && dk >= sw_depth[idx + (size_t)sw_width])
			{
				sw_color[idx + (size_t)sw_width] = col;
				sw_depth[idx + (size_t)sw_width] = dk;
				++writes;
			}
			sw_stats.bench_pixels_flex += (unsigned)(1 + (width == 2) + (height == 2));
			sw_stats.depth_writes += writes;
		}
		++sw_stats.triangles;
		++sw_stats.flex_triangles;
		++sw_stats.bench_flex_tris_mask;
		return true;
	}
	flex_mask_vertex_t vertices[3];
	vertices[0].x = x0; vertices[0].y = y0; vertices[0].depth = p0->depth_key;
	vertices[1].x = x1; vertices[1].y = y1; vertices[1].depth = p1->depth_key;
	vertices[2].x = x2; vertices[2].y = y2; vertices[2].depth = p2->depth_key;
	if (use_clut && image->src8 != NULL)
	{
		const byte *const src8 = image->src8;
		const uint16_t (*const clut)[256] = sw_shade_clut[sw_clut_cur];
		const byte lvls[3] = { p0->ilvl, p1->ilvl, p2->ilvl };
		if (width <= 2 && height <= 2 && all_inside)
		{
			const int tx = ClampI(sw_lrint(triangle->st[0][0] * fw - 0.5f), 0, iw - 1);
			const int ty = ClampI(sw_lrint(triangle->st[0][1] * fh - 0.5f), 0, ih - 1);
			const byte s8 = src8[ty * iw + tx];
			if (s8 != 255)
			{
				const uint16_t col = clut[lvls[0]][s8];
				const uint32_t dk = vertices[0].depth;
				const size_t idx = (size_t)minimum_y * (size_t)sw_width + (size_t)minimum_x;
				++sw_stats.bench_pixels_flex;
				if (dk >= sw_depth[idx])
				{
					sw_color[idx] = col;
					sw_depth[idx] = dk;
					++sw_stats.depth_writes;
				}
				if (width == 2 && minimum_x + 1 < sw_width && dk >= sw_depth[idx + 1])
				{
					sw_color[idx + 1] = col;
					sw_depth[idx + 1] = dk;
					++sw_stats.depth_writes;
				}
				if (height == 2 && minimum_y + 1 < sw_height && dk >= sw_depth[idx + (size_t)sw_width])
				{
					sw_color[idx + (size_t)sw_width] = col;
					sw_depth[idx + (size_t)sw_width] = dk;
					++sw_stats.depth_writes;
				}
			}
			++sw_stats.triangles;
			++sw_stats.flex_triangles;
			++sw_stats.bench_flex_tris_mask;
			return true;
		}
		for (int corner = 0; corner < 3; ++corner)
		{
			const int tx = ClampI(sw_lrint(triangle->st[corner][0] * fw - 0.5f), 0, iw - 1);
			const int ty = ClampI(sw_lrint(triangle->st[corner][1] * fh - 0.5f), 0, ih - 1);
			const byte s8 = src8[ty * iw + tx];
			vertices[corner].paints = image->no_zero_texel || s8 != 255;
			vertices[corner].color = clut[lvls[corner]][s8];
		}
	}
	else
	{
		if (!sw_flexlut_ready)
			sw_flex_lut_init();
		if (width <= 4 && height <= 4 && rect_inside)
		{
			// Small opaque micro-triangle (<=4x4): single sample + precomputed offsets.
			const int tx = ClampI(sw_lrint(triangle->st[0][0] * fw - 0.5f), 0, iw - 1);
			const int ty = ClampI(sw_lrint(triangle->st[0][1] * fh - 0.5f), 0, ih - 1);
			const uint16_t texel = image->pixels[ty * iw + tx];
			if (texel != 0)
			{
				const uint16_t col = (uint16_t)(sw_flex5r_hi[p0->cr][(texel >> 11) & 31] |
					sw_flex6g_mid[p0->cg][(texel >> 5) & 63] | sw_flex5lut[p0->cb][texel & 31]);
				const uint32_t dk = vertices[0].depth;
				const flex_mask_shape_t *shape = flex_mask_shape(vertices, minimum_x, minimum_y, width, height);
				const int cnt = shape->count;
				const size_t base = (size_t)minimum_y * (size_t)sw_width + (size_t)minimum_x;
				uint16_t *const fb_base = sw_color + base;
				uint32_t *const zb_base = sw_depth + base;
				const short *const offs = shape->offset;
				unsigned writes = 0;
				for (int point = 0; point < cnt; ++point)
				{
					const int off = offs[point];
					if (dk >= zb_base[off])
					{
						fb_base[off] = col;
						zb_base[off] = dk;
						++writes;
					}
				}
				sw_stats.bench_pixels_flex += (unsigned)cnt;
				sw_stats.depth_writes += writes;
			}
			++sw_stats.triangles;
			++sw_stats.flex_triangles;
			++sw_stats.bench_flex_tris_mask;
			return true;
		}
		const sw_flex_bproj_t *ps[3] = { p0, p1, p2 };
		for (int corner = 0; corner < 3; ++corner)
		{
			const sw_flex_bproj_t *bp = ps[corner];
			const int tx = ClampI(sw_lrint(triangle->st[corner][0] * fw - 0.5f), 0, iw - 1);
			const int ty = ClampI(sw_lrint(triangle->st[corner][1] * fh - 0.5f), 0, ih - 1);
			const uint16_t texel = image->pixels[ty * iw + tx];
			vertices[corner].paints = image->no_zero_texel || texel != 0;
			vertices[corner].color = (uint16_t)(sw_flex5r_hi[bp->cr][(texel >> 11) & 31] |
				sw_flex6g_mid[bp->cg][(texel >> 5) & 63] | sw_flex5lut[bp->cb][texel & 31]);
		}
	}
	const flex_mask_shape_t *shape = flex_mask_shape(vertices, minimum_x, minimum_y, width, height);
	const int cnt = shape->count;
	unsigned writes = 0;
	if (rect_inside && vertices[0].paints && vertices[1].paints && vertices[2].paints)
	{
		const size_t base = (size_t)minimum_y * (size_t)sw_width + (size_t)minimum_x;
		uint16_t *const fb_base = sw_color + base;
		uint32_t *const zb_base = sw_depth + base;
		const short *const offs = shape->offset;
		const byte *const srcs = shape->source;
		const uint32_t vdepth[3] = { vertices[0].depth, vertices[1].depth, vertices[2].depth };
		const uint16_t vcolor[3] = { vertices[0].color, vertices[1].color, vertices[2].color };
		for (int point = 0; point < cnt; ++point)
		{
			const int s = srcs[point];
			const int off = offs[point];
			const uint32_t dk = vdepth[s];
			if (dk >= zb_base[off])
			{
				fb_base[off] = vcolor[s];
				zb_base[off] = dk;
				++writes;
			}
		}
		sw_stats.bench_pixels_flex += (unsigned)cnt;
	}
	else
	{
		for (int point = 0; point < cnt; ++point)
		{
			const flex_mask_vertex_t *source = &vertices[shape->source[point]];
			const int screen_x = minimum_x + shape->x[point];
			const int screen_y = minimum_y + shape->y[point];
			if (!source->paints || (unsigned)screen_x >= (unsigned)sw_width ||
				(unsigned)screen_y >= (unsigned)sw_height)
				continue;
			const size_t index = (size_t)screen_y * (size_t)sw_width + (size_t)screen_x;
			++sw_stats.bench_pixels_flex;
			if (source->depth >= sw_depth[index])
			{
				sw_color[index] = source->color;
				sw_depth[index] = source->depth;
				++writes;
			}
		}
	}
	sw_stats.depth_writes += writes;
	++sw_stats.triangles;
	++sw_stats.flex_triangles;
	++sw_stats.bench_flex_tris_mask;
	return true;
}

static qboolean sw_flex_affine_enabled(void)
{
	static int enabled = -1;
	if (enabled < 0)
	{
		const char *spec = getenv("H2DOS_SW_FLEX_AFFINE");
		enabled = spec == NULL || atoi(spec) != 0;
	}
	return enabled != 0;
}

typedef struct sw_flex_span_ctx_s {
	uint16_t *fb;          /*  0 */
	uint32_t *zb;          /*  4 */
	const uint16_t *pix;   /*  8 */
	const uint16_t *r_hi;  /* 12 */
	const uint16_t *g_mid; /* 16 */
	const byte *b_lo;      /* 20 */
	int iw;                /* 24 */
	int count;             /* 28 */
	int iu;                /* 32 */
	int it;                /* 36 */
	int du;                /* 40 */
	int dt;                /* 44 */
	uint32_t ikey;         /* 48 */
	int ikey_step;         /* 52 */
	unsigned writes;       /* 56 */
} sw_flex_span_ctx_t;

typedef char sw_flex_span_ctx_size_check[sizeof(sw_flex_span_ctx_t) == 60 ? 1 : -1];
static sw_flex_span_ctx_t sw_flex_span_ctx;
extern void sw_flex_flat_span_pmmx(void);

__asm__(
	".intel_syntax noprefix\n"
	".p2align 4\n"
	".globl _sw_flex_flat_span_pmmx\n"
	"_sw_flex_flat_span_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"mov edi, DWORD PTR [_sw_flex_span_ctx+0]\n"
	"mov esi, DWORD PTR [_sw_flex_span_ctx+4]\n"
	"mov ecx, DWORD PTR [_sw_flex_span_ctx+32]\n"
	"mov ebp, DWORD PTR [_sw_flex_span_ctx+48]\n"
	"sw_ff_loop:\n"
	"cmp ebp, DWORD PTR [esi]\n"
	"jb sw_ff_skip\n"
	"mov edx, DWORD PTR [_sw_flex_span_ctx+36]\n"
	"sar edx, 16\n"
	"imul edx, DWORD PTR [_sw_flex_span_ctx+24]\n"
	"mov eax, ecx\n"
	"sar eax, 16\n"
	"add edx, eax\n"
	"mov eax, DWORD PTR [_sw_flex_span_ctx+8]\n"
	"movzx edx, WORD PTR [eax+edx*2]\n"
	"test edx, edx\n"
	"jz sw_ff_skip\n"
	"mov eax, edx\n"
	"shr eax, 11\n"
	"mov ebx, DWORD PTR [_sw_flex_span_ctx+12]\n"
	"movzx ebx, WORD PTR [ebx+eax*2]\n"
	"mov eax, edx\n"
	"shr eax, 5\n"
	"and eax, 63\n"
	"add eax, eax\n"
	"add eax, DWORD PTR [_sw_flex_span_ctx+16]\n"
	"or bx, WORD PTR [eax]\n"
	"and edx, 31\n"
	"mov eax, DWORD PTR [_sw_flex_span_ctx+20]\n"
	"or bl, BYTE PTR [eax+edx]\n"
	"mov WORD PTR [edi], bx\n"
	"mov DWORD PTR [esi], ebp\n"
	"inc DWORD PTR [_sw_flex_span_ctx+56]\n"
	"sw_ff_skip:\n"
	"add ecx, DWORD PTR [_sw_flex_span_ctx+40]\n"
	"mov eax, DWORD PTR [_sw_flex_span_ctx+44]\n"
	"add DWORD PTR [_sw_flex_span_ctx+36], eax\n"
	"add ebp, DWORD PTR [_sw_flex_span_ctx+52]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [_sw_flex_span_ctx+28]\n"
	"jnz sw_ff_loop\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".att_syntax prefix\n");

typedef struct sw_flex_phase_ctx_s {
	uint16_t *fb_row;      /*  0 */
	uint32_t *zb_row;      /*  4 */
	const uint16_t *pix;   /*  8 */
	const uint16_t *r_hi;  /* 12 */
	const uint16_t *g_mid; /* 16 */
	const byte *b_lo;      /* 20 */
	int iw;                /* 24 */
	int rows;              /* 28 */
	int left_ix;           /* 32 */
	int left_istep;        /* 36 */
	int right_ix;          /* 40 */
	int right_istep;       /* 44 */
	int base_iu;           /* 48 */
	int base_it;           /* 52 */
	int base_ik;           /* 56 */
	int du_x;              /* 60 */
	int dt_x;              /* 64 */
	int dk_x;              /* 68 */
	int du_y;              /* 72 */
	int dt_y;              /* 76 */
	int dk_y;              /* 80 */
	int x_ref;             /* 84 */
	int stride_fb;         /* 88 */
	int stride_zb;         /* 92 */
	unsigned writes;       /* 96 */
	unsigned pixels;       /* 100 */
	unsigned blocks;       /* 104 */
} sw_flex_phase_ctx_t;

typedef char sw_flex_phase_ctx_size_check[sizeof(sw_flex_phase_ctx_t) == 108 ? 1 : -1];
sw_flex_phase_ctx_t sw_fp_ctx;
extern void sw_flex_phase_565_pmmx(void);

__asm__(
	".intel_syntax noprefix\n"
	".p2align 4\n"
	".globl _sw_flex_phase_565_pmmx\n"
	"_sw_flex_phase_565_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"sub esp, 8\n"
	"sw_fp565_row:\n"
	"mov eax, DWORD PTR [_sw_fp_ctx+32]\n"
	"mov edx, eax\n"
	"add edx, DWORD PTR [_sw_fp_ctx+36]\n"
	"mov DWORD PTR [_sw_fp_ctx+32], edx\n"
	"add eax, 0x7fff\n"
	"sar eax, 16\n"
	"mov ecx, DWORD PTR [_sw_fp_ctx+40]\n"
	"mov edx, ecx\n"
	"add edx, DWORD PTR [_sw_fp_ctx+44]\n"
	"mov DWORD PTR [_sw_fp_ctx+40], edx\n"
	"add ecx, 0x7fff\n"
	"sar ecx, 16\n"
	"dec ecx\n"
	"sub ecx, eax\n"
	"inc ecx\n"
	"jle sw_fp565_next_row\n"
	"mov DWORD PTR [esp+0], ecx\n"
	"add DWORD PTR [_sw_fp_ctx+100], ecx\n"
	"inc DWORD PTR [_sw_fp_ctx+104]\n"
	"mov edi, DWORD PTR [_sw_fp_ctx+0]\n"
	"lea edi, DWORD PTR [edi+eax*2]\n"
	"mov esi, DWORD PTR [_sw_fp_ctx+4]\n"
	"lea esi, DWORD PTR [esi+eax*4]\n"
	"sub eax, DWORD PTR [_sw_fp_ctx+84]\n"
	"mov ecx, eax\n"
	"imul ecx, DWORD PTR [_sw_fp_ctx+60]\n"
	"add ecx, DWORD PTR [_sw_fp_ctx+48]\n"
	"mov ebx, eax\n"
	"imul ebx, DWORD PTR [_sw_fp_ctx+64]\n"
	"add ebx, DWORD PTR [_sw_fp_ctx+52]\n"
	"mov ebp, eax\n"
	"imul ebp, DWORD PTR [_sw_fp_ctx+68]\n"
	"add ebp, DWORD PTR [_sw_fp_ctx+56]\n"
	"sw_fp565_px:\n"
	"cmp ebp, DWORD PTR [esi]\n"
	"jb sw_fp565_skip\n"
	"mov edx, ebx\n"
	"sar edx, 16\n"
	"imul edx, DWORD PTR [_sw_fp_ctx+24]\n"
	"mov eax, ecx\n"
	"sar eax, 16\n"
	"add edx, eax\n"
	"mov eax, DWORD PTR [_sw_fp_ctx+8]\n"
	"movzx edx, WORD PTR [eax+edx*2]\n"
	"test edx, edx\n"
	"jz sw_fp565_skip\n"
	"mov DWORD PTR [esp+4], ebx\n"
	"mov eax, edx\n"
	"shr eax, 11\n"
	"mov ebx, DWORD PTR [_sw_fp_ctx+12]\n"
	"movzx ebx, WORD PTR [ebx+eax*2]\n"
	"mov eax, edx\n"
	"shr eax, 5\n"
	"and eax, 63\n"
	"add eax, eax\n"
	"add eax, DWORD PTR [_sw_fp_ctx+16]\n"
	"or bx, WORD PTR [eax]\n"
	"and edx, 31\n"
	"mov eax, DWORD PTR [_sw_fp_ctx+20]\n"
	"or bl, BYTE PTR [eax+edx]\n"
	"mov WORD PTR [edi], bx\n"
	"mov DWORD PTR [esi], ebp\n"
	"inc DWORD PTR [_sw_fp_ctx+96]\n"
	"mov ebx, DWORD PTR [esp+4]\n"
	"sw_fp565_skip:\n"
	"add ecx, DWORD PTR [_sw_fp_ctx+60]\n"
	"add ebx, DWORD PTR [_sw_fp_ctx+64]\n"
	"add ebp, DWORD PTR [_sw_fp_ctx+68]\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [esp+0]\n"
	"jnz sw_fp565_px\n"
	"sw_fp565_next_row:\n"
	"mov eax, DWORD PTR [_sw_fp_ctx+72]\n"
	"add DWORD PTR [_sw_fp_ctx+48], eax\n"
	"mov eax, DWORD PTR [_sw_fp_ctx+76]\n"
	"add DWORD PTR [_sw_fp_ctx+52], eax\n"
	"mov eax, DWORD PTR [_sw_fp_ctx+80]\n"
	"add DWORD PTR [_sw_fp_ctx+56], eax\n"
	"mov eax, DWORD PTR [_sw_fp_ctx+88]\n"
	"add DWORD PTR [_sw_fp_ctx+0], eax\n"
	"mov eax, DWORD PTR [_sw_fp_ctx+92]\n"
	"add DWORD PTR [_sw_fp_ctx+4], eax\n"
	"dec DWORD PTR [_sw_fp_ctx+28]\n"
	"jnz sw_fp565_row\n"
	"add esp, 8\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".att_syntax prefix\n");

// Dedicated zero-float-per-scanline flat-lit affine triangle rasterizer.
// Called for opaque flex triangles whose intensity variation across vertices
// is < 0.45 (the ~90% common case). Uses whole-phase RGB565 asm.
static __attribute__((noinline)) void span_raster_flex_flat_affine(
	const sw_flex_bproj_t *p0, const sw_flex_bproj_t *p1, const sw_flex_bproj_t *p2,
	const float st[3][2], const float denom, const sw_image_t *image)
{
	if (!sw_flexlut_ready)
		sw_flex_lut_init();
	if (!isfinite(denom) || fabsf(denom) < 0.0001f)
		return;
	const sw_flex_bproj_t *verts[3] = { p0, p1, p2 };
	int top = 0, bottom = 0;
	if (p1->y < verts[top]->y) top = 1;
	if (p2->y < verts[top]->y) top = 2;
	if (p1->y > verts[bottom]->y) bottom = 1;
	if (p2->y > verts[bottom]->y) bottom = 2;
	const int scan_first = ClampI(sw_ceil_int(verts[top]->y - 0.5f), 0, sw_height - 1);
	const int scan_last = ClampI(sw_ceil_int(verts[bottom]->y - 0.5f) - 1, 0, sw_height - 1);
	if (scan_first > scan_last)
		return;

	const float x10 = p1->x - p0->x, y10 = p1->y - p0->y;
	const float x20 = p2->x - p0->x, y20 = p2->y - p0->y;
	const float inv = 1.0f / denom;
	const int iw = image->width;
	const int ih = image->height;
	const float fw = (float)iw, fh = (float)ih;
	const float s0 = st[0][0] * fw, t0 = st[0][1] * fh;
	const float ds10 = st[1][0] * fw - s0, ds20 = st[2][0] * fw - s0;
	const float dt10 = st[1][1] * fh - t0, dt20 = st[2][1] * fh - t0;
	const float dw10 = p1->inverse_z - p0->inverse_z, dw20 = p2->inverse_z - p0->inverse_z;
	const float gs_x = (ds10 * y20 - ds20 * y10) * inv;
	const float gs_y = (ds20 * x10 - ds10 * x20) * inv;
	const float gt_x = (dt10 * y20 - dt20 * y10) * inv;
	const float gt_y = (dt20 * x10 - dt10 * x20) * inv;
	const float gw_x = (dw10 * y20 - dw20 * y10) * inv;
	const float gw_y = (dw20 * x10 - dw10 * x20) * inv;

	const int du_x = sw_lrint(gs_x * 65536.0f);
	const int dt_x = sw_lrint(gt_x * 65536.0f);
	const int dk_x = sw_lrint(gw_x * SW_DEPTH_SCALE);
	const int avg_cr = ((int)p0->cr + (int)p1->cr + (int)p2->cr + 1) / 3;
	const int avg_cg = ((int)p0->cg + (int)p1->cg + (int)p2->cg + 1) / 3;
	const int avg_cb = ((int)p0->cb + (int)p1->cb + (int)p2->cb + 1) / 3;
	const uint16_t *const flat_rhi = sw_flex5r_hi[avg_cr];
	const uint16_t *const flat_gmid = sw_flex6g_mid[avg_cg];
	const byte *const flat_blut = sw_flex5lut[avg_cb];

	qboolean span_ctx_ready = false;
	const int max_u = (iw - 1) << 16;
	const int max_v = (ih - 1) << 16;
	const qboolean has_key = !image->no_zero_texel;

	int left_prev = top, left_cur = top, right_prev = top, right_cur = top;
	int y = scan_first;
	while (left_cur != bottom && verts[left_cur]->y <= (y + 0.5f))
	{
		left_prev = left_cur;
		if (++left_cur == 3) left_cur = 0;
	}
	while (right_cur != bottom && verts[right_cur]->y <= (y + 0.5f))
	{
		right_prev = right_cur;
		if (--right_cur < 0) right_cur = 2;
	}
	const sw_flex_bproj_t *lp0 = verts[left_prev], *lp1 = verts[left_cur];
	const sw_flex_bproj_t *rp0 = verts[right_prev], *rp1 = verts[right_cur];
	float left_slope = lp1->y > lp0->y ? (lp1->x - lp0->x) / (lp1->y - lp0->y) : 0.0f;
	float right_slope = rp1->y > rp0->y ? (rp1->x - rp0->x) / (rp1->y - rp0->y) : 0.0f;
	float left_x = lp0->x + (lp1->y > lp0->y ? ((y + 0.5f) - lp0->y) * left_slope : 0.0f);
	float right_x = rp0->x + (rp1->y > rp0->y ? ((y + 0.5f) - rp0->y) * right_slope : 0.0f);
	int left_ix = 0, left_istep = 0, right_ix = 0, right_istep = 0;
	qboolean edges_fixed = fabsf(left_x) < 16000.0f && fabsf(left_slope) < 8192.0f &&
		fabsf(right_x) < 16000.0f && fabsf(right_slope) < 8192.0f;
	if (edges_fixed)
	{
		left_ix = sw_lrint(left_x * 65536.0f);
		left_istep = sw_lrint(left_slope * 65536.0f);
		right_ix = sw_lrint(right_x * 65536.0f);
		right_istep = sw_lrint(right_slope * 65536.0f);
	}

	const int x_ref = ClampI(verts[top]->ix, 0, sw_width - 1);
	const float dx0 = (float)x_ref + 0.5f - p0->x;
	const float dy0 = (float)y + 0.5f - p0->y;
	const float w0_ref = p0->inverse_z + gw_x * dx0 + gw_y * dy0;
	const qboolean int_attr_ok =
		w0_ref > 0.0f && w0_ref < 0.99f &&
		p0->inverse_z < 0.99f && p1->inverse_z < 0.99f && p2->inverse_z < 0.99f &&
		fabsf(gs_x) < 4096.0f && fabsf(gs_y) < 4096.0f &&
		fabsf(gt_x) < 4096.0f && fabsf(gt_y) < 4096.0f &&
		fabsf(gw_x) < 0.1f && fabsf(gw_y) < 0.1f;

	int base_iu = 0, base_it = 0, base_ik = 0, du_y = 0, dt_y = 0, dk_y = 0;
	float row_s = 0.0f, row_t = 0.0f, row_w = 0.0f;
	if (int_attr_ok)
	{
		base_iu = sw_lrint((s0 + gs_x * dx0 + gs_y * dy0) * 65536.0f);
		base_it = sw_lrint((t0 + gt_x * dx0 + gt_y * dy0) * 65536.0f);
		base_ik = sw_lrint(w0_ref * SW_DEPTH_SCALE);
		du_y = sw_lrint(gs_y * 65536.0f);
		dt_y = sw_lrint(gt_y * 65536.0f);
		dk_y = sw_lrint(gw_y * SW_DEPTH_SCALE);
	}
	else
	{
		const float x_org = 0.5f - p0->x;
		row_s = s0 + gs_x * x_org + gs_y * dy0;
		row_t = t0 + gt_x * x_org + gt_y * dy0;
		row_w = p0->inverse_z + gw_x * x_org + gw_y * dy0;
	}

	uint16_t *fb_row = sw_color + (size_t)y * (size_t)sw_width;
	uint32_t *zb_row = sw_depth + (size_t)y * (size_t)sw_width;
	qboolean fp_tri_ready = false;

	while (y <= scan_last)
	{
		int phase_last = scan_last;
		if (left_cur != bottom)
			phase_last = min(phase_last, sw_ceil_int(verts[left_cur]->y - 0.5f) - 1);
		if (right_cur != bottom)
			phase_last = min(phase_last, sw_ceil_int(verts[right_cur]->y - 0.5f) - 1);
		if (phase_last < y)
			phase_last = y;
		if (edges_fixed && int_attr_ok)
		{
			const int rows = phase_last - y + 1;
			qboolean phase_done = false;
			{
				const int rm1 = rows - 1;
				const int l_end = left_ix + rm1 * left_istep;
				const int r_end = right_ix + rm1 * right_istep;
				int l0 = 0, l1 = 0, lstep = 0, r0 = 0, r1 = 0, rstep = 0;
				qboolean ordered = false;
				if (left_ix <= right_ix && l_end <= r_end)
				{
					l0 = left_ix; l1 = l_end; lstep = left_istep;
					r0 = right_ix; r1 = r_end; rstep = right_istep;
					ordered = true;
				}
				else if (right_ix <= left_ix && r_end <= l_end)
				{
					l0 = right_ix; l1 = r_end; lstep = right_istep;
					r0 = left_ix; r1 = l_end; rstep = left_istep;
					ordered = true;
				}
				if (ordered)
				{
					const int xa0 = (l0 + 0x7FFF) >> 16;
					const int xb0 = ((r0 + 0x7FFF) >> 16) - 1;
					const int xa1 = (l1 + 0x7FFF) >> 16;
					const int xb1 = ((r1 + 0x7FFF) >> 16) - 1;
					const int xa_min = xa0 < xa1 ? xa0 : xa1;
					const int xb_max = xb0 > xb1 ? xb0 : xb1;
					if (xa_min > xb_max)
					{
						y = phase_last + 1;
						left_ix += rows * left_istep;
						right_ix += rows * right_istep;
						base_iu += rows * du_y;
						base_it += rows * dt_y;
						base_ik += rows * dk_y;
						fb_row += (size_t)rows * (size_t)sw_width;
						zb_row += (size_t)rows * (size_t)sw_width;
						sw_stats.bench_flex_spans += (unsigned)rows;
						phase_done = true;
					}
					else if (xa_min >= 0 && xb_max < sw_width)
					{
						const int dx_min = xa_min - x_ref;
						const int dx_max = xb_max - x_ref;
						const int u_tl = base_iu + dx_min * du_x;
						const int u_tr = base_iu + dx_max * du_x;
						const int u_bl = u_tl + rm1 * du_y;
						const int u_br = u_tr + rm1 * du_y;
						const int t_tl = base_it + dx_min * dt_x;
						const int t_tr = base_it + dx_max * dt_x;
						const int t_bl = t_tl + rm1 * dt_y;
						const int t_br = t_tr + rm1 * dt_y;
						if ((unsigned)u_tl <= (unsigned)max_u && (unsigned)u_tr <= (unsigned)max_u &&
							(unsigned)u_bl <= (unsigned)max_u && (unsigned)u_br <= (unsigned)max_u &&
							(unsigned)t_tl <= (unsigned)max_v && (unsigned)t_tr <= (unsigned)max_v &&
							(unsigned)t_bl <= (unsigned)max_v && (unsigned)t_br <= (unsigned)max_v)
						{
							if (!fp_tri_ready)
							{
								sw_fp_ctx.pix = image->pixels;
								sw_fp_ctx.r_hi = flat_rhi;
								sw_fp_ctx.g_mid = flat_gmid;
								sw_fp_ctx.b_lo = flat_blut;
								sw_fp_ctx.iw = iw;
								sw_fp_ctx.du_x = du_x;
								sw_fp_ctx.dt_x = dt_x;
								sw_fp_ctx.dk_x = dk_x;
								sw_fp_ctx.du_y = du_y;
								sw_fp_ctx.dt_y = dt_y;
								sw_fp_ctx.dk_y = dk_y;
								sw_fp_ctx.x_ref = x_ref;
								sw_fp_ctx.stride_fb = sw_width * 2;
								sw_fp_ctx.stride_zb = sw_width * 4;
								fp_tri_ready = true;
							}
							sw_fp_ctx.fb_row = fb_row;
							sw_fp_ctx.zb_row = zb_row;
							sw_fp_ctx.rows = rows;
							sw_fp_ctx.left_ix = l0;
							sw_fp_ctx.left_istep = lstep;
							sw_fp_ctx.right_ix = r0;
							sw_fp_ctx.right_istep = rstep;
							sw_fp_ctx.base_iu = base_iu;
							sw_fp_ctx.base_it = base_it;
							sw_fp_ctx.base_ik = base_ik;
							sw_fp_ctx.writes = 0;
							sw_fp_ctx.pixels = 0;
							sw_fp_ctx.blocks = 0;
							sw_flex_phase_565_pmmx();
							y = phase_last + 1;
							left_ix += rows * left_istep;
							right_ix += rows * right_istep;
							base_iu += rows * du_y;
							base_it += rows * dt_y;
							base_ik += rows * dk_y;
							fb_row += (size_t)rows * (size_t)sw_width;
							zb_row += (size_t)rows * (size_t)sw_width;
							sw_stats.bench_flex_spans += (unsigned)rows;
							sw_stats.bench_flex_blocks += sw_fp_ctx.blocks;
							sw_stats.bench_pixels_flex += sw_fp_ctx.pixels;
							sw_stats.depth_writes += sw_fp_ctx.writes;
							phase_done = true;
						}
					}
				}
			}
			if (!phase_done)
			{
				for (; y <= phase_last; ++y, base_iu += du_y, base_it += dt_y, base_ik += dk_y,
					fb_row += sw_width, zb_row += sw_width)
				{
					++sw_stats.bench_flex_spans;
					const int min_ix = left_ix < right_ix ? left_ix : right_ix;
					const int max_ix = left_ix > right_ix ? left_ix : right_ix;
					const int xa = ClampI((min_ix + 0x7FFF) >> 16, 0, sw_width - 1);
					const int xb = ClampI(((max_ix + 0x7FFF) >> 16) - 1, 0, sw_width - 1);
					left_ix += left_istep;
					right_ix += right_istep;
					if (xa > xb)
						continue;
					++sw_stats.bench_flex_blocks;
					const int dx = xa - x_ref;
					int iu = base_iu + dx * du_x;
					int it = base_it + dx * dt_x;
					uint32_t ikey = (uint32_t)(base_ik + dx * dk_x);
					const int count = xb - xa + 1;
					const int iu_last = iu + (count - 1) * du_x;
					const int it_last = it + (count - 1) * dt_x;
					sw_stats.bench_pixels_flex += (unsigned)count;
					if ((unsigned)iu <= (unsigned)max_u && (unsigned)iu_last <= (unsigned)max_u &&
						(unsigned)it <= (unsigned)max_v && (unsigned)it_last <= (unsigned)max_v)
					{
						if (!span_ctx_ready)
						{
							sw_flex_span_ctx.pix = image->pixels;
							sw_flex_span_ctx.r_hi = flat_rhi;
							sw_flex_span_ctx.g_mid = flat_gmid;
							sw_flex_span_ctx.b_lo = flat_blut;
							sw_flex_span_ctx.iw = iw;
							sw_flex_span_ctx.du = du_x;
							sw_flex_span_ctx.dt = dt_x;
							sw_flex_span_ctx.ikey_step = dk_x;
							span_ctx_ready = true;
						}
						sw_flex_span_ctx.fb = fb_row + xa;
						sw_flex_span_ctx.zb = zb_row + xa;
						sw_flex_span_ctx.count = count;
						sw_flex_span_ctx.iu = iu;
						sw_flex_span_ctx.it = it;
						sw_flex_span_ctx.ikey = ikey;
						sw_flex_span_ctx.writes = 0;
						sw_flex_flat_span_pmmx();
						sw_stats.depth_writes += sw_flex_span_ctx.writes;
					}
					else
					{
						const uint16_t *const pix = image->pixels;
						unsigned writes = 0;
						for (int x = xa; x <= xb; ++x)
						{
							if (ikey >= zb_row[x])
							{
								const int tx = ClampI(iu >> 16, 0, iw - 1);
								const int ty = ClampI(it >> 16, 0, ih - 1);
								const uint16_t texel = pix[ty * iw + tx];
								if (!has_key || texel != 0)
								{
									fb_row[x] = (uint16_t)(flat_rhi[(texel >> 11) & 31] |
										flat_gmid[(texel >> 5) & 63] | flat_blut[texel & 31]);
									zb_row[x] = ikey;
									++writes;
								}
							}
							iu += du_x; it += dt_x; ikey += (uint32_t)dk_x;
						}
						sw_stats.depth_writes += writes;
					}
				}
			}
		}
		else
		{
			for (; y <= phase_last; ++y,
				base_iu += du_y, base_it += dt_y, base_ik += dk_y,
				row_s += gs_y, row_t += gt_y, row_w += gw_y,
				fb_row += sw_width, zb_row += sw_width)
			{
				++sw_stats.bench_flex_spans;
				int xa, xb;
				if (edges_fixed)
				{
					const int min_ix = left_ix < right_ix ? left_ix : right_ix;
					const int max_ix = left_ix > right_ix ? left_ix : right_ix;
					xa = ClampI((min_ix + 0x7FFF) >> 16, 0, sw_width - 1);
					xb = ClampI(((max_ix + 0x7FFF) >> 16) - 1, 0, sw_width - 1);
					left_ix += left_istep;
					right_ix += right_istep;
				}
				else
				{
					xa = ClampI(sw_ceil_int(min(left_x, right_x) - 0.5f), 0, sw_width - 1);
					xb = ClampI(sw_ceil_int(max(left_x, right_x) - 0.5f) - 1, 0, sw_width - 1);
					left_x += left_slope;
					right_x += right_slope;
				}
				if (xa > xb)
					continue;
				++sw_stats.bench_flex_blocks;
				int iu, it;
				uint32_t ikey;
				if (int_attr_ok)
				{
					const int dx = xa - x_ref;
					iu = base_iu + dx * du_x;
					it = base_it + dx * dt_x;
					ikey = (uint32_t)(base_ik + dx * dk_x);
				}
				else
				{
					const float fxa = (float)xa;
					iu = sw_lrint((row_s + gs_x * fxa) * 65536.0f);
					it = sw_lrint((row_t + gt_x * fxa) * 65536.0f);
					ikey = sw_depth_key(row_w + gw_x * fxa);
				}
				const int count = xb - xa + 1;
				const int iu_last = iu + (count - 1) * du_x;
				const int it_last = it + (count - 1) * dt_x;
				sw_stats.bench_pixels_flex += (unsigned)count;
				if ((unsigned)iu <= (unsigned)max_u && (unsigned)iu_last <= (unsigned)max_u &&
					(unsigned)it <= (unsigned)max_v && (unsigned)it_last <= (unsigned)max_v)
				{
					if (!span_ctx_ready)
					{
						sw_flex_span_ctx.pix = image->pixels;
						sw_flex_span_ctx.r_hi = flat_rhi;
						sw_flex_span_ctx.g_mid = flat_gmid;
						sw_flex_span_ctx.b_lo = flat_blut;
						sw_flex_span_ctx.iw = iw;
						sw_flex_span_ctx.du = du_x;
						sw_flex_span_ctx.dt = dt_x;
						sw_flex_span_ctx.ikey_step = dk_x;
						span_ctx_ready = true;
					}
					sw_flex_span_ctx.fb = fb_row + xa;
					sw_flex_span_ctx.zb = zb_row + xa;
					sw_flex_span_ctx.count = count;
					sw_flex_span_ctx.iu = iu;
					sw_flex_span_ctx.it = it;
					sw_flex_span_ctx.ikey = ikey;
					sw_flex_span_ctx.writes = 0;
					sw_flex_flat_span_pmmx();
					sw_stats.depth_writes += sw_flex_span_ctx.writes;
				}
				else
				{
					const uint16_t *const pix = image->pixels;
					unsigned writes = 0;
					for (int x = xa; x <= xb; ++x)
					{
						if (ikey >= zb_row[x])
						{
							const int tx = ClampI(iu >> 16, 0, iw - 1);
							const int ty = ClampI(it >> 16, 0, ih - 1);
							const uint16_t texel = pix[ty * iw + tx];
							if (!has_key || texel != 0)
							{
								fb_row[x] = (uint16_t)(flat_rhi[(texel >> 11) & 31] |
									flat_gmid[(texel >> 5) & 63] | flat_blut[texel & 31]);
								zb_row[x] = ikey;
								++writes;
							}
						}
						iu += du_x; it += dt_x; ikey += (uint32_t)dk_x;
					}
					sw_stats.depth_writes += writes;
				}
			}
		}
		if (y > scan_last)
			break;
		qboolean left_changed = false, right_changed = false;
		if (left_cur != bottom && verts[left_cur]->y <= (y + 0.5f))
		{
			do {
				left_prev = left_cur;
				if (++left_cur == 3) left_cur = 0;
			} while (left_cur != bottom && verts[left_cur]->y <= (y + 0.5f));
			lp0 = verts[left_prev];
			lp1 = verts[left_cur];
			left_slope = lp1->y > lp0->y ? (lp1->x - lp0->x) / (lp1->y - lp0->y) : 0.0f;
			left_x = lp0->x + (lp1->y > lp0->y ? ((y + 0.5f) - lp0->y) * left_slope : 0.0f);
			left_changed = true;
		}
		if (right_cur != bottom && verts[right_cur]->y <= (y + 0.5f))
		{
			do {
				right_prev = right_cur;
				if (--right_cur < 0) right_cur = 2;
			} while (right_cur != bottom && verts[right_cur]->y <= (y + 0.5f));
			rp0 = verts[right_prev];
			rp1 = verts[right_cur];
			right_slope = rp1->y > rp0->y ? (rp1->x - rp0->x) / (rp1->y - rp0->y) : 0.0f;
			right_x = rp0->x + (rp1->y > rp0->y ? ((y + 0.5f) - rp0->y) * right_slope : 0.0f);
			right_changed = true;
		}
		if (left_changed || right_changed)
		{
			const qboolean was_fixed = edges_fixed;
			if (was_fixed)
			{
				if (!left_changed)
					left_x = (float)left_ix * (1.0f / 65536.0f);
				if (!right_changed)
					right_x = (float)right_ix * (1.0f / 65536.0f);
			}
			edges_fixed = fabsf(left_x) < 16000.0f && fabsf(left_slope) < 8192.0f &&
				fabsf(right_x) < 16000.0f && fabsf(right_slope) < 8192.0f;
			if (edges_fixed)
			{
				if (left_changed || !was_fixed)
				{
					left_ix = sw_lrint(left_x * 65536.0f);
					left_istep = sw_lrint(left_slope * 65536.0f);
				}
				if (right_changed || !was_fixed)
				{
					right_ix = sw_lrint(right_x * 65536.0f);
					right_istep = sw_lrint(right_slope * 65536.0f);
				}
			}
		}
	}
	++sw_stats.triangles;
	++sw_stats.flex_triangles;
	++sw_stats.bench_flex_tris_affine;
}

typedef struct sw_flex_gour_ctx_s {
	uint16_t *fb_row;      /*   0 */
	uint32_t *zb_row;      /*   4 */
	const uint16_t *pix;   /*   8 */
	int iw;                /*  12 */
	int rows;              /*  16 */
	int left_ix;           /*  20 */
	int left_istep;        /*  24 */
	int right_ix;          /*  28 */
	int right_istep;       /*  32 */
	int base_iu;           /*  36 */
	int base_it;           /*  40 */
	int base_ik;           /*  44 */
	int base_ir;           /*  48 */
	int base_ig;           /*  52 */
	int base_ib;           /*  56 */
	int du_x;              /*  60 */
	int dt_x;              /*  64 */
	int dk_x;              /*  68 */
	int dr_x;              /*  72 */
	int dg_x;              /*  76 */
	int db_x;              /*  80 */
	int du_y;              /*  84 */
	int dt_y;              /*  88 */
	int dk_y;              /*  92 */
	int dr_y;              /*  96 */
	int dg_y;              /* 100 */
	int db_y;              /* 104 */
	int x_ref;             /* 108 */
	int stride_fb;         /* 112 */
	int stride_zb;         /* 116 */
	unsigned writes;       /* 120 */
	unsigned pixels;       /* 124 */
	unsigned blocks;       /* 128 */
} sw_flex_gour_ctx_t;

typedef char sw_flex_gour_ctx_size_check[sizeof(sw_flex_gour_ctx_t) == 132 ? 1 : -1];
sw_flex_gour_ctx_t sw_fg_ctx;
extern void sw_flex_gour_phase_pmmx(void);

__asm__(
	".intel_syntax noprefix\n"
	".p2align 4\n"
	".globl _sw_flex_gour_phase_pmmx\n"
	"_sw_flex_gour_phase_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"sub esp, 24\n"
	"sw_fg_row:\n"
	"mov eax, DWORD PTR [_sw_fg_ctx+20]\n"
	"mov edx, eax\n"
	"add edx, DWORD PTR [_sw_fg_ctx+24]\n"
	"mov DWORD PTR [_sw_fg_ctx+20], edx\n"
	"add eax, 0x7fff\n"
	"sar eax, 16\n"
	"mov ecx, DWORD PTR [_sw_fg_ctx+28]\n"
	"mov edx, ecx\n"
	"add edx, DWORD PTR [_sw_fg_ctx+32]\n"
	"mov DWORD PTR [_sw_fg_ctx+28], edx\n"
	"add ecx, 0x7fff\n"
	"sar ecx, 16\n"
	"dec ecx\n"
	"sub ecx, eax\n"
	"inc ecx\n"
	"jle sw_fg_next_row\n"
	"mov DWORD PTR [esp+0], ecx\n"
	"add DWORD PTR [_sw_fg_ctx+124], ecx\n"
	"inc DWORD PTR [_sw_fg_ctx+128]\n"
	"mov edi, DWORD PTR [_sw_fg_ctx+0]\n"
	"lea edi, DWORD PTR [edi+eax*2]\n"
	"mov esi, DWORD PTR [_sw_fg_ctx+4]\n"
	"lea esi, DWORD PTR [esi+eax*4]\n"
	"sub eax, DWORD PTR [_sw_fg_ctx+108]\n"
	"mov ecx, eax\n"
	"imul ecx, DWORD PTR [_sw_fg_ctx+60]\n"
	"add ecx, DWORD PTR [_sw_fg_ctx+36]\n"
	"mov ebx, eax\n"
	"imul ebx, DWORD PTR [_sw_fg_ctx+64]\n"
	"add ebx, DWORD PTR [_sw_fg_ctx+40]\n"
	"mov ebp, eax\n"
	"imul ebp, DWORD PTR [_sw_fg_ctx+68]\n"
	"add ebp, DWORD PTR [_sw_fg_ctx+44]\n"
	"mov edx, eax\n"
	"imul edx, DWORD PTR [_sw_fg_ctx+72]\n"
	"add edx, DWORD PTR [_sw_fg_ctx+48]\n"
	"mov DWORD PTR [esp+8], edx\n"
	"mov edx, eax\n"
	"imul edx, DWORD PTR [_sw_fg_ctx+76]\n"
	"add edx, DWORD PTR [_sw_fg_ctx+52]\n"
	"mov DWORD PTR [esp+12], edx\n"
	"imul eax, DWORD PTR [_sw_fg_ctx+80]\n"
	"add eax, DWORD PTR [_sw_fg_ctx+56]\n"
	"mov DWORD PTR [esp+16], eax\n"
	"sw_fg_px:\n"
	"cmp ebp, DWORD PTR [esi]\n"
	"jb sw_fg_skip\n"
	"mov edx, ebx\n"
	"sar edx, 16\n"
	"imul edx, DWORD PTR [_sw_fg_ctx+12]\n"
	"mov eax, ecx\n"
	"sar eax, 16\n"
	"add edx, eax\n"
	"mov eax, DWORD PTR [_sw_fg_ctx+8]\n"
	"movzx edx, WORD PTR [eax+edx*2]\n"
	"test edx, edx\n"
	"jz sw_fg_skip\n"
	"mov DWORD PTR [esp+4], ebx\n"
	"mov DWORD PTR [esp+20], ecx\n"
	"mov eax, edx\n"
	"shr eax, 11\n"
	"add eax, eax\n"
	"mov ecx, DWORD PTR [esp+8]\n"
	"shr ecx, 3\n"
	"and ecx, 0x3ffc0\n"
	"movzx ebx, WORD PTR [_sw_flex5r_hi+ecx+eax]\n"
	"mov eax, edx\n"
	"shr eax, 5\n"
	"and eax, 63\n"
	"add eax, eax\n"
	"mov ecx, DWORD PTR [esp+12]\n"
	"shr ecx, 2\n"
	"and ecx, 0x7ff80\n"
	"or bx, WORD PTR [_sw_flex6g_mid+ecx+eax]\n"
	"and edx, 31\n"
	"mov ecx, DWORD PTR [esp+16]\n"
	"shr ecx, 4\n"
	"and ecx, 0x1ffe0\n"
	"or bl, BYTE PTR [_sw_flex5lut+ecx+edx]\n"
	"mov WORD PTR [edi], bx\n"
	"mov DWORD PTR [esi], ebp\n"
	"inc DWORD PTR [_sw_fg_ctx+120]\n"
	"mov ebx, DWORD PTR [esp+4]\n"
	"mov ecx, DWORD PTR [esp+20]\n"
	"sw_fg_skip:\n"
	"add ecx, DWORD PTR [_sw_fg_ctx+60]\n"
	"add ebx, DWORD PTR [_sw_fg_ctx+64]\n"
	"add ebp, DWORD PTR [_sw_fg_ctx+68]\n"
	"mov eax, DWORD PTR [_sw_fg_ctx+72]\n"
	"add DWORD PTR [esp+8], eax\n"
	"mov eax, DWORD PTR [_sw_fg_ctx+76]\n"
	"add DWORD PTR [esp+12], eax\n"
	"mov eax, DWORD PTR [_sw_fg_ctx+80]\n"
	"add DWORD PTR [esp+16], eax\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [esp+0]\n"
	"jnz sw_fg_px\n"
	"sw_fg_next_row:\n"
	"mov eax, DWORD PTR [_sw_fg_ctx+84]\n"
	"add DWORD PTR [_sw_fg_ctx+36], eax\n"
	"mov eax, DWORD PTR [_sw_fg_ctx+88]\n"
	"add DWORD PTR [_sw_fg_ctx+40], eax\n"
	"mov eax, DWORD PTR [_sw_fg_ctx+92]\n"
	"add DWORD PTR [_sw_fg_ctx+44], eax\n"
	"mov eax, DWORD PTR [_sw_fg_ctx+96]\n"
	"add DWORD PTR [_sw_fg_ctx+48], eax\n"
	"mov eax, DWORD PTR [_sw_fg_ctx+100]\n"
	"add DWORD PTR [_sw_fg_ctx+52], eax\n"
	"mov eax, DWORD PTR [_sw_fg_ctx+104]\n"
	"add DWORD PTR [_sw_fg_ctx+56], eax\n"
	"mov eax, DWORD PTR [_sw_fg_ctx+112]\n"
	"add DWORD PTR [_sw_fg_ctx+0], eax\n"
	"mov eax, DWORD PTR [_sw_fg_ctx+116]\n"
	"add DWORD PTR [_sw_fg_ctx+4], eax\n"
	"dec DWORD PTR [_sw_fg_ctx+16]\n"
	"jnz sw_fg_row\n"
	"add esp, 24\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".att_syntax prefix\n");

static __attribute__((noinline)) void span_raster_flex_opaque_affine(
	const sw_flex_bproj_t *p0, const sw_flex_bproj_t *p1, const sw_flex_bproj_t *p2,
	const float st[3][2], const float i0, const float i1, const float i2,
	const float denom, const sw_image_t *image)
{
	if (!sw_flexlut_ready)
		sw_flex_lut_init();
	if (!isfinite(denom) || fabsf(denom) < 0.0001f)
		return;
	const sw_flex_bproj_t *verts[3] = { p0, p1, p2 };
	int top = 0, bottom = 0;
	if (p1->y < verts[top]->y) top = 1;
	if (p2->y < verts[top]->y) top = 2;
	if (p1->y > verts[bottom]->y) bottom = 1;
	if (p2->y > verts[bottom]->y) bottom = 2;
	const int scan_first = ClampI(sw_ceil_int(verts[top]->y - 0.5f), 0, sw_height - 1);
	const int scan_last = ClampI(sw_ceil_int(verts[bottom]->y - 0.5f) - 1, 0, sw_height - 1);
	if (scan_first > scan_last)
		return;

	const float x10 = p1->x - p0->x, y10 = p1->y - p0->y;
	const float x20 = p2->x - p0->x, y20 = p2->y - p0->y;
	const float inv = 1.0f / denom;
	const int iw = image->width;
	const int ih = image->height;
	const float fw = (float)iw, fh = (float)ih;
	const float s0 = st[0][0] * fw, t0 = st[0][1] * fh;
	const float ds10 = st[1][0] * fw - s0, ds20 = st[2][0] * fw - s0;
	const float dt10 = st[1][1] * fh - t0, dt20 = st[2][1] * fh - t0;
	const float dw10 = p1->inverse_z - p0->inverse_z, dw20 = p2->inverse_z - p0->inverse_z;
	const float di10 = i1 - i0, di20 = i2 - i0;
	const float gs_x = (ds10 * y20 - ds20 * y10) * inv;
	const float gs_y = (ds20 * x10 - ds10 * x20) * inv;
	const float gt_x = (dt10 * y20 - dt20 * y10) * inv;
	const float gt_y = (dt20 * x10 - dt10 * x20) * inv;
	const float gw_x = (dw10 * y20 - dw20 * y10) * inv;
	const float gw_y = (dw20 * x10 - dw10 * x20) * inv;
	const float gi_x = (di10 * y20 - di20 * y10) * inv;
	const float gi_y = (di20 * x10 - di10 * x20) * inv;

	const int du = sw_lrint(gs_x * 65536.0f);
	const int dt = sw_lrint(gt_x * 65536.0f);
	const qboolean use_clut = sw_clut_frame && image->src8 != NULL;
	const float clut_scale = (float)sw_clut_levels * 32768.0f;
	const int di = use_clut ? sw_lrint(gi_x * clut_scale) : 0;
	const float br_s = sw_flex_affine_base[0] * 131072.0f;
	const float bg_s = sw_flex_affine_base[1] * 131072.0f;
	const float bb_s = sw_flex_affine_base[2] * 131072.0f;
	const int dr = use_clut ? 0 : sw_lrint(gi_x * br_s);
	const int dg = use_clut ? 0 : sw_lrint(gi_x * bg_s);
	const int db = use_clut ? 0 : sw_lrint(gi_x * bb_s);
	const int ikey_step = sw_lrint(gw_x * SW_DEPTH_SCALE);
	const qboolean has_key = !image->no_zero_texel;
	const int max_u = (iw - 1) << 16;
	const int max_v = (ih - 1) << 16;
	const byte *const src8 = image->src8;
	const uint16_t (*const clut_tbl)[256] = sw_shade_clut[sw_clut_cur];
	const int max_lvl = sw_clut_levels - 1;
	const qboolean flat_lit = false;
	const uint16_t *const flat_rhi = NULL;
	const uint16_t *const flat_gmid = NULL;
	const byte *const flat_blut = NULL;

	int left_prev = top, left_cur = top, right_prev = top, right_cur = top;
	int y = scan_first;
	while (left_cur != bottom && verts[left_cur]->y <= (y + 0.5f))
	{
		left_prev = left_cur;
		if (++left_cur == 3) left_cur = 0;
	}
	while (right_cur != bottom && verts[right_cur]->y <= (y + 0.5f))
	{
		right_prev = right_cur;
		if (--right_cur < 0) right_cur = 2;
	}
	const sw_flex_bproj_t *lp0 = verts[left_prev], *lp1 = verts[left_cur];
	const sw_flex_bproj_t *rp0 = verts[right_prev], *rp1 = verts[right_cur];
	float left_slope = lp1->y > lp0->y ? (lp1->x - lp0->x) / (lp1->y - lp0->y) : 0.0f;
	float right_slope = rp1->y > rp0->y ? (rp1->x - rp0->x) / (rp1->y - rp0->y) : 0.0f;
	float left_x = lp0->x + (lp1->y > lp0->y ? ((y + 0.5f) - lp0->y) * left_slope : 0.0f);
	float right_x = rp0->x + (rp1->y > rp0->y ? ((y + 0.5f) - rp0->y) * right_slope : 0.0f);
	int left_ix = 0, left_istep = 0, right_ix = 0, right_istep = 0;
	qboolean edges_fixed = fabsf(left_x) < 16000.0f && fabsf(left_slope) < 8192.0f &&
		fabsf(right_x) < 16000.0f && fabsf(right_slope) < 8192.0f;
	if (edges_fixed)
	{
		left_ix = sw_lrint(left_x * 65536.0f);
		left_istep = sw_lrint(left_slope * 65536.0f);
		right_ix = sw_lrint(right_x * 65536.0f);
		right_istep = sw_lrint(right_slope * 65536.0f);
	}

	const int x_ref = ClampI(verts[top]->ix, 0, sw_width - 1);
	const float dx0 = (float)x_ref + 0.5f - p0->x;
	const float dy0 = (float)y + 0.5f - p0->y;
	const float w0_ref = p0->inverse_z + gw_x * dx0 + gw_y * dy0;
	const qboolean int_attr_ok = !use_clut &&
		w0_ref > 0.0f && w0_ref < 0.99f &&
		p0->inverse_z < 0.99f && p1->inverse_z < 0.99f && p2->inverse_z < 0.99f &&
		fabsf(gs_x) < 4096.0f && fabsf(gs_y) < 4096.0f &&
		fabsf(gt_x) < 4096.0f && fabsf(gt_y) < 4096.0f &&
		fabsf(gw_x) < 0.1f && fabsf(gw_y) < 0.1f &&
		fabsf(gi_x) < 4.0f && fabsf(gi_y) < 4.0f;

	int base_iu = 0, base_it = 0, base_ik = 0, base_ir = 0, base_ig = 0, base_ib = 0;
	int du_y = 0, dt_y = 0, dk_y = 0, dr_y = 0, dg_y = 0, db_y = 0;
	if (int_attr_ok)
	{
		const float i0_ref = i0 + gi_x * dx0 + gi_y * dy0;
		base_iu = sw_lrint((s0 + gs_x * dx0 + gs_y * dy0) * 65536.0f);
		base_it = sw_lrint((t0 + gt_x * dx0 + gt_y * dy0) * 65536.0f);
		base_ik = sw_lrint(w0_ref * SW_DEPTH_SCALE);
		base_ir = sw_lrint(i0_ref * br_s);
		base_ig = sw_lrint(i0_ref * bg_s);
		base_ib = sw_lrint(i0_ref * bb_s);
		du_y = sw_lrint(gs_y * 65536.0f);
		dt_y = sw_lrint(gt_y * 65536.0f);
		dk_y = sw_lrint(gw_y * SW_DEPTH_SCALE);
		dr_y = sw_lrint(gi_y * br_s);
		dg_y = sw_lrint(gi_y * bg_s);
		db_y = sw_lrint(gi_y * bb_s);
	}
	const float x_org = 0.5f - p0->x;
	float row_s = s0 + gs_x * x_org + gs_y * dy0;
	float row_t = t0 + gt_x * x_org + gt_y * dy0;
	float row_w = p0->inverse_z + gw_x * x_org + gw_y * dy0;
	float row_i = i0 + gi_x * x_org + gi_y * dy0;
	uint16_t *fb_row = sw_color + (size_t)y * (size_t)sw_width;
	uint32_t *zb_row = sw_depth + (size_t)y * (size_t)sw_width;
	qboolean fg_tri_ready = false;

	while (y <= scan_last)
	{
		int phase_last = scan_last;
		if (left_cur != bottom)
			phase_last = min(phase_last, sw_ceil_int(verts[left_cur]->y - 0.5f) - 1);
		if (right_cur != bottom)
			phase_last = min(phase_last, sw_ceil_int(verts[right_cur]->y - 0.5f) - 1);
		if (phase_last < y)
			phase_last = y;
		qboolean phase_done = false;
		if (edges_fixed && int_attr_ok)
		{
			const int rows = phase_last - y + 1;
			const int rm1 = rows - 1;
			const int l_end = left_ix + rm1 * left_istep;
			const int r_end = right_ix + rm1 * right_istep;
			int l0 = 0, l1 = 0, lstep = 0, r0 = 0, r1 = 0, rstep = 0;
			qboolean ordered = false;
			if (left_ix <= right_ix && l_end <= r_end)
			{
				l0 = left_ix; l1 = l_end; lstep = left_istep;
				r0 = right_ix; r1 = r_end; rstep = right_istep;
				ordered = true;
			}
			else if (right_ix <= left_ix && r_end <= l_end)
			{
				l0 = right_ix; l1 = r_end; lstep = right_istep;
				r0 = left_ix; r1 = l_end; rstep = left_istep;
				ordered = true;
			}
			if (ordered)
			{
				const int xa0 = (l0 + 0x7FFF) >> 16;
				const int xb0 = ((r0 + 0x7FFF) >> 16) - 1;
				const int xa1 = (l1 + 0x7FFF) >> 16;
				const int xb1 = ((r1 + 0x7FFF) >> 16) - 1;
				const int xa_min = xa0 < xa1 ? xa0 : xa1;
				const int xb_max = xb0 > xb1 ? xb0 : xb1;
				if (xa_min > xb_max)
				{
					const float frows = (float)rows;
					y = phase_last + 1;
					left_ix += rows * left_istep;
					right_ix += rows * right_istep;
					base_iu += rows * du_y; base_it += rows * dt_y; base_ik += rows * dk_y;
					base_ir += rows * dr_y; base_ig += rows * dg_y; base_ib += rows * db_y;
					row_s += gs_y * frows; row_t += gt_y * frows; row_w += gw_y * frows; row_i += gi_y * frows;
					fb_row += (size_t)rows * (size_t)sw_width;
					zb_row += (size_t)rows * (size_t)sw_width;
					sw_stats.bench_flex_spans += (unsigned)rows;
					phase_done = true;
				}
				else if (xa_min >= 0 && xb_max < sw_width)
				{
					const int dx_min = xa_min - x_ref;
					const int dx_max = xb_max - x_ref;
					const int u_tl = base_iu + dx_min * du, u_tr = base_iu + dx_max * du;
					const int u_bl = u_tl + rm1 * du_y, u_br = u_tr + rm1 * du_y;
					const int t_tl = base_it + dx_min * dt, t_tr = base_it + dx_max * dt;
					const int t_bl = t_tl + rm1 * dt_y, t_br = t_tr + rm1 * dt_y;
					const int r_tl = base_ir + dx_min * dr, r_tr = base_ir + dx_max * dr;
					const int r_bl = r_tl + rm1 * dr_y, r_br = r_tr + rm1 * dr_y;
					const int g_tl = base_ig + dx_min * dg, g_tr = base_ig + dx_max * dg;
					const int g_bl = g_tl + rm1 * dg_y, g_br = g_tr + rm1 * dg_y;
					const int b_tl = base_ib + dx_min * db, b_tr = base_ib + dx_max * db;
					const int b_bl = b_tl + rm1 * db_y, b_br = b_tr + rm1 * db_y;
					const unsigned max_c = 512u << 9;
					if ((unsigned)u_tl <= (unsigned)max_u && (unsigned)u_tr <= (unsigned)max_u &&
						(unsigned)u_bl <= (unsigned)max_u && (unsigned)u_br <= (unsigned)max_u &&
						(unsigned)t_tl <= (unsigned)max_v && (unsigned)t_tr <= (unsigned)max_v &&
						(unsigned)t_bl <= (unsigned)max_v && (unsigned)t_br <= (unsigned)max_v &&
						(unsigned)r_tl <= max_c && (unsigned)r_tr <= max_c &&
						(unsigned)r_bl <= max_c && (unsigned)r_br <= max_c &&
						(unsigned)g_tl <= max_c && (unsigned)g_tr <= max_c &&
						(unsigned)g_bl <= max_c && (unsigned)g_br <= max_c &&
						(unsigned)b_tl <= max_c && (unsigned)b_tr <= max_c &&
						(unsigned)b_bl <= max_c && (unsigned)b_br <= max_c)
					{
						if (!fg_tri_ready)
						{
							sw_fg_ctx.pix = image->pixels;
							sw_fg_ctx.iw = iw;
							sw_fg_ctx.du_x = du; sw_fg_ctx.dt_x = dt; sw_fg_ctx.dk_x = ikey_step;
							sw_fg_ctx.dr_x = dr; sw_fg_ctx.dg_x = dg; sw_fg_ctx.db_x = db;
							sw_fg_ctx.du_y = du_y; sw_fg_ctx.dt_y = dt_y; sw_fg_ctx.dk_y = dk_y;
							sw_fg_ctx.dr_y = dr_y; sw_fg_ctx.dg_y = dg_y; sw_fg_ctx.db_y = db_y;
							sw_fg_ctx.x_ref = x_ref;
							sw_fg_ctx.stride_fb = sw_width * 2;
							sw_fg_ctx.stride_zb = sw_width * 4;
							fg_tri_ready = true;
						}
						sw_fg_ctx.fb_row = fb_row;
						sw_fg_ctx.zb_row = zb_row;
						sw_fg_ctx.rows = rows;
						sw_fg_ctx.left_ix = l0; sw_fg_ctx.left_istep = lstep;
						sw_fg_ctx.right_ix = r0; sw_fg_ctx.right_istep = rstep;
						sw_fg_ctx.base_iu = base_iu; sw_fg_ctx.base_it = base_it; sw_fg_ctx.base_ik = base_ik;
						sw_fg_ctx.base_ir = base_ir; sw_fg_ctx.base_ig = base_ig; sw_fg_ctx.base_ib = base_ib;
						sw_fg_ctx.writes = 0; sw_fg_ctx.pixels = 0; sw_fg_ctx.blocks = 0;
						sw_flex_gour_phase_pmmx();
						const float frows = (float)rows;
						y = phase_last + 1;
						left_ix += rows * left_istep;
						right_ix += rows * right_istep;
						base_iu += rows * du_y; base_it += rows * dt_y; base_ik += rows * dk_y;
						base_ir += rows * dr_y; base_ig += rows * dg_y; base_ib += rows * db_y;
						row_s += gs_y * frows; row_t += gt_y * frows; row_w += gw_y * frows; row_i += gi_y * frows;
						fb_row += (size_t)rows * (size_t)sw_width;
						zb_row += (size_t)rows * (size_t)sw_width;
						sw_stats.bench_flex_spans += (unsigned)rows;
						sw_stats.bench_flex_blocks += sw_fg_ctx.blocks;
						sw_stats.bench_pixels_flex += sw_fg_ctx.pixels;
						sw_stats.depth_writes += sw_fg_ctx.writes;
						phase_done = true;
					}
				}
			}
		}
		if (!phase_done)
		for (; y <= phase_last; ++y,
			base_iu += du_y, base_it += dt_y, base_ik += dk_y,
			base_ir += dr_y, base_ig += dg_y, base_ib += db_y,
			row_s += gs_y, row_t += gt_y, row_w += gw_y, row_i += gi_y,
			fb_row += sw_width, zb_row += sw_width)
		{
			++sw_stats.bench_flex_spans;
			int xa, xb;
			if (edges_fixed)
			{
				const int min_ix = left_ix < right_ix ? left_ix : right_ix;
				const int max_ix = left_ix > right_ix ? left_ix : right_ix;
				xa = ClampI((min_ix + 0x7FFF) >> 16, 0, sw_width - 1);
				xb = ClampI(((max_ix + 0x7FFF) >> 16) - 1, 0, sw_width - 1);
				left_ix += left_istep;
				right_ix += right_istep;
			}
			else
			{
				xa = ClampI(sw_ceil_int(min(left_x, right_x) - 0.5f), 0, sw_width - 1);
				xb = ClampI(sw_ceil_int(max(left_x, right_x) - 0.5f) - 1, 0, sw_width - 1);
				left_x += left_slope;
				right_x += right_slope;
			}
			if (xa > xb)
				continue;
			++sw_stats.bench_flex_blocks;
			const float fxa = (float)xa;
			int iu = sw_lrint((row_s + gs_x * fxa) * 65536.0f);
			int it = sw_lrint((row_t + gt_x * fxa) * 65536.0f);
			uint32_t ikey = sw_depth_key(row_w + gw_x * fxa);
			const int count = xb - xa + 1;
			const int iu_last = iu + (count - 1) * du;
			const int it_last = it + (count - 1) * dt;
			const qboolean st_in = min(iu, iu_last) >= 0 &&
				max(iu, iu_last) <= max_u &&
				min(it, it_last) >= 0 && max(it, it_last) <= max_v;
			sw_stats.bench_pixels_flex += (unsigned)count;
			if (flat_lit)
			{
				if (st_in)
				{
					sw_flex_span_ctx.fb = fb_row + xa;
					sw_flex_span_ctx.zb = zb_row + xa;
					sw_flex_span_ctx.count = count;
					sw_flex_span_ctx.iu = iu;
					sw_flex_span_ctx.it = it;
					sw_flex_span_ctx.ikey = ikey;
					sw_flex_span_ctx.writes = 0;
					sw_flex_flat_span_pmmx();
					sw_stats.depth_writes += sw_flex_span_ctx.writes;
					continue;
				}
				const uint16_t *const pix = image->pixels;
				unsigned writes = 0;
				for (int x = xa; x <= xb; ++x)
				{
					if (ikey >= zb_row[x])
					{
						const int tx = st_in ? (iu >> 16) : ClampI(iu >> 16, 0, iw - 1);
						const int ty = st_in ? (it >> 16) : ClampI(it >> 16, 0, ih - 1);
						const uint16_t texel = pix[ty * iw + tx];
						if (!has_key || texel != 0)
						{
							fb_row[x] = (uint16_t)(flat_rhi[(texel >> 11) & 31] |
								flat_gmid[(texel >> 5) & 63] | flat_blut[texel & 31]);
							zb_row[x] = ikey;
							++writes;
						}
					}
					iu += du; it += dt; ikey += (uint32_t)ikey_step;
				}
				sw_stats.depth_writes += writes;
				continue;
			}
			const float intensity = row_i + gi_x * fxa;
			unsigned writes = 0;
			if (use_clut)
			{
				int ii = sw_lrint(intensity * clut_scale);
				const int lvl0 = ClampI(ii >> 16, 0, max_lvl);
				const int lvl1 = ClampI((ii + (count - 1) * di) >> 16, 0, max_lvl);
				if (lvl0 == lvl1 && st_in)
				{
					const uint16_t *const crow = clut_tbl[lvl0];
					if (!has_key)
					{
						for (int x = xa; x <= xb; ++x)
						{
							if (ikey >= zb_row[x])
							{
								fb_row[x] = crow[src8[(it >> 16) * iw + (iu >> 16)]];
								zb_row[x] = ikey;
								++writes;
							}
							iu += du; it += dt; ikey += (uint32_t)ikey_step;
						}
					}
					else
					{
						for (int x = xa; x <= xb; ++x)
						{
							if (ikey >= zb_row[x])
							{
								const byte s8 = src8[(it >> 16) * iw + (iu >> 16)];
								if (s8 != 255)
								{
									fb_row[x] = crow[s8];
									zb_row[x] = ikey;
									++writes;
								}
							}
							iu += du; it += dt; ikey += (uint32_t)ikey_step;
						}
					}
				}
				else
				{
					for (int x = xa; x <= xb; ++x)
					{
						if (ikey >= zb_row[x])
						{
							const int tx = st_in ? (iu >> 16) : ClampI(iu >> 16, 0, iw - 1);
							const int ty = st_in ? (it >> 16) : ClampI(it >> 16, 0, ih - 1);
							const byte s8 = src8[ty * iw + tx];
							if (!has_key || s8 != 255)
							{
								const int lvl = ClampI(ii >> 16, 0, max_lvl);
								fb_row[x] = clut_tbl[lvl][s8];
								zb_row[x] = ikey;
								++writes;
							}
						}
						iu += du; it += dt; ii += di; ikey += (uint32_t)ikey_step;
					}
				}
				sw_stats.depth_writes += writes;
				continue;
			}
			int ir = sw_lrint(intensity * sw_flex_affine_base[0] * 131072.0f);
			int ig = sw_lrint(intensity * sw_flex_affine_base[1] * 131072.0f);
			int ib = sw_lrint(intensity * sw_flex_affine_base[2] * 131072.0f);
			for (int x = xa; x <= xb; ++x)
			{
				const size_t idx = (size_t)x;
				if (ikey >= zb_row[idx])
				{
					uint16_t texel;
					if (st_in)
					{
						uint32_t sample_u = (uint32_t)iu;
						uint32_t sample_v = (uint32_t)it;
						__asm__ volatile(
							".intel_syntax noprefix\n"
							"sar ecx, 16\n"
							".byte 0x69, 0xc9\n"
							".Lsw_flex_affine_patch_width: .long 0x12345678\n"
							"sar eax, 16\n"
							"add eax, ecx\n"
							".byte 0x0f, 0xb7, 0x04, 0x45\n"
							".Lsw_flex_affine_patch_pixels: .long 0x12345678\n"
							".att_syntax prefix\n"
							: "+a"(sample_u), "+c"(sample_v) : : "memory");
						texel = (uint16_t)sample_u;
					}
					else
					{
						const int tx = ClampI(iu >> 16, 0, iw - 1);
						const int ty = ClampI(it >> 16, 0, ih - 1);
						texel = image->pixels[ty * iw + tx];
					}
					if (!has_key || texel != 0)
					{
						const int cr = min(512, max(0, ir >> 9));
						const int cg = min(512, max(0, ig >> 9));
						const int cb = min(512, max(0, ib >> 9));
						const uint16_t fpx = (uint16_t)((sw_flex5lut[cr][(texel >> 11) & 31] << 11) |
							(sw_flex6lut[cg][(texel >> 5) & 63] << 5) | sw_flex5lut[cb][texel & 31]);
						fb_row[idx] = fpx;
						zb_row[idx] = ikey;
						++writes;
					}
				}
				iu += du; it += dt; ir += dr; ig += dg; ib += db; ikey += (uint32_t)ikey_step;
			}
			sw_stats.depth_writes += writes;
		}
		if (y > scan_last)
			break;
		qboolean left_changed = false, right_changed = false;
		if (left_cur != bottom && verts[left_cur]->y <= (y + 0.5f))
		{
			do {
				left_prev = left_cur;
				if (++left_cur == 3) left_cur = 0;
			} while (left_cur != bottom && verts[left_cur]->y <= (y + 0.5f));
			lp0 = verts[left_prev];
			lp1 = verts[left_cur];
			left_slope = lp1->y > lp0->y ? (lp1->x - lp0->x) / (lp1->y - lp0->y) : 0.0f;
			left_x = lp0->x + (lp1->y > lp0->y ? ((y + 0.5f) - lp0->y) * left_slope : 0.0f);
			left_changed = true;
		}
		if (right_cur != bottom && verts[right_cur]->y <= (y + 0.5f))
		{
			do {
				right_prev = right_cur;
				if (--right_cur < 0) right_cur = 2;
			} while (right_cur != bottom && verts[right_cur]->y <= (y + 0.5f));
			rp0 = verts[right_prev];
			rp1 = verts[right_cur];
			right_slope = rp1->y > rp0->y ? (rp1->x - rp0->x) / (rp1->y - rp0->y) : 0.0f;
			right_x = rp0->x + (rp1->y > rp0->y ? ((y + 0.5f) - rp0->y) * right_slope : 0.0f);
			right_changed = true;
		}
		if (left_changed || right_changed)
		{
			const qboolean was_fixed = edges_fixed;
			if (was_fixed)
			{
				if (!left_changed)
					left_x = (float)left_ix * (1.0f / 65536.0f);
				if (!right_changed)
					right_x = (float)right_ix * (1.0f / 65536.0f);
			}
			edges_fixed = fabsf(left_x) < 16000.0f && fabsf(left_slope) < 8192.0f &&
				fabsf(right_x) < 16000.0f && fabsf(right_slope) < 8192.0f;
			if (edges_fixed)
			{
				if (left_changed || !was_fixed)
				{
					left_ix = sw_lrint(left_x * 65536.0f);
					left_istep = sw_lrint(left_slope * 65536.0f);
				}
				if (right_changed || !was_fixed)
				{
					right_ix = sw_lrint(right_x * 65536.0f);
					right_istep = sw_lrint(right_slope * 65536.0f);
				}
			}
		}
	}
	++sw_stats.triangles;
	++sw_stats.flex_triangles;
	++sw_stats.bench_flex_tris_affine;
}

static void span_raster_flex_opaque(const flex_screen_vertex_t a, const flex_screen_vertex_t b,
	const flex_screen_vertex_t c, const sw_image_t *image)
{
	if (!sw_flexlut_ready)
		sw_flex_lut_init();
	const qboolean clut = sw_clut_frame && image->src8 != NULL;
	const float x10 = b.x - a.x, y10 = b.y - a.y;
	const float x20 = c.x - a.x, y20 = c.y - a.y;
	const float denom = x10 * y20 - x20 * y10;
	if (!isfinite(denom) || fabsf(denom) < 0.0001f)
		return;
	const float inv = 1.0f / denom;
	float guz_x, guz_y, gvz_x, gvz_y, gw_x, gw_y;
	float gr_x, gr_y, gg_x, gg_y, gb_x, gb_y;
	float gi_x, gi_y;
#define SWO_GRAD(attr, ox, oy) do { \
		const float p10 = b.attr - a.attr; \
		const float p20 = c.attr - a.attr; \
		ox = (p10 * y20 - p20 * y10) * inv; \
		oy = (p20 * x10 - p10 * x20) * inv; \
	} while (0)
	SWO_GRAD(s_over_z, guz_x, guz_y);
	SWO_GRAD(t_over_z, gvz_x, gvz_y);
	SWO_GRAD(inverse_z, gw_x, gw_y);
	if (clut)
		SWO_GRAD(intensity_over_z, gi_x, gi_y);
	else
	{
		SWO_GRAD(red_over_z, gr_x, gr_y);
		SWO_GRAD(green_over_z, gg_x, gg_y);
		SWO_GRAD(blue_over_z, gb_x, gb_y);
	}
#undef SWO_GRAD

	const flex_screen_vertex_t *verts[3] = { &a, &b, &c };
	int top = 0, bottom = 0;
	for (int i = 1; i < 3; ++i)
	{
		if (verts[i]->y < verts[top]->y) top = i;
		if (verts[i]->y > verts[bottom]->y) bottom = i;
	}
	const int scan_first = ClampI((int)ceilf(verts[top]->y - 0.5f), 0, sw_height - 1);
	const int scan_last = ClampI((int)ceilf(verts[bottom]->y - 0.5f) - 1, 0, sw_height - 1);
	int left_prev = top, left_cur = top, right_prev = top, right_cur = top;
	float left_x = 0.0f, right_x = 0.0f, left_slope = 0.0f, right_slope = 0.0f;
	for (int y = scan_first; y <= scan_last; ++y)
	{
		++sw_stats.bench_flex_spans;
		const float y_center = y + 0.5f - a.y;
		const int old_left_prev = left_prev, old_right_prev = right_prev;
		while (left_cur != bottom && verts[left_cur]->y <= (y + 0.5f))
		{
			left_prev = left_cur;
			left_cur = (left_cur + 1) % 3;
		}
		while (right_cur != bottom && verts[right_cur]->y <= (y + 0.5f))
		{
			right_prev = right_cur;
			right_cur = (right_cur + 3 - 1) % 3;
		}
		const flex_screen_vertex_t *lp0 = verts[left_prev], *lp1 = verts[left_cur];
		const flex_screen_vertex_t *rp0 = verts[right_prev], *rp1 = verts[right_cur];
		if (left_prev != old_left_prev || y == scan_first)
		{
			left_slope = (lp1->y > lp0->y) ? (lp1->x - lp0->x) / (lp1->y - lp0->y) : 0.0f;
			left_x = lp0->x + (lp1->y > lp0->y ? ((y + 0.5f) - lp0->y) * left_slope : 0.0f);
		}
		else
			left_x += left_slope;
		if (right_prev != old_right_prev || y == scan_first)
		{
			right_slope = (rp1->y > rp0->y) ? (rp1->x - rp0->x) / (rp1->y - rp0->y) : 0.0f;
			right_x = rp0->x + (rp1->y > rp0->y ? ((y + 0.5f) - rp0->y) * right_slope : 0.0f);
		}
		else
			right_x += right_slope;
		const int xa = ClampI((int)ceilf(min(left_x, right_x) - 0.5f), 0, sw_width - 1);
		const int xb = ClampI((int)ceilf(max(left_x, right_x) - 0.5f) - 1, 0, sw_width - 1);
		if (xa > xb)
			continue;
		const float x_center = xa + 0.5f - a.x;
		float uz = a.s_over_z + guz_x * x_center + guz_y * y_center;
		float vz = a.t_over_z + gvz_x * x_center + gvz_y * y_center;
		float w = a.inverse_z + gw_x * x_center + gw_y * y_center;
		float rz = clut ? (a.intensity_over_z + gi_x * x_center + gi_y * y_center)
				: (a.red_over_z + gr_x * x_center + gr_y * y_center);
		float gz = a.green_over_z + gg_x * x_center + gg_y * y_center;
		float bz = a.blue_over_z + gb_x * x_center + gb_y * y_center;
		uint16_t *const fb_row = sw_color + (size_t)y * sw_width;
		uint32_t *const zb_row = sw_depth + (size_t)y * sw_width;
		int x = xa;
		int remaining = xb - xa + 1;
		while (remaining > 0)
		{
			const int block = min(remaining, SW_SPAN_STEP);
			++sw_stats.bench_flex_blocks;
			if (w <= 0.0f)
				break;
			const float w_end = w + gw_x * block;
			const float iz0 = 1.0f / w;
			const float iz1 = 1.0f / max(w_end, 1e-20f);
			const float u0 = uz * iz0, u1 = (uz + guz_x * block) * iz1;
			const float v0b = vz * iz0, v1b = (vz + gvz_x * block) * iz1;
			const float r0 = rz * iz0, r1 = (rz + (clut ? gi_x : gr_x) * block) * iz1;
			const float g0 = gz * iz0, g1 = (gz + gg_x * block) * iz1;
			const float b0c = bz * iz0, b1c = (bz + gb_x * block) * iz1;
			int iu = (int)(u0 * 65536.0f);
			int it = (int)(v0b * 65536.0f);
			int ir = (int)(r0 * 131072.0f);
			int ig = (int)(g0 * 131072.0f);
			int ib = (int)(b0c * 131072.0f);
			const int du = (int)((u1 - u0) * 65536.0f * SW_INV_WIDTH(block));
			const int dt = (int)((v1b - v0b) * 65536.0f * SW_INV_WIDTH(block));
			const int dr = (int)((r1 - r0) * 131072.0f * SW_INV_WIDTH(block));
			const int dg = (int)((g1 - g0) * 131072.0f * SW_INV_WIDTH(block));
			const int db = (int)((b1c - b0c) * 131072.0f * SW_INV_WIDTH(block));
			uint32_t ikey = (uint32_t)(w * SW_DEPTH_SCALE);
			uint32_t ikey_end = (uint32_t)(max(w_end, 0.0f) * SW_DEPTH_SCALE);
			const int ikey_step = ((int)ikey_end - (int)ikey) / block;
			// E-D/ideas: u,v are affine over the block => px values stay inside
			// [min(iu,iu_end)..max(...)]; monotonicity makes the per-px clamps
			// redundant when BOTH block endpoints are in-texture range.
			const int iu_last = iu + (block - 1) * du;
			const int it_last = it + (block - 1) * dt;
			const qboolean su_in = min(iu, iu_last) >= 0 &&
				max(iu, iu_last) <= ((image->width - 1) << 16);
			const qboolean st_in = min(it, it_last) >= 0 &&
				max(it, it_last) <= ((image->height - 1) << 16);
			const qboolean has_key = !image->no_zero_texel;
			if (clut)
				for (int i = 0; i < block; ++i, ++x)
				{
					++sw_stats.bench_pixels_flex;
					const size_t idx = (size_t)x;
					if (ikey >= zb_row[idx])
					{
						const int tx = ClampI(iu >> 16, 0, image->width - 1);
						const int ty = ClampI(it >> 16, 0, image->height - 1);
						const byte s8 = image->src8[ty * image->width + tx];
						if (s8 != 255)
						{
							// cr = ir>>9 spans [0..512] (256==1.0); level = cr in units of
							// (512/levels): index = (cr * levels) / 512 = (ir * levels) >> 18.
							const int level = min(sw_clut_levels - 1, max(0, (ir * sw_clut_levels) >> 18));
							const uint16_t fpx = sw_shade_clut[sw_clut_cur][level][s8];
							if (sw_dbg_tag_x == x && sw_dbg_tag_y == y)
								sw_ri.Con_Printf(PRINT_ALL,
									"tagxy clut bf=%u ir=%d lvl=%d s8=%d fpx=%04x pal=%04x blkey=%u\n",
									sw_stats.bench_frames, ir, level, s8, fpx, image->pal565[s8], sw_clut_keys ? sw_clut_keys[sw_clut_cur] : 0u);
							fb_row[idx] = fpx;
							zb_row[idx] = ikey;
							++sw_stats.depth_writes;
						}
					}
					iu += du; it += dt; ir += dr; ig += dg; ib += db; ikey += (uint32_t)ikey_step;
				}
			else
				for (int i = 0; i < block; ++i, ++x)
				{
					++sw_stats.bench_pixels_flex;
					const size_t idx = (size_t)x;
					if (ikey >= zb_row[idx])
					{
						uint16_t texel;
						if (su_in && st_in)
						{
							uint32_t sample_u = (uint32_t)iu;
							uint32_t sample_v = (uint32_t)it;
							__asm__ volatile(
								".intel_syntax noprefix\n"
								"sar ecx, 16\n"
								".byte 0x69, 0xc9\n"
								".Lsw_flex_patch_width: .long 0x12345678\n"
								"sar eax, 16\n"
								"add eax, ecx\n"
								".byte 0x0f, 0xb7, 0x04, 0x45\n"
								".Lsw_flex_patch_pixels: .long 0x12345678\n"
								".att_syntax prefix\n"
								: "+a"(sample_u), "+c"(sample_v) : : "memory");
							texel = (uint16_t)sample_u;
						}
						else
						{
							const int tx = ClampI(iu >> 16, 0, image->width - 1);
							const int ty = ClampI(it >> 16, 0, image->height - 1);
							texel = image->pixels[ty * image->width + tx];
						}
						// texel 0x0000 is the colorkey: identical semantics to the
						// salpha==0 branch (no paint, no depth write).
						if (!has_key || texel != 0)
						{
							const int cr = min(512, max(0, ir >> 9)); // fixed [0..512]: 256 == 1.0
							const int cg = min(512, max(0, ig >> 9));
							const int cb = min(512, max(0, ib >> 9));
							const uint16_t fpx = (uint16_t)((sw_flex5lut[cr][(texel >> 11) & 31] << 11) |
								(sw_flex6lut[cg][(texel >> 5) & 63] << 5) | sw_flex5lut[cb][texel & 31]);
							fb_row[idx] = fpx;
							zb_row[idx] = ikey;
							++sw_stats.depth_writes;
						}
					}
					iu += du; it += dt; ir += dr; ig += dg; ib += db; ikey += (uint32_t)ikey_step;
				}
			uz += guz_x * block;
			vz += gvz_x * block;
			rz += gr_x * block;
			gz += gg_x * block;
			bz += gb_x * block;
			w = w_end;
			remaining -= block;
		}
	}
	++sw_stats.triangles;
	++sw_stats.flex_triangles;
	++sw_stats.bench_flex_tris_affine;
}

static void raster_flex_triangle(const flex_screen_vertex_t a, const flex_screen_vertex_t b,
	const flex_screen_vertex_t c, const sw_image_t *image, const qboolean depth_write, const qboolean additive)
{
	if (image == NULL || !isfinite(a.x) || !isfinite(a.y) || !isfinite(b.x) || !isfinite(b.y) ||
		!isfinite(c.x) || !isfinite(c.y))
		return;
	const float area = flex_edge(a, b, c.x, c.y);
	if (!isfinite(area) || fabsf(area) < 0.0001f)
		return;
	const float inverse_area = 1.0f / area;
	const int min_x = ClampI((int)floorf(min(a.x, min(b.x, c.x))), 0, sw_width - 1);
	const int max_x = ClampI((int)ceilf(max(a.x, max(b.x, c.x))), 0, sw_width - 1);
	const int min_y = ClampI((int)floorf(min(a.y, min(b.y, c.y))), 0, sw_height - 1);
	const int max_y = ClampI((int)ceilf(max(a.y, max(b.y, c.y))), 0, sw_height - 1);
	unsigned *const bench_walked = sw_bench_tri_category == 2 ? &sw_stats.bench_walked_sprite :
		sw_bench_tri_category == 1 ? &sw_stats.bench_walked_flex : &sw_stats.bench_walked_world;
	unsigned *const bench_pixels = sw_bench_tri_category == 2 ? &sw_stats.bench_pixels_sprite :
		sw_bench_tri_category == 1 ? &sw_stats.bench_pixels_flex : &sw_stats.bench_pixels_other;
	*bench_walked += (unsigned)((max_x - min_x + 1) * (max_y - min_y + 1));
	for (int y = min_y; y <= max_y; ++y)
		for (int x = min_x; x <= max_x; ++x)
		{
			const float px = x + 0.5f;
			const float py = y + 0.5f;
			const float wa = flex_edge(b, c, px, py) * inverse_area;
			const float wb = flex_edge(c, a, px, py) * inverse_area;
			const float wc = flex_edge(a, b, px, py) * inverse_area;
			if (wa < 0.0f || wb < 0.0f || wc < 0.0f)
				continue;
			++*bench_pixels;
			const float inverse_z = wa * a.inverse_z + wb * b.inverse_z + wc * c.inverse_z;
			if (inverse_z <= 0.0f)
				continue;
			const float z = 1.0f / inverse_z;
			const float s = (wa * a.s_over_z + wb * b.s_over_z + wc * c.s_over_z) * z;
			const float t = (wa * a.t_over_z + wb * b.t_over_z + wc * c.t_over_z) * z;
			const float red = (wa * a.red_over_z + wb * b.red_over_z + wc * c.red_over_z) * z;
			const float green = (wa * a.green_over_z + wb * b.green_over_z + wc * c.green_over_z) * z;
			const float blue = (wa * a.blue_over_z + wb * b.blue_over_z + wc * c.blue_over_z) * z;
			const float alpha = (wa * a.alpha_over_z + wb * b.alpha_over_z + wc * c.alpha_over_z) * z;
			const int tx = ClampI((int)floorf(s), 0, image->width - 1);
			const int ty = ClampI((int)floorf(t), 0, image->height - 1);
			byte sprite_alpha;
			const uint16_t color = modulate(image->pixels[ty * image->width + tx], red, green, blue, alpha, &sprite_alpha);
			if (sprite_alpha != 0)
				SW_PutPixel(x, y, sw_sprite_no_depth_test ? FLT_MAX : inverse_z, color, sprite_alpha,
					depth_write && sprite_alpha == 255 && !sw_sprite_no_depth_test, additive);
		}
	++sw_stats.triangles;
	++sw_stats.flex_triangles;
}

// Project flex vertex index `vertex` (world position in lerped[vertex]) once
// and cache the screen coordinates plus inverse-z for every incident triangle
// of this entity. Returns false when the vertex is behind the near plane, in
// which case the caller must fall back to the general clipped path.
// E9/ideas#9: pointer-returning lookup — callers only read the slot, so
// skip the 45-byte *out = *cache copy per corner (~160KB/frame at 3,970
// lookups). Returns NULL for z < SW_NEAR_CLIP; callers never read the slot
// in that case (the clip path rebuilds corners via entity_transform_basis).
static const flex_proj_cache_t *flex_proj_lookup(const entity_t *entity, const vec3_t lerped[], const float m[3][3],
	const float t[3], const int vertex)
{
	flex_proj_cache_t *cache = &sw_flex_proj_cache[vertex];
	if (cache->entity_seq != sw_flex_proj_cache_entity_seq)
	{
		// E7: one fused View x Entity matrix per entity-frame; 9 mul + 9 add per
		// vertex fill (was entity_transform_basis + world_to_view: 21 mul + 18 add).
		sw_vertex_t view;
		view.x = m[0][0] * lerped[vertex][0] + m[0][1] * lerped[vertex][1] + m[0][2] * lerped[vertex][2] + t[0];
		view.y = m[1][0] * lerped[vertex][0] + m[1][1] * lerped[vertex][1] + m[1][2] * lerped[vertex][2] + t[1];
		view.z = m[2][0] * lerped[vertex][0] + m[2][1] * lerped[vertex][1] + m[2][2] * lerped[vertex][2] + t[2];
		(void)entity;
		const float w = 1.0f / view.z;
		cache->x = sw_refdef.x + sw_refdef.width * 0.5f + view.x * projection_x * w;
		cache->y = sw_refdef.y + sw_refdef.height * 0.5f - view.y * projection_y * w;
		cache->z = view.z;
		cache->inverse_z = w;
		cache->entity_seq = sw_flex_proj_cache_entity_seq;
	}
	return cache->z >= SW_NEAR_CLIP ? cache : NULL;
}

static void dispatch_flex_screen_triangle(const flex_screen_vertex_t a, const flex_screen_vertex_t b,
	const flex_screen_vertex_t c, const sw_image_t *image, const qboolean depth_write, const qboolean additive);

static void draw_flex_triangle(const vec3_t points[3], const float uv[3][2], const float colors[3][4],
	const sw_image_t *image, const qboolean depth_write, const qboolean additive)
{
	flex_raster_vertex_t input[3];
	for (int i = 0; i < 3; ++i)
	{
		const sw_vertex_t view = world_to_view(points[i], uv[i][0] * image->width, uv[i][1] * image->height);
		input[i].x = view.x;
		input[i].y = view.y;
		input[i].z = view.z;
		input[i].s = view.s;
		input[i].t = view.t;
		input[i].red = colors[i][0];
		input[i].green = colors[i][1];
		input[i].blue = colors[i][2];
		input[i].alpha = colors[i][3];
	}
	flex_raster_vertex_t clipped[5];
	const int count = clip_flex_near(input, clipped);
	if (count < 3)
		return;
	const flex_screen_vertex_t first = project_flex(clipped[0]);
	for (int i = 1; i + 1 < count; ++i)
		dispatch_flex_screen_triangle(first, project_flex(clipped[i]), project_flex(clipped[i + 1]),
			image, depth_write, additive);
}

static void dispatch_flex_screen_triangle(const flex_screen_vertex_t a, const flex_screen_vertex_t b,
	const flex_screen_vertex_t c, const sw_image_t *image, const qboolean depth_write, const qboolean additive)
{
	static cvar_t *sw_spans;
	sw_dbg_tag_src = sw_bench_tri_category == 2 ? -3 : -2;
	if (sw_dbg_tag_x >= 0 && sw_dbg_tag_y >= 0)
	{
		const float px = sw_dbg_tag_x + 0.5f, py = sw_dbg_tag_y + 0.5f;
		const float e0 = flex_edge(a, b, px, py);
		const float e1 = flex_edge(b, c, px, py);
		const float e2 = flex_edge(c, a, px, py);
		if (!((e0 < 0.0f || e1 < 0.0f || e2 < 0.0f) && (e0 > 0.0f || e1 > 0.0f || e2 > 0.0f)))
			sw_ri.Con_Printf(PRINT_ALL, "tagxy %s bf=%u img=%s iz=(%g %g %g) dw=%d add=%d\n",
				sw_bench_tri_category == 2 ? "sprite" : "flex", sw_stats.bench_frames,
				image != NULL ? image->name : "?", a.inverse_z, b.inverse_z, c.inverse_z,
				(int)depth_write, (int)additive);
	}
	if (sw_spans == NULL)
		sw_spans = sw_ri.Cvar_Get("r_swspans", "1", 0);
	if (sw_spans != NULL && sw_spans->value != 0.0f && !sw_dbg_nospan)
		span_raster_flex_triangle(a, b, c, image, depth_write, additive);
	else
		raster_flex_triangle(a, b, c, image, depth_write, additive);
}

static const char *book_dbg_pat;
static qboolean book_dbg_ready;
static qboolean book_dbg_on(void)
{
	if (!book_dbg_ready)
	{
		book_dbg_ready = true;
		const char *s = getenv("H2DOS_DBG_MODELSKIN");
		if (s != NULL && *s != 0)
			book_dbg_pat = s;
	}
	return book_dbg_pat != NULL;
}

static qboolean flex_model_frame_valid(const sw_model_t *model, const int frame)
{
	if (model->frame_remap != NULL)
		return frame >= 0 && frame < model->frame_remap_count;
	return frame >= 0 && frame < model->flex->header.num_frames;
}

static int flex_model_frame_index(const sw_model_t *model, const int frame)
{
	if (!flex_model_frame_valid(model, frame))
		return model->frame_remap != NULL ? model->frame_remap[0] : 0;
	return model->frame_remap != NULL ? model->frame_remap[frame] : frame;
}

// Conservative whole-entity cull: rejects a flex model whose world-space
// bounding sphere lies outside the frustum or strictly behind already-drawn
// opaque world depth. Never drops a visible pixel.
static qboolean flex_sphere_culled(const vec3_t origin, const float radius, const qboolean allow_z_cull)
{
	const vec3_t delta = {
		origin[0] - sw_refdef.vieworg[0],
		origin[1] - sw_refdef.vieworg[1],
		origin[2] - sw_refdef.vieworg[2]
	};
	const float vx = dot3(delta, view_right);
	const float vy = dot3(delta, view_up);
	const float vz = dot3(delta, view_forward);
	const float r = radius + 0.5f;
	if (vz + r < SW_NEAR_CLIP ||
		vx - frustum_kx1 * vz > r * frustum_nx1 ||
		frustum_kx0 * vz - vx > r * frustum_nx0 ||
		vy - frustum_ky1 * vz > r * frustum_ny1 ||
		frustum_ky0 * vz - vy > r * frustum_ny0)
		return true;
	if (!allow_z_cull || sw_depth == NULL || vz <= r + SW_NEAR_CLIP)
		return false;
	const float z_min = vz - r;
	const float z_max = vz + r;
	const float x_lo = (vx - r) / ((vx - r) >= 0.0f ? z_max : z_min);
	const float x_hi = (vx + r) / ((vx + r) >= 0.0f ? z_min : z_max);
	const float y_lo = (vy - r) / ((vy - r) >= 0.0f ? z_max : z_min);
	const float y_hi = (vy + r) / ((vy + r) >= 0.0f ? z_min : z_max);
	const float cx = sw_refdef.x + sw_refdef.width * 0.5f;
	const float cy = sw_refdef.y + sw_refdef.height * 0.5f;
	const int sx0 = ClampI(sw_floor_int(cx + x_lo * projection_x) - 1, 0, sw_width - 1);
	const int sx1 = ClampI(sw_ceil_int(cx + x_hi * projection_x) + 1, 0, sw_width - 1);
	const int sy0 = ClampI(sw_floor_int(cy - y_hi * projection_y) - 1, 0, sw_height - 1);
	const int sy1 = ClampI(sw_ceil_int(cy - y_lo * projection_y) + 1, 0, sw_height - 1);
	if (sx0 > sx1 || sy0 > sy1)
		return true;
	const int area = (sx1 - sx0 + 1) * (sy1 - sy0 + 1);
	if (area > 8192)
		return false;
	const uint32_t max_key = sw_depth_key(1.0f / z_min) + 32u;
	// 5-point fast reject: visible entities bail on the first probe.
	const int mx = (sx0 + sx1) >> 1;
	const int my = (sy0 + sy1) >> 1;
	if (sw_depth[(size_t)my * sw_width + mx] <= max_key ||
		sw_depth[(size_t)sy0 * sw_width + sx0] <= max_key ||
		sw_depth[(size_t)sy0 * sw_width + sx1] <= max_key ||
		sw_depth[(size_t)sy1 * sw_width + sx0] <= max_key ||
		sw_depth[(size_t)sy1 * sw_width + sx1] <= max_key)
		return false;
	for (int y = sy0; y <= sy1; ++y)
	{
		const uint32_t *zrow = sw_depth + (size_t)y * sw_width;
		for (int x = sx0; x <= sx1; ++x)
			if (zrow[x] <= max_key)
				return false;
	}
	return true;
}

void SW_RasterFlexEntity(const entity_t *entity, const sw_model_t *model, const qboolean shadow_pass)
{
	static vec3_t lerped[SW_MAX_FLEX_VERTS];
	static float intensities[SW_MAX_FLEX_VERTS];
	// E2 (ideas #2, pm-mca baseline #75): byte vertex components go through a
	// byte->float LUT instead of a store->FILD chain per access (34/89 clk of
	// the gradient loop were fp-operand stalls on that serialization). Exact
	// 0..255 integers in fp32 => bit-identical to FILD conversion.
	static float sw_byte2float[256];
	static qboolean sw_byte2float_ready = false;
	if (!sw_byte2float_ready)
	{
		for (int i = 0; i < 256; ++i)
			sw_byte2float[i] = (float)i;
		sw_byte2float_ready = true;
	}
	const uclock_t prologue_start = uclock();
	if (entity == NULL || model == NULL || model->flex == NULL || (entity->flags & RF_NODRAW) ||
		!isfinite(entity->scale) || entity->scale <= 0.0f || !isfinite(entity->backlerp) ||
		!isfinite(entity->angles[0]) || !isfinite(entity->angles[1]) || !isfinite(entity->angles[2]))
		return;
	const sw_flex_t *flex = model->flex;
	const int frame_index = flex_model_frame_index(model, entity->frame);
	const int old_frame_index = flex_model_frame_index(model, entity->oldframe);
	const sw_flex_frame_t *frame = &flex->frames[frame_index];
	const sw_flex_frame_t *old_frame = &flex->frames[old_frame_index];
	const float back_lerp = min(1.0f, max(0.0f, entity->backlerp));
	const float front_lerp = 1.0f - back_lerp;
	const float scale = entity->scale;
	qboolean use_swap = flex->num_clusters > 0 && entity->swapFrame != NO_SWAP_FRAME &&
		flex_model_frame_valid(model, entity->swapFrame);
	const int swap_frame_index = flex_model_frame_index(model, entity->swapFrame);
	const int old_swap_frame_index = flex_model_frame_index(model, entity->oldSwapFrame);
	float local_radius = max(frame->origin_radius, old_frame->origin_radius);
	if (use_swap)
	{
		local_radius = max(local_radius, flex->frames[swap_frame_index].origin_radius);
		local_radius = max(local_radius, flex->frames[old_swap_frame_index].origin_radius);
	}
	float world_radius = local_radius * scale;
	if (flex->num_clusters > 0)
		world_radius *= 2.0f;
	const qboolean allow_z_cull = !(entity->flags & RF_NODEPTHTEST) &&
		sw_tile_bands == 0 && !sw_scan2_active() && sw_dbg_tag_x < 0;
	const qboolean entity_culled = flex_sphere_culled(entity->origin, world_radius, allow_z_cull);
	const qboolean need_refs = flex->reference_type != REF_NULL && flex->references != NULL &&
		entity->referenceInfo != NULL && !(entity->flags & RF_IGNORE_REFS);
	if (entity_culled && !need_refs)
	{
		sw_stats.bench_us_flex_prologue += (unsigned long long)(uclock() - prologue_start);
		return;
	}
	float move[3];
	float front[3];
	float back[3];
	for (int axis = 0; axis < 3; ++axis)
	{
		move[axis] = (front_lerp * frame->translate[axis] + back_lerp * old_frame->translate[axis]) * scale;
		front[axis] = front_lerp * frame->scale[axis] * scale;
		back[axis] = back_lerp * old_frame->scale[axis] * scale;
	}
	unsigned used_seq = 0;
	if (!entity_culled)
	{
		if (++sw_flex_vused_seq == 0)
		{
			memset(sw_flex_vused, 0, sizeof(sw_flex_vused));
			sw_flex_vused_seq = 1;
		}
		used_seq = sw_flex_vused_seq;
		const int shade_row = (sw_lrint(entity->angles[1] * (SW_SHADEDOT_QUANT / (2.0f * (float)M_PI))) & (SW_SHADEDOT_QUANT - 1));
		const float *const shade_dots = r_avertexnormal_dots[shade_row];
		const sw_flex_vertex_t *const fverts = frame->vertices;
		const sw_flex_vertex_t *const overts = old_frame->vertices;
		const float f0 = front[0], f1 = front[1], f2 = front[2];
		const float m0 = move[0], m1 = move[1], m2 = move[2];
		const qboolean no_back = (back_lerp == 0.0f);
		const float b0 = back[0], b1 = back[1], b2 = back[2];
		unsigned lerped_count = 0;
		for (int mi = 0; mi < flex->header.num_mesh_nodes; ++mi)
		{
			const fmnodeinfo_t *nd = entity->fmnodeinfo != NULL ? &entity->fmnodeinfo[mi] : NULL;
			if (nd != NULL && (nd->flags & FMNI_NO_DRAW))
				continue;
			const sw_flex_mesh_t *m = &flex->meshes[mi];
			const int vc = m->vert_count;
			const int *const vi = m->vert_indices;
			if (no_back)
			{
				for (int k = 0; k < vc; ++k)
				{
					const int v = vi[k];
					if (sw_flex_vused[v] == used_seq)
						continue;
					sw_flex_vused[v] = used_seq;
					++lerped_count;
					const sw_flex_vertex_t *fv = &fverts[v];
					lerped[v][0] = sw_byte2float[fv->v[0]] * f0 + m0;
					lerped[v][1] = sw_byte2float[fv->v[1]] * f1 + m1;
					lerped[v][2] = sw_byte2float[fv->v[2]] * f2 + m2;
					intensities[v] = shade_dots[fv->lightnormalindex];
				}
			}
			else
			{
				for (int k = 0; k < vc; ++k)
				{
					const int v = vi[k];
					if (sw_flex_vused[v] == used_seq)
						continue;
					sw_flex_vused[v] = used_seq;
					++lerped_count;
					const sw_flex_vertex_t *fv = &fverts[v];
					const sw_flex_vertex_t *ov = &overts[v];
					lerped[v][0] = sw_byte2float[fv->v[0]] * f0 + sw_byte2float[ov->v[0]] * b0 + m0;
					lerped[v][1] = sw_byte2float[fv->v[1]] * f1 + sw_byte2float[ov->v[1]] * b1 + m1;
					lerped[v][2] = sw_byte2float[fv->v[2]] * f2 + sw_byte2float[ov->v[2]] * b2 + m2;
					intensities[v] = shade_dots[fv->lightnormalindex] * front_lerp +
						shade_dots[ov->lightnormalindex] * back_lerp;
				}
			}
		}
		sw_stats.bench_flex_vertex_lerps += lerped_count;
	}
	Placement_t current_joints[SW_MAX_FLEX_JOINTS];
	matrix3_t current_rotations[SW_MAX_FLEX_JOINTS];
	int current_joint_indices[SW_MAX_FLEX_JOINTS] = { 0 };
	qboolean have_rotations = false;
	if (flex->num_clusters > 0 && flex->skeleton_placements != NULL)
	{
		for (int joint = 0; joint < flex->num_clusters; ++joint)
			interpolate_flex_placement(&flex->skeleton_placements[frame_index * flex->num_clusters + joint],
				&flex->skeleton_placements[old_frame_index * flex->num_clusters + joint], move, front, back, &current_joints[joint]);
		have_rotations = make_flex_rotations(entity, flex->num_clusters, current_joints,
			current_rotations, current_joint_indices);
		if (have_rotations && !entity_culled)
			rotate_flex_clusters(flex, current_joints, current_rotations, lerped, used_seq);
	}
	sw_stats.bench_us_flex_prologue += (unsigned long long)(uclock() - prologue_start);
	float cr = 0.0f, sr = 0.0f, cp = 0.0f, sp = 0.0f, cy = 0.0f, sy = 0.0f;
	float ent_view_m[3][3];
	float ent_view_t[3];
	if (!entity_culled)
	{
		cr = cosf(-entity->angles[2]);
		sr = sinf(-entity->angles[2]);
		cp = cosf(-entity->angles[0]);
		sp = sinf(-entity->angles[0]);
		cy = cosf(entity->angles[1]);
		sy = sinf(entity->angles[1]);
		flex_fused_view_matrix(cr, sr, cp, sp, cy, sy, entity->origin, ent_view_m, ent_view_t);
		flex_proj_cache_reset();
	}
	const uclock_t swaprefs_start = uclock();
	Placement_t swap_joints[SW_MAX_FLEX_JOINTS];
	matrix3_t swap_rotations[SW_MAX_FLEX_JOINTS];
	int swap_joint_indices[SW_MAX_FLEX_JOINTS] = { 0 };
	if (use_swap)
	{
		const sw_flex_frame_t *swap_frame = &flex->frames[swap_frame_index];
		const sw_flex_frame_t *old_swap_frame = &flex->frames[old_swap_frame_index];
		float swap_move[3];
		float swap_front[3];
		float swap_back[3];
		for (int axis = 0; axis < 3; ++axis)
		{
			swap_move[axis] = (front_lerp * swap_frame->translate[axis] + back_lerp * old_swap_frame->translate[axis]) * scale;
			swap_front[axis] = front_lerp * swap_frame->scale[axis] * scale;
			swap_back[axis] = back_lerp * old_swap_frame->scale[axis] * scale;
		}
		if (!entity_culled)
		{
			for (int vertex = 0; vertex < flex->cluster_counts[0]; ++vertex)
			{
				const int index = flex->cluster_vertices[0][vertex];
				for (int axis = 0; axis < 3; ++axis)
					lerped[index][axis] = sw_byte2float[swap_frame->vertices[index].v[axis]] * swap_front[axis] +
						sw_byte2float[old_swap_frame->vertices[index].v[axis]] * swap_back[axis] + swap_move[axis];
			}
		}
		for (int joint = 0; joint < flex->num_clusters; ++joint)
			interpolate_flex_placement(&flex->skeleton_placements[swap_frame_index * flex->num_clusters + joint],
				&flex->skeleton_placements[old_swap_frame_index * flex->num_clusters + joint], swap_move, swap_front, swap_back, &swap_joints[joint]);
		if (make_flex_rotations(entity, flex->num_clusters, swap_joints, swap_rotations, swap_joint_indices))
		{
			if (!entity_culled)
			{
				rotate_flex_clusters(flex, swap_joints, swap_rotations, lerped, used_seq);
				for (int vertex = 0; vertex < flex->cluster_counts[0]; ++vertex)
				{
					const int index = flex->cluster_vertices[0][vertex];
					if (sw_flex_vused[index] == used_seq)
					{
						VectorSubtract(lerped[index], swap_joints[0].origin, lerped[index]);
						VectorAdd(lerped[index], current_joints[0].origin, lerped[index]);
					}
				}
			}
		}
		else
			use_swap = false;
	}
	if (need_refs)
	{
		LERPedReferences_t *reference_info = entity->referenceInfo;
		reference_info->refType = flex->reference_type;
		if (reference_info->jointIDs == NULL)
			reference_info->jointIDs = jointIDs[flex->reference_type];
		const float delta = sw_refdef.time - reference_info->lastUpdate;
		reference_info->lastUpdate = sw_refdef.time;
		for (int reference = 0; reference < flex->num_references; ++reference)
		{
			Placement_t *current = &reference_info->references[reference].placement;
			Placement_t *old = &reference_info->oldReferences[reference].placement;
			if (delta <= REF_MINCULLTIME) *old = *current;
			const int joint_id = reference_info->jointIDs != NULL ? reference_info->jointIDs[reference] : -1;
			const qboolean swap_reference = use_swap && joint_id >= 0;
			if (swap_reference)
			{
				const sw_flex_frame_t *swap_frame = &flex->frames[swap_frame_index];
				const sw_flex_frame_t *old_swap_frame = &flex->frames[old_swap_frame_index];
				float swap_move[3], swap_front[3], swap_back[3];
				for (int axis = 0; axis < 3; ++axis)
				{
					swap_move[axis] = (front_lerp * swap_frame->translate[axis] + back_lerp * old_swap_frame->translate[axis]) * scale;
					swap_front[axis] = front_lerp * swap_frame->scale[axis] * scale;
					swap_back[axis] = back_lerp * old_swap_frame->scale[axis] * scale;
				}
				interpolate_flex_placement(&flex->references[swap_frame_index * flex->num_references + reference],
					&flex->references[old_swap_frame_index * flex->num_references + reference], swap_move, swap_front, swap_back, current);
			}
			else
				interpolate_flex_placement(&flex->references[frame_index * flex->num_references + reference],
					&flex->references[old_frame_index * flex->num_references + reference], move, front, back, current);
			if (have_rotations && joint_id >= 0 && joint_id < flex->num_clusters)
			{
				const Placement_t *joints = swap_reference ? swap_joints : current_joints;
				const matrix3_t *rotations = swap_reference ? swap_rotations : current_rotations;
				for (int joint = joint_id; joint >= 0; --joint)
				{
					RotatePointAboutLocalOrigin(rotations[joint], joints[joint].origin, current->origin);
					RotatePointAboutLocalOrigin(rotations[joint], joints[joint].origin, current->direction);
					RotatePointAboutLocalOrigin(rotations[joint], joints[joint].origin, current->up);
				}
			}
			if (swap_reference)
			{
				VectorSubtract(current->origin, swap_joints[0].origin, current->origin);
				VectorAdd(current->origin, current_joints[0].origin, current->origin);
			}
			if (delta > REF_MINCULLTIME) *old = *current;
		}
		++sw_stats.reference_updates;
	}
	const uclock_t tris_start = uclock();
	sw_stats.bench_us_flex_swaprefs += (unsigned long long)(tris_start - swaprefs_start);
	if (entity_culled)
		return;
	float base_light[3];
	flex_light(entity, base_light);
	sw_image_t *base_skin = entity->skin;
	if (base_skin == NULL && entity->skinnum >= 0 && entity->skinnum < flex->header.num_skins)
		base_skin = flex->skins[entity->skinnum];
	if (base_skin == NULL)
		base_skin = flex->skins[0];
	if (base_skin == NULL)
		return;
	const qboolean additive = (entity->flags & (RF_TRANS_ADD | RF_TRANS_ADD_ALPHA)) != 0;
	const float entity_alpha = (entity->flags & RF_TRANS_GHOST) ? base_light[0] * 0.5f : entity->color.a / 255.0f;
	const qboolean opaque_depth = !(entity->flags & RF_TRANS_ANY) && entity->color.a == 255;
	// E55c: premultiply per-vertex gouraud color (base_light * intensity) once
	// per entity; the value per incident triangle corner is the same
	// two-operand product the colors[][] loop would compute, bit-identical.
	const qboolean flex_opaque_ok = opaque_depth && !additive && !shadow_pass;
	const qboolean fullbright = (entity->flags & RF_FULLBRIGHT) != 0;
	const qboolean entity_clut_on = flex_opaque_ok && sw_clut_frame;
	const float clut_lvl_scale = (float)sw_clut_levels * 0.5f;
	const int clut_max_lvl = sw_clut_levels > 0 ? sw_clut_levels - 1 : 0;
	const qboolean affine_on = sw_flex_affine_enabled();
	if (flex_opaque_ok && flex->render_num_xyz <= SW_MAX_FLEX_VERTS)
	{
		sw_flex_affine_base[0] = base_light[0];
		sw_flex_affine_base[1] = base_light[1];
		sw_flex_affine_base[2] = base_light[2];
		if (!affine_on && (!entity_clut_on || base_skin->src8 == NULL))
		{
			for (int vertex = 0; vertex < flex->render_num_xyz; ++vertex)
			{
				const float intensity = fullbright ? 1.0f : intensities[vertex];
				sw_flex_vcolor[vertex][0] = base_light[0] * intensity;
				sw_flex_vcolor[vertex][1] = base_light[1] * intensity;
				sw_flex_vcolor[vertex][2] = base_light[2] * intensity;
			}
		}
	}
	// Batch-project vertices used by drawn meshes only (skips FMNI_NO_DRAW limbs/weapons)
	// with 5-bit clip/screen outcodes, pre-rounded screen coordinates, depth keys,
	// pre-quantized [0..512] vertex color factors, and whole-mesh-node outcode culling.
	byte mesh_oc_all[64];
	{
		if (++sw_flex_bproj_seq == 0)
		{
			memset(sw_flex_bproj_seq_arr, 0, sizeof(sw_flex_bproj_seq_arr));
			sw_flex_bproj_seq = 1;
		}
		const unsigned seq = sw_flex_bproj_seq;
		const float cx = sw_refdef.x + sw_refdef.width * 0.5f;
		const float cy = sw_refdef.y + sw_refdef.height * 0.5f;
		const float fw = (float)sw_width;
		const float fh = (float)sw_height;
		const float bl_r256 = base_light[0] * 256.0f;
		const float bl_g256 = base_light[1] * 256.0f;
		const float bl_b256 = base_light[2] * 256.0f;
		const float m00 = ent_view_m[0][0] * projection_x, m01 = ent_view_m[0][1] * projection_x, m02 = ent_view_m[0][2] * projection_x, t0 = ent_view_t[0] * projection_x;
		const float m10 = -ent_view_m[1][0] * projection_y, m11 = -ent_view_m[1][1] * projection_y, m12 = -ent_view_m[1][2] * projection_y, t1 = -ent_view_t[1] * projection_y;
		const float m20 = ent_view_m[2][0], m21 = ent_view_m[2][1], m22 = ent_view_m[2][2], t2 = ent_view_t[2];
		const short fb_cr = (short)ClampI(sw_lrint(bl_r256), 0, 512);
		const short fb_cg = (short)ClampI(sw_lrint(bl_g256), 0, 512);
		const short fb_cb = (short)ClampI(sw_lrint(bl_b256), 0, 512);
		for (int mi = 0; mi < flex->header.num_mesh_nodes; ++mi)
		{
			const fmnodeinfo_t *nd = entity->fmnodeinfo != NULL ? &entity->fmnodeinfo[mi] : NULL;
			if (nd != NULL && (nd->flags & FMNI_NO_DRAW))
				continue;
			const sw_flex_mesh_t *m = &flex->meshes[mi];
			const int vc = m->vert_count;
			const int *vi = m->vert_indices;
			byte oc_all = vc > 0 ? 0xFF : 0;
			for (int k = 0; k < vc; ++k)
			{
				const int v = vi[k];
				sw_flex_bproj_t *bp = &sw_flex_bproj[v];
				if (sw_flex_bproj_seq_arr[v] != seq)
				{
					sw_flex_bproj_seq_arr[v] = seq;
					const float lx = lerped[v][0], ly = lerped[v][1], lz = lerped[v][2];
					const float vz = m20 * lx + m21 * ly + m22 * lz + t2;
					if (vz < SW_NEAR_CLIP)
					{
						bp->outcode = 16;
						bp->inverse_z = 0.0f;
					}
					else
					{
						const float vx = m00 * lx + m01 * ly + m02 * lz + t0;
						const float vy = m10 * lx + m11 * ly + m12 * lz + t1;
						const float inv_z = 1.0f / vz;
						const float sx = cx + vx * inv_z;
						const float sy = cy + vy * inv_z;
						bp->x = sx;
						bp->y = sy;
						bp->inverse_z = inv_z;
						bp->ix = sw_lrint(sx);
						bp->iy = sw_lrint(sy);
						bp->depth_key = sw_depth_key(inv_z);
						byte oc = 0;
						if (sx < 0.0f) oc |= 1;
						else if (sx >= fw) oc |= 2;
						if (sy < 0.0f) oc |= 4;
						else if (sy >= fh) oc |= 8;
						bp->outcode = oc;
						if (flex_opaque_ok)
						{
							if (entity_clut_on)
							{
								const float intensity = fullbright ? 1.0f : intensities[v];
								bp->ilvl = (byte)ClampI(sw_lrint(intensity * clut_lvl_scale), 0, clut_max_lvl);
							}
							else if (fullbright)
							{
								bp->cr = fb_cr;
								bp->cg = fb_cg;
								bp->cb = fb_cb;
							}
							else
							{
								const float intensity = intensities[v];
								bp->cr = (short)ClampI(sw_lrint(bl_r256 * intensity), 0, 512);
								bp->cg = (short)ClampI(sw_lrint(bl_g256 * intensity), 0, 512);
								bp->cb = (short)ClampI(sw_lrint(bl_b256 * intensity), 0, 512);
							}
						}
					}
				}
				oc_all &= bp->outcode;
			}
			if (mi < 64)
				mesh_oc_all[mi] = oc_all;
		}
	}
	static cvar_t *sw_wind;
	if (sw_wind == NULL)
	{
		const char *env = getenv("H2DOS_SW_WIND");
		sw_wind = sw_ri.Cvar_Get("r_swwind", env != NULL ? env : "1", 0);
	}
	const qboolean wind_enabled = sw_wind != NULL && sw_wind->value != 0.0f;
	const sw_image_t *clut_selected_skin = NULL;
	for (int mesh_index = 0; mesh_index < flex->header.num_mesh_nodes; ++mesh_index)
	{
		const fmnodeinfo_t *node = entity->fmnodeinfo != NULL ? &entity->fmnodeinfo[mesh_index] : NULL;
		if (book_dbg_on() && strstr(base_skin != NULL && base_skin->name != NULL ? base_skin->name : "", book_dbg_pat) != NULL)
			sw_ri.Con_Printf(PRINT_ALL,
				"modeldbg node=%d/%d nodeinfo=%s flags=%d skin=%d base=%s usec=%d\n",
				mesh_index, flex->header.num_mesh_nodes, node != NULL ? "set" : "NULL",
				node != NULL ? node->flags : -1, node != NULL ? node->skin : -1,
				(base_skin != NULL && base_skin->name != NULL) ? base_skin->name : "null",
				node != NULL ? (int)(node->flags & FMNI_USE_COLOR) : 0);
		if (node != NULL && (node->flags & FMNI_NO_DRAW))
			continue;
		if (mesh_index < 64 && mesh_oc_all[mesh_index] != 0)
		{
			const int ntris = flex->meshes[mesh_index].num_tris;
			if (mesh_oc_all[mesh_index] & 16)
				sw_stats.bench_flex_tris_behind += (unsigned)ntris;
			else
				sw_stats.bench_flex_tris_bbox += (unsigned)ntris;
			continue;
		}
		sw_image_t *skin = base_skin;
		if (node != NULL && (node->flags & FMNI_USE_SKIN) && node->skin >= 0 && node->skin < flex->header.num_skins)
		{
			if (entity->skins != NULL && entity->skins[node->skin] != NULL)
				skin = entity->skins[node->skin];
			else if (flex->skins[node->skin] != NULL)
				skin = flex->skins[node->skin];
		}
		if (skin == NULL || skin->pixels == NULL)
			continue;
		const qboolean use_color = node != NULL && (node->flags & FMNI_USE_COLOR);
		const qboolean mesh_opaque = flex_opaque_ok && !use_color;
		const qboolean mesh_clut = mesh_opaque && entity_clut_on && skin->src8 != NULL;
		if (mesh_clut)
		{
			if (skin != clut_selected_skin)
			{
				sw_clut_select(base_light, skin);
				clut_selected_skin = skin;
			}
		}
		else
		{
			sw_flex_patch_skin(skin);
			if (mesh_opaque && entity_clut_on && base_skin->src8 != NULL)
			{
				// Fallback node with M32 skin on an entity that skipped vcolor build.
				for (int vertex = 0; vertex < flex->render_num_xyz; ++vertex)
				{
					const float intensity = fullbright ? 1.0f : intensities[vertex];
					sw_flex_vcolor[vertex][0] = base_light[0] * intensity;
					sw_flex_vcolor[vertex][1] = base_light[1] * intensity;
					sw_flex_vcolor[vertex][2] = base_light[2] * intensity;
				}
			}
		}
		const float node_color[4] = {
			use_color ? node->color.r / 255.0f : 1.0f,
			use_color ? node->color.g / 255.0f : 1.0f,
			use_color ? node->color.b / 255.0f : 1.0f,
			use_color ? node->color.a / 255.0f : entity_alpha
		};
		const float skin_fw = (float)skin->width;
		const float skin_fh = (float)skin->height;
		const sw_flex_mesh_t *mesh = &flex->meshes[mesh_index];
		const int tri_end = mesh->start_tri + mesh->num_tris;
		for (int ti = mesh->start_tri; ti < tri_end; ++ti)
		{
			const sw_flex_rtri_t *rt = &flex->rtri[ti];
			const int v0 = rt->vi[0], v1 = rt->vi[1], v2 = rt->vi[2];
			const sw_flex_bproj_t *p0 = &sw_flex_bproj[v0];
			const sw_flex_bproj_t *p1 = &sw_flex_bproj[v1];
			const sw_flex_bproj_t *p2 = &sw_flex_bproj[v2];
			const byte o0 = p0->outcode, o1 = p1->outcode, o2 = p2->outcode;
			const byte o_all = o0 & o1 & o2;
			if (o_all != 0)
			{
				if (o_all & 16) ++sw_stats.bench_flex_tris_behind;
				else ++sw_stats.bench_flex_tris_bbox;
				continue;
			}
			const byte o_any = o0 | o1 | o2;
			if ((o_any & 16) == 0)
			{
				const float area2 = (p1->x - p0->x) * (p2->y - p0->y) -
					(p2->x - p0->x) * (p1->y - p0->y);
				if (wind_enabled && area2 <= 0.0f)
				{
					++sw_stats.bench_flex_tris_wind;
					continue;
				}
				sw_bench_tri_category = 1;
				++sw_stats.bench_flex_tris;
				if (mesh_opaque)
				{
					const int x0 = p0->ix, x1 = p1->ix, x2 = p2->ix;
					const int min_x = min(x0, min(x1, x2));
					const int max_x = max(x0, max(x1, x2));
					const int mw = max_x - min_x;
					const int y0 = p0->iy, y1 = p1->iy, y2 = p2->iy;
					const int min_y = min(y0, min(y1, y2));
					const int max_y = max(y0, max(y1, y2));
					const int mh = max_y - min_y;
					if (mw >= 1 && mw <= SW_FLEX_MASK_MAX && mh >= 1 && mh <= SW_FLEX_MASK_MAX &&
						flex_mask_opaque_fast(p0, p1, p2, rt, v0, v1, v2, skin, o_any == 0, mesh_clut))
					{
						++sw_stats.bench_flex_tris_fast;
					}
					else if (affine_on)
					{
						const float i0 = fullbright ? 1.0f : intensities[v0];
						const float i1 = fullbright ? 1.0f : intensities[v1];
						const float i2 = fullbright ? 1.0f : intensities[v2];
						const float i_min = min(i0, min(i1, i2));
						const float i_max = max(i0, max(i1, i2));
						if (!sw_clut_frame && (i_max - i_min) < 0.45f)
						{
							span_raster_flex_flat_affine(p0, p1, p2, rt->st, area2, skin);
						}
						else
						{
							span_raster_flex_opaque_affine(p0, p1, p2, rt->st, i0, i1, i2, area2, skin);
						}
						++sw_stats.bench_flex_tris_fast;
					}
					else
					{
						flex_screen_vertex_t corners[3];
						const sw_flex_bproj_t *ps[3] = { p0, p1, p2 };
						const int vis[3] = { v0, v1, v2 };
						for (int corner = 0; corner < 3; ++corner)
						{
							const float w = ps[corner]->inverse_z;
							corners[corner].x = ps[corner]->x;
							corners[corner].y = ps[corner]->y;
							corners[corner].inverse_z = w;
							corners[corner].s_over_z = rt->st[corner][0] * skin_fw * w;
							corners[corner].t_over_z = rt->st[corner][1] * skin_fh * w;
							corners[corner].red_over_z = sw_flex_vcolor[vis[corner]][0] * w;
							corners[corner].green_over_z = sw_flex_vcolor[vis[corner]][1] * w;
							corners[corner].blue_over_z = sw_flex_vcolor[vis[corner]][2] * w;
							corners[corner].alpha_over_z = 1.0f;
							if (mesh_clut)
								corners[corner].intensity_over_z = (fullbright ? 1.0f : intensities[vis[corner]]) * w;
						}
						span_raster_flex_opaque(corners[0], corners[1], corners[2], skin);
						++sw_stats.bench_flex_tris_fast;
					}
				}
				else
				{
					flex_screen_vertex_t corners[3];
					const sw_flex_bproj_t *ps[3] = { p0, p1, p2 };
					const int vis[3] = { v0, v1, v2 };
					for (int corner = 0; corner < 3; ++corner)
					{
						const float w = ps[corner]->inverse_z;
						const float intensity = use_color || fullbright ? 1.0f : intensities[vis[corner]];
						corners[corner].x = ps[corner]->x;
						corners[corner].y = ps[corner]->y;
						corners[corner].inverse_z = w;
						corners[corner].s_over_z = rt->st[corner][0] * skin_fw * w;
						corners[corner].t_over_z = rt->st[corner][1] * skin_fh * w;
						corners[corner].red_over_z = (use_color ? node_color[0] : base_light[0] * intensity) * w;
						corners[corner].green_over_z = (use_color ? node_color[1] : base_light[1] * intensity) * w;
						corners[corner].blue_over_z = (use_color ? node_color[2] : base_light[2] * intensity) * w;
						corners[corner].alpha_over_z = node_color[3] * w;
					}
					dispatch_flex_screen_triangle(corners[0], corners[1], corners[2], skin, opaque_depth, additive);
					++sw_stats.bench_flex_tris_fast;
				}
				sw_bench_tri_category = 0;
				continue;
			}
			// Straddles near plane: general 3D clip path.
			vec3_t points[3];
			float uv[3][2];
			float colors[3][4];
			const int vis[3] = { v0, v1, v2 };
			for (int corner = 0; corner < 3; ++corner)
			{
				const int vertex = vis[corner];
				uv[corner][0] = rt->st[corner][0];
				uv[corner][1] = rt->st[corner][1];
				const float intensity = use_color || fullbright ? 1.0f : intensities[vertex];
				colors[corner][0] = use_color ? node_color[0] : base_light[0] * intensity;
				colors[corner][1] = use_color ? node_color[1] : base_light[1] * intensity;
				colors[corner][2] = use_color ? node_color[2] : base_light[2] * intensity;
				colors[corner][3] = node_color[3];
				entity_transform_basis(entity->origin, cr, sr, cp, sp, cy, sy, lerped[vertex], points[corner]);
			}
			sw_bench_tri_category = 1;
			++sw_stats.bench_flex_tris;
			++sw_stats.bench_flex_tris_clip;
			draw_flex_triangle(points, uv, colors, skin, opaque_depth, additive);
			sw_bench_tri_category = 0;
		}
	}
	++sw_stats.flex_entities;
	sw_stats.bench_us_flex_tris += (unsigned long long)(uclock() - tris_start);
	if (shadow_pass) ++sw_stats.flex_shadow_entities;
}

void SW_RasterEntities(const refdef_t *fd)
{
	for (int pass = 0; pass < 2; ++pass)
	{
		const int count = pass == 0 ? fd->num_entities : fd->num_alpha_entities;
		entity_t **entities = pass == 0 ? fd->entities : fd->alpha_entities;
		for (int i = 0; i < count; ++i)
		{
			const entity_t *entity = entities != NULL ? entities[i] : NULL;
			if (entity == NULL)
				continue;
			if (entity->flags & RF_NODRAW)
				continue;
			const sw_model_t *model = entity->model != NULL ? *entity->model : NULL;
			if (model == NULL || model->kind == SW_MODEL_SPRITE)
			{
				// Dispatch on spriteType like R_DrawSpriteModel in production GL.
				switch (entity->spriteType)
				{
				case SPRITE_DYNAMIC:
				{
					const uclock_t tmark = uclock();
					const unsigned pixels_before = sw_stats.bench_pixels_flex;
					const unsigned spans_before = sw_stats.bench_flex_spans;
					const unsigned blocks_before = sw_stats.bench_flex_blocks;
					draw_dynamic_sprite(entity, model);
					sw_stats.bench_us_ent_dynamic += (unsigned long long)(uclock() - tmark);
					sw_stats.bench_pixels_dynamic += sw_stats.bench_pixels_flex - pixels_before;
					sw_stats.bench_spans_dynamic += sw_stats.bench_flex_spans - spans_before;
					sw_stats.bench_blocks_dynamic += sw_stats.bench_flex_blocks - blocks_before;
					++sw_stats.bench_model_dynamic;
					break;
				}
				case SPRITE_VARIABLE:
				{
					const uclock_t tmark = uclock();
					draw_variable_sprite(entity, model);
					sw_stats.bench_us_ent_variable += (unsigned long long)(uclock() - tmark);
					++sw_stats.bench_model_variable;
					break;
				}
				case SPRITE_LINE:
				{
					const uclock_t tmark = uclock();
					draw_line_sprite(entity, model);
					sw_stats.bench_us_ent_line += (unsigned long long)(uclock() - tmark);
					++sw_stats.bench_model_line;
					break;
				}
				default:
					if (model != NULL)
					{
						const uclock_t tmark = uclock();
						draw_sprite_entity(entity, model);
						sw_stats.bench_us_ent_sprite += (unsigned long long)(uclock() - tmark);
						++sw_stats.bench_model_sprite;
					}
					break;
				}
				continue;
			}
			if (model->kind == SW_MODEL_FLEX)
			{
				const uclock_t tmark = uclock();
				SW_RasterFlexEntity(entity, model,
					(entity->flags & (RF_FULLBRIGHT | RF_TRANSLUCENT | RF_ALPHA_TEXTURE)) ==
					(RF_FULLBRIGHT | RF_TRANSLUCENT | RF_ALPHA_TEXTURE));
				sw_stats.bench_us_ent_flex += (unsigned long long)(uclock() - tmark);
				++sw_stats.bench_model_flex;
			}
			else if ((model->kind == SW_MODEL_INLINE || model->kind == SW_MODEL_BSP) && model->bsp != NULL)
			{
				const uclock_t tmark = uclock();
				// Whole-model frustum reject via the submodel's bounding sphere.
				// Rotation-safe and pixel-exact: every face lies inside the sphere, so
				// a sphere fully outside a view-frustum half-space contains no face.
				vec3_t center_local;
				VectorAdd(model->mins, model->maxs, center_local);
				VectorScale(center_local, 0.5f, center_local);
				vec3_t extents;
				VectorSubtract(model->maxs, model->mins, extents);
				VectorScale(extents, 0.5f, extents);
				const float radius = (float)sqrt(dot3(extents, extents));
				vec3_t center_world;
				VectorAdd(entity->origin, center_local, center_world);
				const sw_vertex_t vc = world_to_view(center_world, 0.0f, 0.0f);
				const float rx = sw_refdef.width * 0.5f / projection_x;
				const float ry = sw_refdef.height * 0.5f / projection_y;
				const float nx = (float)sqrt(1.0f + rx * rx);
				const float ny = (float)sqrt(1.0f + ry * ry);
				const float margin = radius + 0.01f;
				if (vc.z < SW_NEAR_CLIP - radius ||
					vc.x + vc.z * rx < -nx * margin || vc.z * rx - vc.x < -nx * margin ||
					vc.y + vc.z * ry < -ny * margin || vc.z * ry - vc.y < -ny * margin)
				{
					++sw_stats.bench_brush_culled;
				}
				else
				{
					sw_brush_span_active = true;
					// GL-equivalent backface cull: BSP planes are single-sided, and GL
					// renders bmodels with face culling enabled. Translate the plane into
					// world space by the entity origin (the soft rasterizer never rotates
					// bmodels) and skip faces whose back side faces the viewer.
					for (int face = 0; face < model->num_faces; ++face)
					{
						const dface_t *face_ptr = &model->bsp->faces[model->first_face + face];
						const int tix = LittleShort(face_ptr->texinfo);
						if (tix >= 0 && tix < model->bsp->num_texinfo)
						{
							const int tflags = LittleLong(model->bsp->texinfo[tix].flags);
							if (tflags & (SURF_TRANS33 | SURF_TRANS66 | SURF_ALPHA_TEXTURE | SURF_WARP | SURF_UNDULATE))
							{
								draw_face(model->bsp, model->first_face + face, entity->origin, entity->frame);
								continue;
							}
						}
						const dplane_t *plane = &model->bsp->planes[little_ushort(face_ptr->planenum)];
						float nx = LittleFloat(plane->normal[0]);
						float ny = LittleFloat(plane->normal[1]);
						float nz = LittleFloat(plane->normal[2]);
						float pdist = LittleFloat(plane->dist);
						if (LittleShort(face_ptr->side))
						{
							nx = -nx; ny = -ny; nz = -nz; pdist = -pdist;
						}
						const float pos = nx * (sw_refdef.vieworg[0] - entity->origin[0]) +
							ny * (sw_refdef.vieworg[1] - entity->origin[1]) +
							nz * (sw_refdef.vieworg[2] - entity->origin[2]) - pdist;
						if (pos < -0.01f)
							continue;
						draw_face(model->bsp, model->first_face + face, entity->origin, entity->frame);
					}
					sw_brush_span_active = false;
				}
				sw_stats.bench_us_ent_brush += (unsigned long long)(uclock() - tmark);
				sw_stats.bench_brush_faces += (unsigned)model->num_faces;
				++sw_stats.brush_entities;
			}
		}
	}
}

// S/T windows for the 62 particle atlas cells, mirroring the production GL1 table
// so synthetic and real particle.m32 data map identically.
static const float sw_particle_st[NUM_PARTICLE_TYPES][4] =
{
	{ 0.00390625f, 0.00390625f, 0.02734375f, 0.02734375f },
	{ 0.03515625f, 0.00390625f, 0.05859375f, 0.02734375f },
	{ 0.06640625f, 0.00390625f, 0.08984375f, 0.02734375f },
	{ 0.09765625f, 0.00390625f, 0.12109375f, 0.02734375f },
	{ 0.00390625f, 0.03515625f, 0.02734375f, 0.05859375f },
	{ 0.03515625f, 0.03515625f, 0.05859375f, 0.05859375f },
	{ 0.06640625f, 0.03515625f, 0.08984375f, 0.05859375f },
	{ 0.09765625f, 0.03515625f, 0.12109375f, 0.05859375f },
	{ 0.00390625f, 0.06640625f, 0.02734375f, 0.08984375f },
	{ 0.03515625f, 0.06640625f, 0.05859375f, 0.08984375f },
	{ 0.06640625f, 0.06640625f, 0.08984375f, 0.08984375f },
	{ 0.09765625f, 0.06640625f, 0.12109375f, 0.08984375f },
	{ 0.00390625f, 0.09765625f, 0.02734375f, 0.12109375f },
	{ 0.03515625f, 0.09765625f, 0.05859375f, 0.12109375f },
	{ 0.06640625f, 0.09765625f, 0.08984375f, 0.12109375f },
	{ 0.09765625f, 0.09765625f, 0.12109375f, 0.12109375f },
	{ 0.12890625f, 0.00390625f, 0.18359375f, 0.05859375f },
	{ 0.19140625f, 0.00390625f, 0.24609375f, 0.05859375f },
	{ 0.12890625f, 0.06640625f, 0.18359375f, 0.12109375f },
	{ 0.19140625f, 0.06640625f, 0.24609375f, 0.12109375f },
	{ 0.00390625f, 0.12890625f, 0.12109375f, 0.24609375f },
	{ 0.12890625f, 0.12890625f, 0.24609375f, 0.24609375f },
	{ 0.25390625f, 0.00390625f, 0.37109375f, 0.12109375f },
	{ 0.37890625f, 0.00390625f, 0.49609375f, 0.12109375f },
	{ 0.25390625f, 0.12890625f, 0.37109375f, 0.24609375f },
	{ 0.37890625f, 0.12890625f, 0.49609375f, 0.24609375f },
	{ 0.00390625f, 0.25390625f, 0.24609375f, 0.49609375f },
	{ 0.25390625f, 0.25390625f, 0.49609375f, 0.49609375f },
	{ 0.50390625f, 0.00390625f, 0.74609375f, 0.24609375f },
	{ 0.75390625f, 0.00390625f, 0.99609375f, 0.24609375f },
	{ 0.50390625f, 0.25390625f, 0.74609375f, 0.49609375f },
	{ 0.75390625f, 0.25390625f, 0.87109375f, 0.37109375f },
	{ 0.87890625f, 0.25390625f, 0.99609375f, 0.37109375f },
	{ 0.75390625f, 0.37890625f, 0.87109375f, 0.49609375f },
	{ 0.87890625f, 0.37890625f, 0.99609375f, 0.49609375f },
	{ 0.00390625f, 0.50390625f, 0.24609375f, 0.74609375f },
	{ 0.00390625f, 0.50390625f, 0.24609375f, 0.74609375f },
	{ 0.25390625f, 0.50390625f, 0.37109375f, 0.62109375f },
	{ 0.37890625f, 0.50390625f, 0.43359375f, 0.55859375f },
	{ 0.44140625f, 0.50390625f, 0.49609375f, 0.55859375f },
	{ 0.37890625f, 0.56640625f, 0.43359375f, 0.62109375f },
	{ 0.44140625f, 0.56640625f, 0.49609375f, 0.62109375f },
	{ 0.25390625f, 0.62890625f, 0.30859375f, 0.68359375f },
	{ 0.31640625f, 0.62890625f, 0.37109375f, 0.68359375f },
	{ 0.25390625f, 0.69140625f, 0.30859375f, 0.74609375f },
	{ 0.31640625f, 0.69140625f, 0.37109375f, 0.74609375f },
	{ 0.37890625f, 0.62890625f, 0.43359375f, 0.68359375f },
	{ 0.44140625f, 0.62890625f, 0.49609375f, 0.68359375f },
	{ 0.37890625f, 0.69140625f, 0.43359375f, 0.74609375f },
	{ 0.44140625f, 0.69140625f, 0.49609375f, 0.74609375f },
	{ 0.00390625f, 0.75390625f, 0.24609375f, 0.99609375f },
	{ 0.25390625f, 0.75390625f, 0.49609375f, 0.99609375f },
	{ 0.50390625f, 0.50390625f, 0.62109375f, 0.62109375f },
	{ 0.62890625f, 0.50390625f, 0.74609375f, 0.62109375f },
	{ 0.50390625f, 0.62890625f, 0.62109375f, 0.74609375f },
	{ 0.62890625f, 0.62890625f, 0.74609375f, 0.74609375f },
	{ 0.75390625f, 0.50390625f, 0.99609375f, 0.74609375f },
	{ 0.50390625f, 0.75390625f, 0.74609375f, 0.99609375f },
	{ 0.75390625f, 0.75390625f, 0.87109375f, 0.87109375f },
	{ 0.87890625f, 0.75390625f, 0.99609375f, 0.87109375f },
	{ 0.75390625f, 0.87890625f, 0.87109375f, 0.99609375f },
	{ 0.87890625f, 0.87890625f, 0.99609375f, 0.99609375f }
};

static sw_image_t *sw_particle_tex;
static sw_image_t *sw_aparticle_tex;

void SW_ParticleTexturesInit(void)
{
	sw_particle_tex = SW_FindImage("pics/misc/particle.m32", SW_IMAGE_PIC);
	if (sw_particle_tex == NULL)
		sw_particle_tex = SW_FindImage("pics/misc/particle.m8", SW_IMAGE_PIC);
	sw_aparticle_tex = SW_FindImage("pics/misc/aparticle.m8", SW_IMAGE_PIC);
	if (sw_aparticle_tex == NULL)
		sw_aparticle_tex = sw_particle_tex;
}

void SW_ParticleTexturesShutdown(void)
{
	sw_particle_tex = NULL;
	sw_aparticle_tex = NULL;
}

static uint16_t particle_atlas_sample(const sw_image_t *image, const byte type_index, const float u, const float v)
{
	if (image == NULL)
		return SW_RGB565(255, 255, 255);
	const float *st = sw_particle_st[type_index];
	const float s = st[0] + (st[2] - st[0]) * u;
	const float t = st[1] + (st[3] - st[1]) * v;
	const int ix = ClampI((int)(s * image->width), 0, image->width - 1);
	const int iy = ClampI((int)(t * image->height), 0, image->height - 1);
	return image->pixels[iy * image->width + ix];
}

// ---------------------------------------------------------------------------
// E14 particle stamps (census #88: 1.33M textured px + 417K point px per
// 64-frame combat run, 0 additive px). draw_particle paid SW_PutPixel per px
// plus, in the quad path, two float lerps + clamps + an atlas index per px.
// Stamps bake exactly what is static: point-disc row extents (int predicate)
// and the (type x radius x image) sampled-texel grid (built with the very
// same float expressions, so bit-identical). The modulate() float chain and
// the z-guard stay per px; the additive class folds to dr + sr*255/255 ==
// dr + sr, the blend classes reuse the swept (m*0x8081)>>23 == m/255
// identity (m <= 248*255 from the 565 masks). Debug flags keep the original
// per-pixel walk.
#define SW_PP_RADIUS_MAX 16
static byte sw_pp_extent[SW_PP_RADIUS_MAX + 1][SW_PP_RADIUS_MAX + 1]; // [r][py] -> xmax
static qboolean sw_pp_extent_built;

#define SW_PT_SLOTS 512
#define SW_PT_DIM (2 * SW_PP_RADIUS_MAX)
static uint16_t sw_pt_data[SW_PT_SLOTS][SW_PT_DIM * SW_PT_DIM];
static byte sw_pt_rowcount[SW_PT_SLOTS][SW_PT_DIM]; // nonzero-source texels per row (qa!=0 px)
static int sw_pt_map[256][SW_PP_RADIUS_MAX - 1]; // [type][radius-2] -> slot, -1 unfilled, -2 bypass
static const sw_image_t *sw_pt_slot_image[SW_PT_SLOTS];
static unsigned sw_pt_next;
static qboolean sw_pt_map_built;

static void sw_pp_build_extents(void)
{
	sw_pp_extent_built = true;
	for (int r = 1; r <= SW_PP_RADIUS_MAX; ++r)
		for (int py = 0; py <= SW_PP_RADIUS_MAX; ++py)
		{
			int xmax = 0;
			for (int px = 0; px <= r; ++px)
				if (px * px + py * py <= r * r)
					xmax = px;
			sw_pp_extent[r][py] = (byte)xmax;
		}
}

static const uint16_t *sw_pt_lookup(const sw_image_t *image, const byte type_index, const int radius)
{
	if (!sw_pt_map_built)
	{
		sw_pt_map_built = true;
		memset(sw_pt_map, 0xFF, sizeof(sw_pt_map));
	}
	int slot = sw_pt_map[type_index][radius - 2];
	if (slot == -2)
		return NULL;
	if (slot >= 0)
	{
		if (sw_pt_slot_image[slot] == image)
			return sw_pt_data[slot];
		sw_pt_map[type_index][radius - 2] = -2; // image churn on one key: never restamp
		return NULL;
	}
	if (sw_pt_next >= SW_PT_SLOTS)
	{
		sw_pt_map[type_index][radius - 2] = -2;
		return NULL;
	}
	slot = (int)sw_pt_next++;
	sw_pt_map[type_index][radius - 2] = slot;
	sw_pt_slot_image[slot] = image;
	uint16_t *out = sw_pt_data[slot];
	for (int py = -radius; py < radius; ++py)
	{
		unsigned nonzero = 0;
		for (int px = -radius; px < radius; ++px)
		{
			const uint16_t texel = particle_atlas_sample(image, type_index, (float)(px + radius) / (radius * 2),
				(float)(py + radius) / (radius * 2));
			*out++ = texel;
			nonzero += (texel != 0);
		}
		sw_pt_rowcount[slot][py + radius] = (byte)nonzero;
	}
	return sw_pt_data[slot];
}
static const byte *sw_pt_rowcount_of(const uint16_t *stamp, const int radius)
{
	return sw_pt_rowcount[(int)(((uintptr_t)stamp - (uintptr_t)sw_pt_data) / sizeof(sw_pt_data[0]))] + radius;
}

// Branchless exact RGB565 additive saturation: adds (rb_add = (r5<<11)|b5,
// g_add = g6<<5) onto dst pixel without channel unpack/clamp branches.
static inline uint16_t sw_rgb565_add_sat(const uint16_t dst, const uint32_t rb_add, const uint32_t g_add)
{
	uint32_t s_rb = ((uint32_t)dst & 0xF81Fu) + rb_add;
	const uint32_t ovf_rb = s_rb & 0x10020u;
	s_rb = (s_rb | (ovf_rb - (ovf_rb >> 5))) & 0xF81Fu;
	uint32_t s_g = ((uint32_t)dst & 0x07E0u) + g_add;
	const uint32_t ovf_g = s_g & 0x0800u;
	s_g = (s_g | (ovf_g - (ovf_g >> 6))) & 0x07E0u;
	return (uint16_t)(s_rb | s_g);
}

typedef struct sw_pt_ctx_s {
	uint16_t *dst;          /*  0 */
	const uint32_t *zbr;    /*  4 */
	const uint16_t *srow;   /*  8 */
	uint32_t key;           /* 12 */
	int count;              /* 16 */
	const uint16_t *rhi;    /* 20 */
	const uint16_t *gmid;   /* 24 */
	const byte *blut;       /* 28 */
	int rows;               /* 32 */
	int fb_adv;             /* 36 */
	int zb_adv;             /* 40 */
	int s_adv;              /* 44 */
} sw_pt_ctx_t;

typedef char sw_pt_ctx_size_check[sizeof(sw_pt_ctx_t) == 48 ? 1 : -1];
sw_pt_ctx_t sw_pt_ctx;
uint16_t sw_pt_lut[256]; // [0..31]=sr, [32..95]=sg, [96..127]=sb, [128..159]=dr, [160..223]=dg, [224..255]=db
extern void sw_pt_blend_stamp_pmmx(void);

__asm__(
	".intel_syntax noprefix\n"
	".p2align 4\n"
	".globl _sw_pt_blend_stamp_pmmx\n"
	"_sw_pt_blend_stamp_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"sub esp, 16\n"
	"mov edi, DWORD PTR [_sw_pt_ctx+0]\n"
	"mov esi, DWORD PTR [_sw_pt_ctx+4]\n"
	"mov ebx, DWORD PTR [_sw_pt_ctx+8]\n"
	"mov ebp, DWORD PTR [_sw_pt_ctx+12]\n"
	"sw_ptb_row_start:\n"
	"mov eax, DWORD PTR [_sw_pt_ctx+16]\n"
	"mov DWORD PTR [esp+12], eax\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja sw_ptb_rej_enter\n"
	"sw_ptb_px1:\n"
	"movzx edx, WORD PTR [ebx]\n"
	"test edx, edx\n"
	"jz sw_ptb_step1\n"
	"movzx ecx, WORD PTR [edi]\n"
	"mov DWORD PTR [esp+0], edx\n"
	"mov DWORD PTR [esp+4], ecx\n"
	"mov eax, edx\n"
	"shr eax, 11\n"
	"movzx eax, WORD PTR [_sw_pt_lut+eax*2]\n"
	"shr ecx, 11\n"
	"movzx edx, WORD PTR [_sw_pt_lut+256+ecx*2]\n"
	"add eax, edx\n"
	"mov edx, eax\n"
	"shr edx, 8\n"
	"add eax, edx\n"
	"shr eax, 8\n"
	"shl eax, 11\n"
	"mov DWORD PTR [esp+8], eax\n"
	"mov edx, DWORD PTR [esp+0]\n"
	"shr edx, 5\n"
	"and edx, 63\n"
	"movzx eax, WORD PTR [_sw_pt_lut+64+edx*2]\n"
	"mov ecx, DWORD PTR [esp+4]\n"
	"shr ecx, 5\n"
	"and ecx, 63\n"
	"movzx edx, WORD PTR [_sw_pt_lut+320+ecx*2]\n"
	"add eax, edx\n"
	"mov edx, eax\n"
	"shr edx, 8\n"
	"add eax, edx\n"
	"shr eax, 8\n"
	"shl eax, 5\n"
	"or DWORD PTR [esp+8], eax\n"
	"mov edx, DWORD PTR [esp+0]\n"
	"and edx, 31\n"
	"movzx eax, WORD PTR [_sw_pt_lut+192+edx*2]\n"
	"mov ecx, DWORD PTR [esp+4]\n"
	"and ecx, 31\n"
	"movzx edx, WORD PTR [_sw_pt_lut+448+ecx*2]\n"
	"add eax, edx\n"
	"mov edx, eax\n"
	"shr edx, 8\n"
	"add eax, edx\n"
	"shr eax, 8\n"
	"or eax, DWORD PTR [esp+8]\n"
	"mov WORD PTR [edi], ax\n"
	"sw_ptb_step1:\n"
	"add ebx, 2\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [esp+12]\n"
	"jz sw_ptb_row_done\n"
	"cmp DWORD PTR [esi], ebp\n"
	"jbe sw_ptb_px1\n"
	"sw_ptb_rej_enter:\n"
	"mov ecx, DWORD PTR [esp+12]\n"
	"sw_ptb_rej4:\n"
	"cmp ecx, 4\n"
	"jl sw_ptb_rej1\n"
	"cmp DWORD PTR [esi+0], ebp\n"
	"jbe sw_ptb_to_px1\n"
	"cmp DWORD PTR [esi+4], ebp\n"
	"jbe sw_ptb_to_px1_1\n"
	"cmp DWORD PTR [esi+8], ebp\n"
	"jbe sw_ptb_to_px1_2\n"
	"cmp DWORD PTR [esi+12], ebp\n"
	"jbe sw_ptb_to_px1_3\n"
	"add ebx, 8\n"
	"add edi, 8\n"
	"add esi, 16\n"
	"sub ecx, 4\n"
	"jnz sw_ptb_rej4\n"
	"jmp sw_ptb_row_done\n"
	"sw_ptb_to_px1_3:\n"
	"add ebx, 6\n"
	"add edi, 6\n"
	"add esi, 12\n"
	"sub ecx, 3\n"
	"mov DWORD PTR [esp+12], ecx\n"
	"jmp sw_ptb_px1\n"
	"sw_ptb_to_px1_2:\n"
	"add ebx, 4\n"
	"add edi, 4\n"
	"add esi, 8\n"
	"sub ecx, 2\n"
	"mov DWORD PTR [esp+12], ecx\n"
	"jmp sw_ptb_px1\n"
	"sw_ptb_to_px1_1:\n"
	"add ebx, 2\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec ecx\n"
	"sw_ptb_to_px1:\n"
	"mov DWORD PTR [esp+12], ecx\n"
	"jmp sw_ptb_px1\n"
	"sw_ptb_rej1:\n"
	"cmp DWORD PTR [esi], ebp\n"
	"jbe sw_ptb_to_px1\n"
	"add ebx, 2\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec ecx\n"
	"jnz sw_ptb_rej1\n"
	"sw_ptb_row_done:\n"
	"dec DWORD PTR [_sw_pt_ctx+32]\n"
	"jz sw_ptb_done\n"
	"add edi, DWORD PTR [_sw_pt_ctx+36]\n"
	"add esi, DWORD PTR [_sw_pt_ctx+40]\n"
	"add ebx, DWORD PTR [_sw_pt_ctx+44]\n"
	"jmp sw_ptb_row_start\n"
	"sw_ptb_done:\n"
	"add esp, 16\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	"\n"
	".p2align 4\n"
	".globl _sw_pt_add_stamp_pmmx\n"
	"_sw_pt_add_stamp_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"sub esp, 4\n"
	"mov edi, DWORD PTR [_sw_pt_ctx+0]\n"
	"mov esi, DWORD PTR [_sw_pt_ctx+4]\n"
	"mov ebx, DWORD PTR [_sw_pt_ctx+8]\n"
	"mov ebp, DWORD PTR [_sw_pt_ctx+12]\n"
	"sw_pta_row_start:\n"
	"mov eax, DWORD PTR [_sw_pt_ctx+16]\n"
	"mov DWORD PTR [esp+0], eax\n"
	"cmp DWORD PTR [esi], ebp\n"
	"ja sw_pta_rej_enter\n"
	"sw_pta_px1:\n"
	"movzx edx, WORD PTR [ebx]\n"
	"test edx, edx\n"
	"jz sw_pta_step1\n"
	"mov eax, edx\n"
	"shr eax, 11\n"
	"mov ecx, DWORD PTR [_sw_pt_ctx+20]\n"
	"movzx ecx, WORD PTR [ecx+eax*2]\n"
	"mov eax, edx\n"
	"shr eax, 5\n"
	"and eax, 63\n"
	"push edx\n"
	"mov edx, DWORD PTR [_sw_pt_ctx+24]\n"
	"movzx eax, WORD PTR [edx+eax*2]\n"
	"shl eax, 16\n"
	"or ecx, eax\n"
	"pop edx\n"
	"and edx, 31\n"
	"mov eax, DWORD PTR [_sw_pt_ctx+28]\n"
	"movzx eax, BYTE PTR [eax+edx]\n"
	"or ecx, eax\n"
	"test ecx, ecx\n"
	"jz sw_pta_step1\n"
	"movzx eax, WORD PTR [edi]\n"
	"mov eax, DWORD PTR [_sw_rgb565_unpack+eax*4]\n"
	"add eax, ecx\n"
	"mov edx, eax\n"
	"and edx, 0x08010020\n"
	"jz sw_pta_nosat\n"
	"mov ecx, edx\n"
	"shr ecx, 5\n"
	"sub edx, ecx\n"
	"shr ecx, 1\n"
	"or edx, ecx\n"
	"or eax, edx\n"
	"and eax, 0x07e0f81f\n"
	"sw_pta_nosat:\n"
	"mov edx, eax\n"
	"shr edx, 16\n"
	"or eax, edx\n"
	"mov WORD PTR [edi], ax\n"
	"sw_pta_step1:\n"
	"add ebx, 2\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [esp+0]\n"
	"jz sw_pta_row_done\n"
	"cmp DWORD PTR [esi], ebp\n"
	"jbe sw_pta_px1\n"
	"sw_pta_rej_enter:\n"
	"mov ecx, DWORD PTR [esp+0]\n"
	"sw_pta_rej4:\n"
	"cmp ecx, 4\n"
	"jl sw_pta_rej1\n"
	"cmp DWORD PTR [esi+0], ebp\n"
	"jbe sw_pta_to_px1\n"
	"cmp DWORD PTR [esi+4], ebp\n"
	"jbe sw_pta_to_px1_1\n"
	"cmp DWORD PTR [esi+8], ebp\n"
	"jbe sw_pta_to_px1_2\n"
	"cmp DWORD PTR [esi+12], ebp\n"
	"jbe sw_pta_to_px1_3\n"
	"add ebx, 8\n"
	"add edi, 8\n"
	"add esi, 16\n"
	"sub ecx, 4\n"
	"jnz sw_pta_rej4\n"
	"jmp sw_pta_row_done\n"
	"sw_pta_to_px1_3:\n"
	"add ebx, 6\n"
	"add edi, 6\n"
	"add esi, 12\n"
	"sub ecx, 3\n"
	"mov DWORD PTR [esp+0], ecx\n"
	"jmp sw_pta_px1\n"
	"sw_pta_to_px1_2:\n"
	"add ebx, 4\n"
	"add edi, 4\n"
	"add esi, 8\n"
	"sub ecx, 2\n"
	"mov DWORD PTR [esp+0], ecx\n"
	"jmp sw_pta_px1\n"
	"sw_pta_to_px1_1:\n"
	"add ebx, 2\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec ecx\n"
	"sw_pta_to_px1:\n"
	"mov DWORD PTR [esp+0], ecx\n"
	"jmp sw_pta_px1\n"
	"sw_pta_rej1:\n"
	"cmp DWORD PTR [esi], ebp\n"
	"jbe sw_pta_to_px1\n"
	"add ebx, 2\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec ecx\n"
	"jnz sw_pta_rej1\n"
	"sw_pta_row_done:\n"
	"dec DWORD PTR [_sw_pt_ctx+32]\n"
	"jz sw_pta_done\n"
	"add edi, DWORD PTR [_sw_pt_ctx+36]\n"
	"add esi, DWORD PTR [_sw_pt_ctx+40]\n"
	"add ebx, DWORD PTR [_sw_pt_ctx+44]\n"
	"jmp sw_pta_row_start\n"
	"sw_pta_done:\n"
	"add esp, 4\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".att_syntax prefix\n");

extern void sw_pt_add_stamp_pmmx(void);
static int sw_pt_lut_cr = -1, sw_pt_lut_cg = -1, sw_pt_lut_cb = -1;
static unsigned sw_pt_lut_aw = 0xFFFFFFFFu;

static void draw_particle(const particle_t *particle, const qboolean additive)
{
	// Inline single-divide projection (avoids world_to_view + project + 2nd 1/z).
	const float dx = particle->origin[0] - sw_refdef.vieworg[0];
	const float dy = particle->origin[1] - sw_refdef.vieworg[1];
	const float dz = particle->origin[2] - sw_refdef.vieworg[2];
	const float view_z = dx * view_forward[0] + dy * view_forward[1] + dz * view_forward[2];
	if (view_z < SW_NEAR_CLIP)
		return;
	const float depth = 1.0f / view_z;
	const float vx = dx * view_right[0] + dy * view_right[1] + dz * view_right[2];
	const float vy = dx * view_up[0] + dy * view_up[1] + dz * view_up[2];
	const float fx = sw_refdef.x + sw_refdef.width * 0.5f + vx * projection_x * depth;
	const float fy = sw_refdef.y + sw_refdef.height * 0.5f - vy * projection_y * depth;
	if (!isfinite(fx) || !isfinite(fy) || fx < -1024.0f || fx > (float)(sw_width + 1024) ||
		fy < -1024.0f || fy > (float)(sw_height + 1024))
		return;
	const int x = (int)fx;
	const int y = (int)fy;
	const float projected_radius = max(1.0f, particle->scale) * projection_y * depth;
	if (!isfinite(projected_radius))
		return;
	const int radius = ClampI((int)min(projected_radius, 16.0f), 1, 16);
	if (x + radius < 0 || x - radius >= sw_width || y + radius < 0 || y - radius >= sw_height)
	{
		++sw_stats.particles;
		return;
	}
	if (sw_dbg_tag_x >= 0 && sw_dbg_tag_x >= x - radius && sw_dbg_tag_x <= x + radius &&
		sw_dbg_tag_y >= y - radius && sw_dbg_tag_y <= y + radius)
		sw_ri.Con_Printf(PRINT_ALL, "tagxy particle bf=%u at=%d,%d r=%d add=%d type=%d iz=%g\n",
			sw_stats.bench_frames, x, y, radius, (int)additive, (int)(particle->type & PFL_FLAG_MASK), depth);
	const byte type_index = (byte)(particle->type & PFL_FLAG_MASK);
	const sw_image_t *image = additive ? sw_aparticle_tex : sw_particle_tex;
	paletteRGBA_t color = particle->color;
	if ((particle->type & PFL_LM_COLOR) && sw_world_model != NULL)
	{
		float light[3];
		if (sample_bsp_light(particle->origin, &light[0], &light[1], &light[2]))
		{
			color.r = (byte)ClampI((int)(color.r * light[0] * 0.5f), 0, 255);
			color.g = (byte)ClampI((int)(color.g * light[1] * 0.5f), 0, 255);
			color.b = (byte)ClampI((int)(color.b * light[2] * 0.5f), 0, 255);
		}
	}
	const qboolean point = (particle->type & PFL_SOFT_MASK) != 0;
	if (additive && color.a != 255)
	{
		const unsigned ca = color.a;
		color.r = (byte)(((unsigned)color.r * ca * 0x8081u) >> 23);
		color.g = (byte)(((unsigned)color.g * ca * 0x8081u) >> 23);
		color.b = (byte)(((unsigned)color.b * ca * 0x8081u) >> 23);
		color.a = 255;
	}
	++sw_stats.bench_part_calls;
	sw_stats.bench_part_lmcolor += ((particle->type & PFL_LM_COLOR) != 0);
	if (point || radius < 2 || image == NULL)
	{
		const uint16_t color565 = SW_RGB565(color.r, color.g, color.b);
		if (sw_dbg_tag_x < 0 && !sw_dbg_zcollide && !sw_dbg_zviz && !sw_dbg_zstrict)
		{
			if (!sw_pp_extent_built)
				sw_pp_build_extents();
			const byte *const ext = sw_pp_extent[radius];
			if (!additive && color.a == 0)
			{
				for (int py = -radius; py <= radius; ++py)
					sw_stats.bench_part_px_point += (unsigned)(2 * ext[py < 0 ? -py : py] + 1);
				++sw_stats.particles;
				return;
			}
			const uint32_t key = (depth > 1e30f) ? 0xFFFFFFFFu : sw_depth_key(depth);
			const int py0 = max(-radius, -y);
			const int py1 = min(radius, sw_height - 1 - y);
			unsigned pt_px = 0;
			for (int py = -radius; py <= radius; ++py)
				pt_px += (unsigned)(2 * ext[py < 0 ? -py : py] + 1);
			sw_stats.bench_part_px_point += pt_px;
			if (additive)
			{
				sw_stats.bench_part_px_add += pt_px;
				const uint32_t add32 = ((uint32_t)color565 | ((uint32_t)color565 << 16)) & 0x07E0F81Fu;
				if (add32 != 0)
				{
					uint16_t *dst = sw_color + (size_t)(y + py0) * (size_t)sw_width + x;
					const uint32_t *zbr = sw_depth + (size_t)(y + py0) * (size_t)sw_width + x;
					for (int py = py0; py <= py1; ++py, dst += sw_width, zbr += sw_width)
					{
						const int xmax = ext[py < 0 ? -py : py];
						const int px0 = max(-xmax, -x);
						const int px1 = min(xmax, sw_width - 1 - x);
						for (int px = px0; px <= px1; ++px)
						{
							if (zbr[px] > key)
								continue;
							const uint32_t d = dst[px];
							uint32_t s = ((d | (d << 16)) & 0x07E0F81Fu) + add32;
							const uint32_t ov = s & 0x08010020u;
							if (ov != 0)
								s = (s | ((ov - (ov >> 5)) | (ov >> 6))) & 0x07E0F81Fu;
							dst[px] = (uint16_t)(s | (s >> 16));
						}
					}
				}
			}
			else if (color.a == 255)
			{
				uint16_t *dst = sw_color + (size_t)(y + py0) * (size_t)sw_width + x;
				const uint32_t *zbr = sw_depth + (size_t)(y + py0) * (size_t)sw_width + x;
				for (int py = py0; py <= py1; ++py, dst += sw_width, zbr += sw_width)
				{
					const int xmax = ext[py < 0 ? -py : py];
					const int px0 = max(-xmax, -x);
					const int px1 = min(xmax, sw_width - 1 - x);
					for (int px = px0; px <= px1; ++px)
						if (zbr[px] <= key)
							dst[px] = color565;
				}
			}
			else
			{
				const unsigned aw = color.a, dw = 255u - color.a;
				const unsigned sr_aw = ((color565 >> 11) & 31u) * aw + 1u;
				const unsigned sg_aw = ((color565 >> 5) & 63u) * aw + 1u;
				const unsigned sb_aw = (color565 & 31u) * aw + 1u;
				uint16_t *dst = sw_color + (size_t)(y + py0) * (size_t)sw_width + x;
				const uint32_t *zbr = sw_depth + (size_t)(y + py0) * (size_t)sw_width + x;
				for (int py = py0; py <= py1; ++py, dst += sw_width, zbr += sw_width)
				{
					const int xmax = ext[py < 0 ? -py : py];
					const int px0 = max(-xmax, -x);
					const int px1 = min(xmax, sw_width - 1 - x);
					for (int px = px0; px <= px1; ++px)
					{
						if (zbr[px] > key)
							continue;
						const uint16_t d = dst[px];
						const unsigned ra = sr_aw + ((d >> 11) & 31u) * dw;
						const unsigned ga = sg_aw + ((d >> 5) & 63u) * dw;
						const unsigned ba = sb_aw + (d & 31u) * dw;
						dst[px] = (uint16_t)((((ra + (ra >> 8)) >> 8) << 11) |
							(((ga + (ga >> 8)) >> 8) << 5) | ((ba + (ba >> 8)) >> 8));
					}
				}
			}
			++sw_stats.particles;
			return;
		}
		for (int py = -radius; py <= radius; ++py)
			for (int px = -radius; px <= radius; ++px)
				if (px * px + py * py <= radius * radius)
				{
					++sw_stats.bench_part_px_point;
					sw_stats.bench_part_px_add += additive;
					SW_PutPixel(x + px, y + py, depth, color565, color.a, false, additive);
				}
		++sw_stats.particles;
		return;
	}
	// Textured quad, screen-aligned like the production GL1 particle pass.
	const uint16_t *stamp = NULL;
	if (sw_dbg_tag_x < 0 && !sw_dbg_zcollide && !sw_dbg_zviz && !sw_dbg_zstrict)
		stamp = sw_pt_lookup(image, type_index, radius);
	if (stamp != NULL)
	{
		if (!sw_flexlut_ready)
			sw_flex_lut_init();
		const uint32_t key = (depth > 1e30f) ? 0xFFFFFFFFu : sw_depth_key(depth);
		const byte quad_alpha_const = color.a;
		if (quad_alpha_const == 0)
		{
			sw_stats.texture_particles += (type_index >= 22 && type_index < 36) ? 2 : 1;
			++sw_stats.particles;
			return;
		}
		const int cr = color.r + (color.r >> 7);
		const int cg = color.g + (color.g >> 7);
		const int cb = color.b + (color.b >> 7);
		const byte *const rlut = sw_flex5lut[cr];
		const byte *const glut = sw_flex6lut[cg];
		const byte *const blut = sw_flex5lut[cb];
		const uint16_t *const rhi = sw_flex5r_hi[cr];
		const uint16_t *const gmid = sw_flex6g_mid[cg];
		const unsigned aw = quad_alpha_const, dw = 255u - quad_alpha_const;
		const byte *const rowcounts = sw_pt_rowcount_of(stamp, radius);
		const int py0 = max(-radius, -y);
		const int py1 = min(radius - 1, sw_height - 1 - y);
		const int px0 = max(-radius, -x);
		const int px1 = min(radius - 1, sw_width - 1 - x);
		if (py0 <= py1 && px0 <= px1)
		{
			const int row_cnt = px1 - px0 + 1;
			const int num_rows = py1 - py0 + 1;
			if (additive)
			{
				const unsigned add_px = (unsigned)(num_rows * 2 * radius);
				sw_stats.bench_part_px_tex += add_px;
				sw_stats.bench_part_px_add += add_px;
				const size_t row_off = (size_t)(y + py0) * (size_t)sw_width + (size_t)(x + px0);
				sw_pt_ctx.dst = sw_color + row_off;
				sw_pt_ctx.zbr = sw_depth + row_off;
				sw_pt_ctx.srow = stamp + (py0 + radius) * (radius * 2) + (px0 + radius);
				sw_pt_ctx.key = key;
				sw_pt_ctx.count = row_cnt;
				sw_pt_ctx.rhi = rhi;
				sw_pt_ctx.gmid = gmid;
				sw_pt_ctx.blut = blut;
				sw_pt_ctx.rows = num_rows;
				sw_pt_ctx.fb_adv = (sw_width - row_cnt) * 2;
				sw_pt_ctx.zb_adv = (sw_width - row_cnt) * 4;
				sw_pt_ctx.s_adv = (radius * 2 - row_cnt) * 2;
				sw_pt_add_stamp_pmmx();
			}
			else if (quad_alpha_const == 255)
			{
				for (int py = py0; py <= py1; ++py)
				{
					sw_stats.bench_part_px_tex += (unsigned)rowcounts[py];
					const int dy = y + py;
					uint16_t *const dst = sw_color + (size_t)dy * (size_t)sw_width + x;
					const uint32_t *const zbr = sw_depth + (size_t)dy * (size_t)sw_width + x;
					const uint16_t *const srow = stamp + (py + radius) * (radius * 2) + radius;
					for (int px = px0; px <= px1; ++px)
					{
						if (zbr[px] > key)
							continue;
						const uint16_t source = srow[px];
						if (source == 0)
							continue;
						dst[px] = (uint16_t)(rhi[(source >> 11) & 31u] |
							gmid[(source >> 5) & 63u] | blut[source & 31u]);
					}
				}
			}
			else
			{
				if (sw_pt_lut_cr != cr || sw_pt_lut_cg != cg || sw_pt_lut_cb != cb || sw_pt_lut_aw != aw)
				{
					for (int c = 0; c < 32; ++c)
					{
						sw_pt_lut[c] = (uint16_t)((unsigned)rlut[c] * aw + 1u);
						sw_pt_lut[96 + c] = (uint16_t)((unsigned)blut[c] * aw + 1u);
						sw_pt_lut[128 + c] = (uint16_t)((unsigned)c * dw);
						sw_pt_lut[224 + c] = (uint16_t)((unsigned)c * dw);
					}
					for (int c = 0; c < 64; ++c)
					{
						sw_pt_lut[32 + c] = (uint16_t)((unsigned)glut[c] * aw + 1u);
						sw_pt_lut[160 + c] = (uint16_t)((unsigned)c * dw);
					}
					sw_pt_lut_cr = cr;
					sw_pt_lut_cg = cg;
					sw_pt_lut_cb = cb;
					sw_pt_lut_aw = aw;
				}
				unsigned tex_px = 0;
				for (int py = py0; py <= py1; ++py)
					tex_px += (unsigned)rowcounts[py];
				sw_stats.bench_part_px_tex += tex_px;
				const size_t row_off = (size_t)(y + py0) * (size_t)sw_width + (size_t)(x + px0);
				sw_pt_ctx.dst = sw_color + row_off;
				sw_pt_ctx.zbr = sw_depth + row_off;
				sw_pt_ctx.srow = stamp + (py0 + radius) * (radius * 2) + (px0 + radius);
				sw_pt_ctx.key = key;
				sw_pt_ctx.count = row_cnt;
				sw_pt_ctx.rows = num_rows;
				sw_pt_ctx.fb_adv = (sw_width - row_cnt) * 2;
				sw_pt_ctx.zb_adv = (sw_width - row_cnt) * 4;
				sw_pt_ctx.s_adv = (radius * 2 - row_cnt) * 2;
				sw_pt_blend_stamp_pmmx();
			}
		}
		sw_stats.texture_particles += (type_index >= 22 && type_index < 36) ? 2 : 1;
		++sw_stats.particles;
		return;
	}
	for (int py = -radius; py < radius; ++py)
		for (int px = -radius; px < radius; ++px)
		{
			const uint16_t source = particle_atlas_sample(image, type_index, (float)(px + radius) / (radius * 2),
				(float)(py + radius) / (radius * 2));
			byte quad_alpha;
			const uint16_t out = modulate(source, color.r / 255.0f, color.g / 255.0f, color.b / 255.0f,
				color.a / 255.0f, &quad_alpha);
			if (quad_alpha == 0 && !additive)
				continue;
			++sw_stats.bench_part_px_tex;
			sw_stats.bench_part_px_add += additive;
			SW_PutPixel(x + px, y + py, depth, out, quad_alpha, false, additive);
		}
	sw_stats.texture_particles += (type_index >= 22 && type_index < 36) ? 2 : 1;
	++sw_stats.particles;
}

void SW_RasterParticles(const refdef_t *fd)
{
	for (int i = 0; i < fd->num_particles; ++i)
		draw_particle(&fd->particles[i], false);
	for (int i = 0; i < fd->anum_particles; ++i)
		draw_particle(&fd->aparticles[i], true);
}

// ---------------------------------------------------------------------------
// E15/ideas#15 light-disc stamps. SW_RasterLights used to walk a (2r+1)^2
// square per dlight, paying sqrtf + the full SW_PutPixel body per candidate
// pixel. The tables below precompute, per integer radius: the exact in-disc
// extent of each row (from the identical sqrtf predicate) and the radial
// falloff 1 - sqrtf(d2)/r. Every float the per-px chain consumes is then the
// same value the old code computed, so output is bit-identical:
// alpha = (byte)(factor * color.a * 0.35f) preserves the original
// ((1-d/r)*a)*0.35 order, and the additive blend uses
// dr + floor(sr*a/255) == floor((sr*a + dr*255)/255) with the swept identity
// (m*0x8081)>>23 == m/255 for m <= 248*255. Debug flags fall back to the
// original per-pixel walk (TAGXY prints, ZCOLLIDE counters, ZVIZ, ZSTRICT).
#define SW_DL_RADIUS_MAX 64
#define SW_DL_STRIDE (2 * SW_DL_RADIUS_MAX + 1)
static byte sw_dl_row_q[SW_DL_RADIUS_MAX + 1][SW_DL_RADIUS_MAX + 1][SW_DL_STRIDE];
static byte sw_dl_extent[SW_DL_RADIUS_MAX + 1][SW_DL_STRIDE];
static byte sw_dl_built[SW_DL_RADIUS_MAX + 1];

#define SW_DL_COLOR_SLOTS 256
typedef struct sw_dl_color_row_s {
	uint32_t key;
	byte valid;
	int min_q;
	uint32_t rbg[256]; // packed (g6 << 21) | (r5 << 11) | b5 (mask 0x07E0F81F)
} sw_dl_color_row_t;
static sw_dl_color_row_t sw_dl_color_rows[SW_DL_COLOR_SLOTS];

typedef struct sw_dl_ctx_s {
	uint16_t *fb_row;        /*  0 */
	const uint32_t *zb_row;  /*  4 */
	const byte *q_base;      /*  8 */
	const uint32_t *rbg_tab; /* 12 */
	uint32_t key;            /* 16 */
	const byte *ext_ptr;     /* 20 */
	int py;                  /* 24 */
	int rows;                /* 28 */
	int cx;                  /* 32 */
	int width_m1;            /* 36 */
	int fb_stride;           /* 40 */
	int zb_stride;           /* 44 */
} sw_dl_ctx_t;

typedef char sw_dl_ctx_size_check[sizeof(sw_dl_ctx_t) == 48 ? 1 : -1];
sw_dl_ctx_t sw_dl_ctx;
extern void sw_dl_disc_pmmx(void);

__asm__(
	".intel_syntax noprefix\n"
	".p2align 4\n"
	".globl _sw_dl_disc_pmmx\n"
	"_sw_dl_disc_pmmx:\n"
	"push ebp\n"
	"push ebx\n"
	"push esi\n"
	"push edi\n"
	"sub esp, 4\n"
	"mov ebp, DWORD PTR [_sw_dl_ctx+16]\n"   /* key (constant across entire disc!) */
	"sw_dld_row:\n"
	"mov eax, DWORD PTR [_sw_dl_ctx+20]\n"   /* ext_ptr */
	"movzx edx, BYTE PTR [eax]\n"            /* xmax */
	"inc eax\n"
	"mov DWORD PTR [_sw_dl_ctx+20], eax\n"
	"mov ecx, DWORD PTR [_sw_dl_ctx+32]\n"   /* cx */
	"mov eax, edx\n"
	"neg eax\n"                              /* -xmax */
	"mov ebx, ecx\n"
	"neg ebx\n"                              /* -cx */
	"cmp eax, ebx\n"
	"jge sw_dld_px0_ok\n"
	"mov eax, ebx\n"                         /* px0 = max(-xmax, -cx) */
	"sw_dld_px0_ok:\n"
	"mov ebx, DWORD PTR [_sw_dl_ctx+36]\n"   /* width_m1 */
	"sub ebx, ecx\n"                         /* width_m1 - cx */
	"cmp edx, ebx\n"
	"jle sw_dld_px1_ok\n"
	"mov edx, ebx\n"                         /* px1 = min(xmax, width_m1 - cx) */
	"sw_dld_px1_ok:\n"
	"sub edx, eax\n"                         /* px1 - px0 */
	"jl sw_dld_next_row\n"
	"inc edx\n"                              /* count = px1 - px0 + 1 */
	"mov DWORD PTR [esp+0], edx\n"
	"lea edx, [ecx+eax]\n"                   /* x0 = cx + px0 */
	"mov edi, DWORD PTR [_sw_dl_ctx+0]\n"
	"lea edi, [edi+edx*2]\n"                 /* dst = fb_row + x0 */
	"mov esi, DWORD PTR [_sw_dl_ctx+4]\n"
	"lea esi, [esi+edx*4]\n"                 /* zbr = zb_row + x0 */
	"mov ebx, DWORD PTR [_sw_dl_ctx+24]\n"   /* py */
	"test ebx, ebx\n"
	"jns sw_dld_abs_ok\n"
	"neg ebx\n"                              /* abs_py */
	"sw_dld_abs_ok:\n"
	"mov edx, ebx\n"
	"shl ebx, 7\n"
	"add ebx, edx\n"                         /* abs_py * 129 */
	"add ebx, 64\n"
	"add ebx, eax\n"                         /* + 64 + px0 */
	"add ebx, DWORD PTR [_sw_dl_ctx+8]\n"    /* q_ptr */
	"cmp DWORD PTR [esi], ebp\n"
	"ja sw_dl_rej_enter\n"
	"sw_dl_px1:\n"
	"movzx edx, BYTE PTR [ebx]\n"
	"mov ecx, DWORD PTR [_sw_dl_ctx+12]\n"
	"mov ecx, DWORD PTR [ecx+edx*4]\n"
	"test ecx, ecx\n"
	"jz sw_dl_step1\n"
	"movzx eax, WORD PTR [edi]\n"
	"mov eax, DWORD PTR [_sw_rgb565_unpack+eax*4]\n"
	"add eax, ecx\n"
	"mov edx, eax\n"
	"and edx, 0x08010020\n"
	"jz sw_dl_nosat\n"
	"mov ecx, edx\n"
	"shr ecx, 5\n"
	"sub edx, ecx\n"
	"shr ecx, 1\n"
	"or edx, ecx\n"
	"or eax, edx\n"
	"and eax, 0x07e0f81f\n"
	"sw_dl_nosat:\n"
	"mov edx, eax\n"
	"shr edx, 16\n"
	"or eax, edx\n"
	"mov WORD PTR [edi], ax\n"
	"sw_dl_step1:\n"
	"inc ebx\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec DWORD PTR [esp+0]\n"
	"jz sw_dld_next_row\n"
	"cmp DWORD PTR [esi], ebp\n"
	"jbe sw_dl_px1\n"
	"sw_dl_rej_enter:\n"
	"mov ecx, DWORD PTR [esp+0]\n"
	"sw_dl_rej4:\n"
	"cmp ecx, 4\n"
	"jl sw_dl_rej1\n"
	"cmp DWORD PTR [esi+0], ebp\n"
	"jbe sw_dl_rej_to_px1\n"
	"cmp DWORD PTR [esi+4], ebp\n"
	"jbe sw_dl_rej_to_px1_1\n"
	"cmp DWORD PTR [esi+8], ebp\n"
	"jbe sw_dl_rej_to_px1_2\n"
	"cmp DWORD PTR [esi+12], ebp\n"
	"jbe sw_dl_rej_to_px1_3\n"
	"add ebx, 4\n"
	"add edi, 8\n"
	"add esi, 16\n"
	"sub ecx, 4\n"
	"jnz sw_dl_rej4\n"
	"jmp sw_dld_next_row\n"
	"sw_dl_rej_to_px1_3:\n"
	"add ebx, 3\n"
	"add edi, 6\n"
	"add esi, 12\n"
	"sub ecx, 3\n"
	"mov DWORD PTR [esp+0], ecx\n"
	"jmp sw_dl_px1\n"
	"sw_dl_rej_to_px1_2:\n"
	"add ebx, 2\n"
	"add edi, 4\n"
	"add esi, 8\n"
	"sub ecx, 2\n"
	"mov DWORD PTR [esp+0], ecx\n"
	"jmp sw_dl_px1\n"
	"sw_dl_rej_to_px1_1:\n"
	"inc ebx\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec ecx\n"
	"sw_dl_rej_to_px1:\n"
	"mov DWORD PTR [esp+0], ecx\n"
	"jmp sw_dl_px1\n"
	"sw_dl_rej1:\n"
	"cmp DWORD PTR [esi], ebp\n"
	"jbe sw_dl_rej_to_px1\n"
	"inc ebx\n"
	"add edi, 2\n"
	"add esi, 4\n"
	"dec ecx\n"
	"jnz sw_dl_rej1\n"
	"sw_dld_next_row:\n"
	"mov eax, DWORD PTR [_sw_dl_ctx+40]\n"
	"add DWORD PTR [_sw_dl_ctx+0], eax\n"
	"mov eax, DWORD PTR [_sw_dl_ctx+44]\n"
	"add DWORD PTR [_sw_dl_ctx+4], eax\n"
	"inc DWORD PTR [_sw_dl_ctx+24]\n"
	"dec DWORD PTR [_sw_dl_ctx+28]\n"
	"jnz sw_dld_row\n"
	"add esp, 4\n"
	"pop edi\n"
	"pop esi\n"
	"pop ebx\n"
	"pop ebp\n"
	"ret\n"
	".att_syntax prefix\n");

static void sw_dl_build(const int radius)
{
	sw_dl_built[radius] = 1;
	const float inv_r = 1.0f / (float)radius;
	for (int py = 0; py <= radius; ++py)
	{
		int xmax = 0;
		for (int px = 0; px <= radius; ++px)
		{
			const float distance = sqrtf((float)(px * px + py * py));
			if (distance > radius)
				break;
			xmax = px;
		}
		sw_dl_extent[radius][SW_DL_RADIUS_MAX + py] = (byte)xmax;
		sw_dl_extent[radius][SW_DL_RADIUS_MAX - py] = (byte)xmax;
		byte *const qrow = sw_dl_row_q[radius][py];
		for (int px = 0; px <= xmax; ++px)
		{
			const int d2 = px * px + py * py;
			const float f = 1.0f - sqrtf((float)d2) * inv_r;
			const byte q = (byte)ClampI(sw_lrint(f * 255.0f), 0, 255);
			qrow[SW_DL_RADIUS_MAX + px] = q;
			qrow[SW_DL_RADIUS_MAX - px] = q;
		}
	}
}

void SW_RasterLights(const refdef_t *fd)
{
	for (int i = 0; i < fd->num_dlights; ++i)
	{
		const dlight_t *light = &fd->dlights[i];
		int x, y;
		float view_z;
		if (!project_point(light->origin, &x, &y, &view_z))
			continue;
		const float depth = 1.0f / view_z;
		const float projected_radius = light->intensity * projection_y / max(view_z, 1.0f);
		if (!isfinite(projected_radius))
			continue;
		const int radius = ClampI((int)min(projected_radius, 64.0f), 2, 64);
		if (sw_dbg_tag_x >= 0 || sw_dbg_zcollide || sw_dbg_zviz || sw_dbg_zstrict)
		{
			for (int py = -radius; py <= radius; ++py)
				for (int px = -radius; px <= radius; ++px)
				{
					const float distance = sqrtf((float)(px * px + py * py));
					if (distance > radius)
						continue;
					const byte alpha = (byte)((1.0f - distance / radius) * light->color.a * 0.35f);
					SW_PutPixel(x + px, y + py, depth,
						SW_RGB565(light->color.r, light->color.g, light->color.b), alpha, false, true);
				}
			++sw_stats.dynamic_lights;
			continue;
		}
		if (x + radius < 0 || x - radius >= sw_width || y + radius < 0 || y - radius >= sw_height)
		{
			++sw_stats.dynamic_lights;
			continue;
		}
		const uint16_t color = SW_RGB565(light->color.r, light->color.g, light->color.b);
		if (color == 0 || light->color.a == 0)
		{
			++sw_stats.dynamic_lights;
			continue;
		}
		const uint32_t ckey = ((uint32_t)color << 8) | (uint32_t)light->color.a;
		sw_dl_color_row_t *const color_row =
			&sw_dl_color_rows[(ckey * 2654435761u) >> 24];
		if (!color_row->valid || color_row->key != ckey)
		{
			const unsigned sr = (color >> 8) & 0xF8u;
			const unsigned sg = (color >> 3) & 0xFCu;
			const unsigned sb = (color << 3) & 0xF8u;
			const uint32_t qa_step = (uint32_t)sw_lrint((((float)light->color.a * 0.35f) * (65536.0f / 255.0f)));
			uint32_t qa_acc = 0;
			int min_q = 256;
			for (int q = 0; q < 256; ++q, qa_acc += qa_step)
			{
				const unsigned alpha = qa_acc >> 16;
				const uint32_t r5 = (((sr * alpha) * 0x8081u) >> 23) >> 3;
				const uint32_t g6 = (((sg * alpha) * 0x8081u) >> 23) >> 2;
				const uint32_t b5 = (((sb * alpha) * 0x8081u) >> 23) >> 3;
				const uint32_t rbg = (g6 << 21) | (r5 << 11) | b5;
				color_row->rbg[q] = rbg;
				if (rbg != 0 && min_q == 256)
					min_q = q;
			}
			color_row->min_q = min_q;
			color_row->key = ckey;
			color_row->valid = 1;
		}
		const int min_q = color_row->min_q;
		if (min_q >= 256)
		{
			++sw_stats.dynamic_lights;
			continue;
		}
		if (!sw_dl_built[radius])
			sw_dl_build(radius);
		const int r_eff = min(radius, (int)((float)radius * (1.0f - (float)(min_q > 0 ? min_q - 1 : 0) * (1.0f / 255.0f))) + 1);
		if (!sw_dl_built[r_eff])
			sw_dl_build(r_eff);
		const uint32_t key = (depth > 1e30f) ? 0xFFFFFFFFu : sw_depth_key(depth);
		const int py0 = max(-r_eff, -y);
		const int py1 = min(r_eff, sw_height - 1 - y);
		if (py0 <= py1)
		{
			if (!sw_flexlut_ready)
				sw_flex_lut_init();
			const size_t y0_off = (size_t)(y + py0) * (size_t)sw_width;
			sw_dl_ctx.fb_row = sw_color + y0_off;
			sw_dl_ctx.zb_row = sw_depth + y0_off;
			sw_dl_ctx.q_base = &sw_dl_row_q[radius][0][0];
			sw_dl_ctx.rbg_tab = color_row->rbg;
			sw_dl_ctx.key = key;
			sw_dl_ctx.ext_ptr = &sw_dl_extent[r_eff][SW_DL_RADIUS_MAX + py0];
			sw_dl_ctx.py = py0;
			sw_dl_ctx.rows = py1 - py0 + 1;
			sw_dl_ctx.cx = x;
			sw_dl_ctx.width_m1 = sw_width - 1;
			sw_dl_ctx.fb_stride = sw_width * 2;
			sw_dl_ctx.zb_stride = sw_width * 4;
			sw_dl_disc_pmmx();
		}
		++sw_stats.dynamic_lights;
	}
}

// Optional checkerboard stripe-interleave diagnostic.
static cvar_t *sw_cvar_scan2;
int sw_scan_phase;
qboolean sw_scan2_active(void)
{
	if (sw_cvar_scan2 == NULL)
		sw_cvar_scan2 = sw_ri.Cvar_Get("r_swscan2", getenv("H2DOS_SW_SCAN2") != NULL ? "1" : "0", 0);
	return sw_cvar_scan2 != NULL && sw_cvar_scan2->value != 0.0f;
}

// Tile round-robin world refresh (r_swtile = band count, 0 = off): the
// static world and sky repaint only one horizontal band per frame against
// retained color+depth; entities, particles, lights, and blend stay
// full-screen every frame. World paint cost divides by the band count;
// in exchange, world pixels outside the current band are up to N-1 frames
// stale under camera motion, and entity depth tests there compare against
// equally stale depth.
static cvar_t *sw_cvar_tile;
int sw_tile_bands;
int sw_tile_phase;
int sw_tile_y0 = -1;
int sw_tile_y1 = -1;
qboolean sw_tile_world_pass;
// Retained world buffers: world+sky render here (banded), then the whole
// buffer is composited into the display buffers each frame so entities,
// particles, lights, and blend always start from a clean world image and
// never accumulate on stale bands.
uint16_t *sw_tile_world_color;
uint32_t *sw_tile_world_depth;
static int sw_tile_alloc_w, sw_tile_alloc_h;
static int sw_tile_warmup;
static uint16_t *sw_tile_display_color;
static uint32_t *sw_tile_display_depth;

static void sw_tile_update(void)
{
	if (sw_cvar_tile == NULL)
	{
		const char *env = getenv("H2DOS_SW_TILE");
		sw_cvar_tile = sw_ri.Cvar_Get("r_swtile", env != NULL ? env : "0", 0);
	}
	int bands = sw_cvar_tile != NULL ? (int)sw_cvar_tile->value : 0;
	if (bands < 2 || bands > 16)
		bands = 0;
	sw_tile_bands = bands;
	if (bands == 0 || sw_height <= 0 || sw_width <= 0)
	{
		sw_tile_y0 = -1;
		sw_tile_y1 = -1;
		return;
	}
	if (sw_tile_alloc_w != sw_width || sw_tile_alloc_h != sw_height)
	{
		free(sw_tile_world_color);
		free(sw_tile_world_depth);
		const size_t pixels = (size_t)sw_width * (size_t)sw_height;
		sw_tile_world_color = calloc(pixels, sizeof(*sw_tile_world_color));
		sw_tile_world_depth = calloc(pixels, sizeof(*sw_tile_world_depth));
		if (sw_tile_world_color == NULL || sw_tile_world_depth == NULL)
		{
			free(sw_tile_world_color);
			free(sw_tile_world_depth);
			sw_tile_world_color = NULL;
			sw_tile_world_depth = NULL;
			sw_tile_bands = 0;
			sw_tile_y0 = -1;
			sw_tile_y1 = -1;
			return;
		}
		sw_tile_alloc_w = sw_width;
		sw_tile_alloc_h = sw_height;
		sw_tile_warmup = 1;
	}
	if (sw_tile_warmup)
	{
		// First tiled frame paints the whole world so no band starts black.
		sw_tile_warmup = 0;
		sw_tile_y0 = 0;
		sw_tile_y1 = sw_height;
		return;
	}
	const int band_h = (sw_height + bands - 1) / bands;
	sw_tile_y0 = sw_tile_phase * band_h;
	sw_tile_y1 = min(sw_height, sw_tile_y0 + band_h);
}

static void sw_tile_swap_in(void)
{
	sw_tile_display_color = sw_color;
	sw_tile_display_depth = sw_depth;
	sw_color = sw_tile_world_color;
	sw_depth = sw_tile_world_depth;
}

static void sw_tile_composite(void)
{
	const size_t pixels = (size_t)sw_width * (size_t)sw_height;
	memcpy(sw_tile_display_color, sw_tile_world_color, pixels * sizeof(*sw_color));
	memcpy(sw_tile_display_depth, sw_tile_world_depth, pixels * sizeof(*sw_depth));
	sw_color = sw_tile_display_color;
	sw_depth = sw_tile_display_depth;
}

uint32_t sw_covermask[480][SW_COVER_WORDS];

// Deterministic combat-fx load for the T3 holdout (H2DOS_SW_FXLOAD=1): the
// production rasterizers see exactly the shapes real combat produces (typed
// atlas/softmask/additive particles, dlight stamps, a full-screen damage
// blend), injected at the refdef boundary. Counts are frame-indexed only, so
// reruns are bit-identical; the swarm orbits vieworg for coverage motion.
static void sw_debug_fxload(refdef_t *fd)
{
	const unsigned f = sw_stats.bench_frames;
	const float base_ang = (float)(f % 48u) * (6.2831853f / 48.0f);
	for (int i = 0; i < 64 && fd->num_particles < MAX_PARTICLES; ++i)
	{
		const float a = base_ang + (float)i * (6.2831853f / 64.0f);
		const float r = 96.0f + (float)((f + (unsigned)(i * 17)) & 63u);
		particle_t *p = &fd->particles[fd->num_particles++];
		p->origin[0] = fd->vieworg[0] + cosf(a) * r;
		p->origin[1] = fd->vieworg[1] + sinf(a) * r;
		p->origin[2] = fd->vieworg[2] + 8.0f + (float)((i * 13) & 31) - 16.0f;
		p->color.r = (byte)(160 + (i & 95));
		p->color.g = (byte)(64 + ((f + (unsigned)i) & 63u));
		p->color.b = 32;
		p->color.a = 255;
		p->scale = 2.0f + (float)(i & 3);
		p->type = (unsigned)(i & 7) | ((i & 1) ? PFL_ADDITIVE : 0u) |
			((i % 5 == 0) ? PFL_SOFT_MASK : 0u);
	}
	for (int i = 0; i < 2 && fd->num_dlights < MAX_DLIGHTS; ++i)
	{
		const float a = base_ang + (float)i * 3.1415926f;
		dlight_t *dl = &fd->dlights[fd->num_dlights++];
		dl->origin[0] = fd->vieworg[0] + cosf(a) * 144.0f;
		dl->origin[1] = fd->vieworg[1] + sinf(a) * 144.0f;
		dl->origin[2] = fd->vieworg[2] + 24.0f;
		dl->color.r = 255;
		dl->color.g = 96;
		dl->color.b = 24;
		dl->color.a = 255;
		dl->intensity = 220.0f + (float)((f * 11u) & 63u);
	}
	if (getenv("H2DOS_DBG_LIGHT") != NULL && fd->num_dlights < MAX_DLIGHTS)
	{
		// Debug illumination for dark-scene investigations.
		dlight_t *dl = &fd->dlights[fd->num_dlights++];
		dl->origin[0] = fd->vieworg[0];
		dl->origin[1] = fd->vieworg[1];
		dl->origin[2] = fd->vieworg[2] + 32.0f;
		dl->color.r = 255; dl->color.g = 255; dl->color.b = 255; dl->color.a = 255;
		dl->intensity = 1500.0f;
	}
	const float pulse = 0.10f + 0.05f * (float)(f & 15u) / 15.0f;
	fd->blend[0] = 1.0f;
	fd->blend[1] = 0.25f;
	fd->blend[2] = 0.15f;
	fd->blend[3] = pulse;
}

int SW_RenderFrame(const refdef_t *fd)
{
	if (fd == NULL || sw_color == NULL || fd->width <= 0 || fd->height <= 0 ||
		fd->fov_x <= 1.0f || fd->fov_x >= 179.0f || fd->fov_y <= 1.0f || fd->fov_y >= 179.0f)
		return 0;
	refdef_t fx_fd;
	static int fxload_enabled = -1;
	if (fxload_enabled < 0)
		fxload_enabled = getenv("H2DOS_SW_FXLOAD") != NULL;
	if (fxload_enabled)
	{
		fx_fd = *fd;
		sw_debug_fxload(&fx_fd);
		fd = &fx_fd;
	}
	sw_clut_frame = sw_clut_enabled();
	// Diagnostic camera tour (H2DOS_SW_TOUR=radius[,zoff]): move the refdef
	// vieworg on a deterministic circle around the first-rendered position so
	// parallax, near-plane crossings and PVS transitions actually exercise the
	// rasterizers. 64-frame bench: the client sweep already orbits viewangles.
	refdef_t tour_fd;
	{
		static int tour_init = -1;
		static float tour_radius, tour_zoff;
		static vec3_t tour_base;
		if (tour_init < 0)
		{
			const char *spec = getenv("H2DOS_SW_TOUR");
			tour_init = 1;
			tour_radius = 0.0f;
			tour_zoff = 0.0f;
			if (spec != NULL && *spec != '\0')
			{
				tour_radius = (float)atof(spec);
				const char *comma = strchr(spec, ',');
				if (comma != NULL)
					tour_zoff = (float)atof(comma + 1);
			}
			VectorCopy(fd->vieworg, tour_base);
		}
		if (tour_radius > 0.0f)
		{
			const float ang = (float)(sw_stats.bench_frames % 48) * (6.283185307f / 48.0f);
			tour_fd = *fd;
			tour_fd.vieworg[0] += tour_radius * cosf(ang);
			tour_fd.vieworg[1] += tour_radius * sinf(ang);
			tour_fd.vieworg[2] += tour_zoff;
			(void)tour_base;
			fd = &tour_fd;
		}
	}
	sw_refdef = *fd;
	setup_view(fd);
	if (fd->rdflags & RDF_NOWORLDMODEL)
		SW_ClearColorFill();
	static cvar_t *sw_spans_chk;
	if (sw_spans_chk == NULL)
		sw_spans_chk = sw_ri.Cvar_Get("r_swspans", "1", 0);
	const qboolean spans_on = sw_spans_chk == NULL || sw_spans_chk->value != 0.0f;
	const qboolean sparse_zclear = sw_depth_clear_pending && spans_on &&
		!(fd->rdflags & RDF_NOWORLDMODEL) && sw_world_model != NULL &&
		sw_world_model->bsp != NULL && sw_world_model->bsp->submodels != NULL &&
		sw_world_model->bsp->num_submodels > 0 &&
		fd->x == 0 && fd->y == 0 && fd->width == sw_width && fd->height == sw_height &&
		sw_tile_bands == 0 && !sw_scan2_active() && !sw_dbg_nospan &&
		sw_bsp_check_all_pow2(sw_world_model->bsp);
	if (sparse_zclear)
		sw_depth_clear_pending = false;
	else
		SW_ClearDepthFlush();
	const uclock_t frame_start = uclock();
	uclock_t mark = frame_start;
	sw_tile_update();
	const qboolean tile_active = sw_tile_bands > 0 && !(fd->rdflags & RDF_NOWORLDMODEL);
	if (tile_active)
		sw_tile_swap_in();
	// Sky runs after the world pass and writes only where depth is still far.
	SW_RasterWorld(fd);
	{
		const uclock_t next = uclock();
		const unsigned long long dt = (unsigned long long)(next - mark);
		sw_stats.bench_us_world += dt;
		sw_stats.bench_us_world_setup += dt;
		mark = next;
	}
	sw_sparse_zclear_ran = false;
	if (sparse_zclear)
	{
		sw_clear_uncovered_depth();
		sw_sparse_zclear_ran = true;
		const uclock_t next = uclock();
		sw_stats.bench_us_clear += (unsigned long long)(next - mark);
		mark = next;
	}
	SW_RasterSky(fd);
	sw_sparse_zclear_ran = false;
	{
		const uclock_t next = uclock();
		sw_stats.bench_us_sky += (unsigned long long)(next - mark);
		mark = next;
	}
	if (tile_active)
		sw_tile_composite();
	SW_RasterEntities(fd);
	{
		const uclock_t next = uclock();
		sw_stats.bench_us_entities += (unsigned long long)(next - mark);
		mark = next;
	}
	// Translucent faces queued during the world+brush passes, drawn after
	// sky/entities so their blend composites over what shows through them.
	SW_RasterWorldTrans();
	{
		const uclock_t next = uclock();
		const unsigned long long dt = (unsigned long long)(next - mark);
		sw_stats.bench_us_world += dt;
		sw_stats.bench_us_world_spans += dt;
		mark = next;
	}
	SW_RasterParticles(fd);
	{
		const uclock_t next = uclock();
		sw_stats.bench_us_particles += (unsigned long long)(next - mark);
		mark = next;
	}
	SW_RasterLights(fd);
	{
		const uclock_t next = uclock();
		sw_stats.bench_us_lights += (unsigned long long)(next - mark);
		mark = next;
	}
	// census F (ideas B2): frame classes + post-blend write traffic.
	++sw_stats.bench_blend_frames;
	if (fd->blend[3] > 0.0f)
	{
		SW_BlendRect(0, 0, sw_width, sw_height, SW_RGB565(
			ClampI((int)(fd->blend[0] * 255.0f), 0, 255),
			ClampI((int)(fd->blend[1] * 255.0f), 0, 255),
			ClampI((int)(fd->blend[2] * 255.0f), 0, 255)),
			(byte)ClampI((int)(fd->blend[3] * 255.0f), 0, 255));
		sw_blend_pending = true;
	}
	else
		++sw_stats.bench_blend_alpha0;
	{
		const uclock_t next = uclock();
		sw_stats.bench_us_blend += (unsigned long long)(next - mark);
		mark = next;
	}
	{
		// Coverage audit: count sky-visible (depth==0) pixels in the top 60
		// rows so sky-band flicker can be attributed to world coverage
		// holes rather than sky rendering itself. Only the skydiag prints
		// consume it, so production frames skip the scan.
		if (sw_dbg_skydiag)
		{
			unsigned holes = 0;
			for (size_t i = 0; i < (size_t)60 * (size_t)sw_width; ++i)
				holes += sw_depth[i] == 0;
			sw_stats.bench_holes_topband = holes;
		}
		(void)mark;
		sw_stats.bench_us_frame += (unsigned long long)(uclock() - frame_start);
		++sw_stats.bench_frames;
	}
	return 0;
}

void SW_DrawName(const vec3_t origin, const char *name, const paletteRGBA_t color)
{
	int x, y;
	float depth;
	if (!project_point(origin, &x, &y, &depth) || name == NULL)
		return;
	x -= (int)strlen(name) * 4;
	for (; *name != '\0'; ++name, x += 8)
		SW_DrawChar(x, y, 1, (byte)*name, color, true);
}
