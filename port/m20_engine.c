/* Descent on the m20: the span engine (../core/rtl/span_engine.v) draws the
 * 3D view's opaque textured polygons, RGB565, straight into the frame shown
 * (port/m9b_video.c: the engine's target), while the CPU draws everything
 * else into the game's 8 bpp canvas as before.
 *
 * Sharing the frame: where the engine draws a span, the canvas's pixels
 * become HOLE (255, the transparent colour: no drawing writes it), so that
 * whichever drew a pixel last wins: the CPU's pixel is in the canvas, the
 * engine's leaves a hole. When the frame is done, gr_update() writes the
 * canvas's other pixels over the engine's, through the palette. The CPU
 * never waits for the engine until then.
 *
 * A polygon goes to the engine when its bitmap is 64 x 64, opaque and not
 * RLE (expanded ones are); draw_tmap (texmap/ntmap.c) asks m20_engine_face(),
 * which sets up the engine's registers (perspective planes from three
 * corners, a small lightmap fitted to the corners' light), then the texture
 * mapper's own edge walk runs and its scanlines come here as spans
 * (m20_engine_span()), so the engine covers the pixels the CPU would have.
 *
 * Light: the game's lighting picks one of 32 rows of a fade table (a palette
 * remap); each row is matched as one brightness factor (least squares over
 * the palette), which the engine multiplies each colour by. The engine leaves
 * colours 224..255 unlit (Quake's fullbright colours), so the textures'
 * 224..253 are moved to the nearest other colour as they are loaded
 * (m20_tex_written(); 254 and 255 are transparency).
 */
#include <stdint.h>
#include <string.h>
#include <math.h>

#include "gr.h"
#include "grdef.h"
#include "3d.h"
#include "texmap.h"
#include "texmapl.h"
#include "m20_engine.h"

extern int Window_clip_left, Window_clip_right;   /* texmap/ntmap.c */

#define SPAN_HW      ((volatile uint32_t *)0x490000u)
#define SPAN_BUSY    (1u << 31)
#define SDRAM_OFF(p) ((uint32_t)(uintptr_t)(p) - 0x800000u)
#define LIT_A        (1u << 30)
#define LIT_B        (2u << 30)
#define CLOCK_CNT    (*(volatile uint32_t *)0x44000Cu)

int m20_engine_enable = 1;  /* Ctrl-K switches it (m9b_input.c) */
int m20_engine_on;          /* within the 3D view's render_frame (game.c) */
int m20_engine_face_on;     /* the polygon being mapped is the engine's */
int m20_engine_frame;       /* the engine drew in this frame */
unsigned int m20_engine_faces, m20_engine_spans, m20_engine_wait_cycles;   /* for the profile report */

static int hw_queued;
static int tex_dirty = 1;   /* textures were written: empty the engine's texel cache */
static uint16_t *target;    /* the canvas's (0, 0) in the engine's target */
static uint32_t target_stride;
static uint32_t cur_pal_gen = ~0u;
static int16_t zdummy[1024] __attribute__((aligned(64)));   /* the engine's z writes: one row */

/* The lightmaps: a ring, each 64-byte aligned (the engine loads them by lines) */
#define LM_RING 32768
static uint8_t lm_ring[LM_RING] __attribute__((aligned(64)));
static uint32_t lm_pos;

/* Each fade-table row's brightness for the engine, 128 = as it is */
static float row_scale[32];
static int rows_ready;
static uint8_t remap[256];
static int remap_ready;

static void cache_clean(const void *p, uint32_t n) {
	for (uintptr_t a = (uintptr_t)p & ~(uintptr_t)63; a < (uintptr_t)p + n; a += 64u)
		asm volatile("cbo.clean (%0)" :: "r"(a) : "memory");
}

void m20_engine_wait(void) {
	if (!hw_queued) return;
	uint32_t t = CLOCK_CNT;
	while (SPAN_HW[20] & SPAN_BUSY) {}
	m20_engine_wait_cycles += CLOCK_CNT - t;
	hw_queued = 0;
}

/* The nearest of colours 0..223 to each of 224..253 (in gr_palette) */
static void make_remap(void) {
	for (int i = 0; i < 256; i++) remap[i] = (uint8_t)i;
	for (int i = 224; i < 254; i++) {
		int r = gr_palette[3 * i], g = gr_palette[3 * i + 1], b = gr_palette[3 * i + 2];
		int best = 0, bestd = 1 << 30;
		for (int j = 0; j < 224; j++) {
			int dr = r - gr_palette[3 * j], dg = g - gr_palette[3 * j + 1], db = b - gr_palette[3 * j + 2];
			int d = dr * dr * 3 + dg * dg * 6 + db * db;
			if (d < bestd) { bestd = d; best = j; }
		}
		remap[i] = (uint8_t)best;
	}
	remap_ready = 1;
}

/* A texture the CPU wrote (paged in, merged, expanded): its colours off
 * 224..253 when asked, and to SDRAM for the engine */
void m20_tex_written(void *p, int n, int do_remap) {
	if (do_remap) {
		if (!remap_ready) make_remap();
		uint8_t *q = p;
		for (int i = 0; i < n; i++) q[i] = remap[q[i]];
	}
	cache_clean(p, (uint32_t)n);
	tex_dirty = 1;
}

/* Each fade row as one brightness: the factor that best turns each colour
 * into its remap in that row (least squares over the channels, leaving out
 * colours the remap saturates) */
static void make_rows(void) {
	for (int g = 0; g < 32; g++) {
		float num = 0, den = 0;
		for (int i = 1; i < 254; i++) {
			const ubyte *a = &gr_palette[3 * i], *b = &gr_palette[3 * gr_fade_table[g * 256 + i]];
			if (b[0] >= 63 || b[1] >= 63 || b[2] >= 63) continue;
			for (int k = 0; k < 3; k++) { num += (float)a[k] * b[k]; den += (float)a[k] * a[k]; }
		}
		float f = den > 0 ? num / den : 1.0f;
		row_scale[g] = f * 128.0f;
	}
	rows_ready = 1;
}

/* The engine's brightness (1..255, 128 = 1.0) at light l (16.16 rows) */
static float light_scale(fix l) {
	float r = (float)l * (1.0f / 65536.0f);
	if (r < 0) r = 0;
	if (r > 31) r = 31;
	int i = (int)r;
	float f = r - (float)i, s = row_scale[i];
	if (i < 31) s += (row_scale[i + 1] - s) * f;
	return s < 1 ? 1 : s > 255 ? 255 : s;
}

/* ---------------------------------------------------------------------
 * Fixed point (as ../../quake/port/span_engine.c)
 * --------------------------------------------------------------------- */
static int cv_w, cv_h;

static int sp_exponent(float o, float dx, float dy) {
	float w = (float)(cv_w - 1), h = (float)(cv_h - 1);
	float m = fabsf(o), c;
	c = fabsf(o + w * dx); if (c > m) m = c;
	c = fabsf(o + h * dy); if (c > m) m = c;
	c = fabsf(o + w * dx + h * dy); if (c > m) m = c;
	if (m < 1e-30f) return 60;
	union { float f; uint32_t u; } b = {m};
	int e = 30 - ((int)(b.u >> 23) - 126);
	if (e > 60) e = 60;
	if (e < 0) e = 0;
	return e;
}

static int32_t sp_fix(float x, int e) {
	union { uint32_t u; float f; } scale = {(uint32_t)(e + 127) << 23};
	return (int32_t)lrintf(x * scale.f);
}

static int32_t sp_origin(float o, float dx, float dy, int32_t ix, int32_t iy, int e) {
	int cx = cv_w / 2, cy = cv_h / 2;
	return (int32_t)((uint32_t)sp_fix(o + (float)cx * dx + (float)cy * dy, e)
	                 - (uint32_t)cx * (uint32_t)ix - (uint32_t)cy * (uint32_t)iy);
}

/* ---------------------------------------------------------------------
 * A polygon
 * --------------------------------------------------------------------- */
int m20_engine_face(grs_bitmap *bp, int nverts, g3s_point **vb, int lighting) {
	m20_engine_face_on = 0;
	if (!m20_engine_on || !m20_engine_enable) return 0;
	if (bp->bm_w != 64 || bp->bm_h != 64 || bp->bm_rowsize != 64) return 0;
	if (bp->bm_flags & (BM_FLAG_TRANSPARENT | BM_FLAG_SUPER_TRANSPARENT | BM_FLAG_RLE)) return 0;
	if (nverts < 3 || nverts > MAX_TMAP_VERTS) return 0;

	grs_bitmap *cb = &grd_curcanv->cv_bitmap;
	if (!m20_engine_frame) {   /* the frame's first: the target, the engine's buffers and palette */
		uint32_t stride;
		uint16_t *t = m20_video_engine_target(&stride);
		if (!t) return 0;
		m20_engine_frame = 1;
		target = t;
		target_stride = stride;
		lm_pos = 0;
		if (!rows_ready) make_rows();
		uint32_t gen;
		const uint32_t *pal = m20_video_pal888(&gen);
		if (gen != cur_pal_gen) {
			m20_engine_wait();
			SPAN_HW[24] = 0;
			for (int k = 0; k < 256; k++) SPAN_HW[25] = pal[k];
			cur_pal_gen = gen;
		}
		SPAN_HW[18] = SDRAM_OFF(zdummy);
		SPAN_HW[19] = 0;
	}
	cv_w = cb->bm_w;
	cv_h = cb->bm_h;
	m20_video_view(cb->bm_x, cb->bm_y, cb->bm_w, cb->bm_h);

	/* the corners: screen (canvas) position, 1/z, texels (16.16 -> float) */
	float X[MAX_TMAP_VERTS], Y[MAX_TMAP_VERTS], W[MAX_TMAP_VERTS], U[MAX_TMAP_VERTS], V[MAX_TMAP_VERTS];
	float umin = 1e30f, umax = -1e30f, vmin = 1e30f, vmax = -1e30f, zmin = 1e30f;
	for (int i = 0; i < nverts; i++) {
		g3s_point *p = vb[i];
		fix z = p->p3_z < 256 ? 256 : p->p3_z;
		X[i] = (float)p->p3_sx * (1.0f / 65536.0f);
		Y[i] = (float)p->p3_sy * (1.0f / 65536.0f);
		W[i] = (float)z;   /* (z for now) */
		if (W[i] < zmin) zmin = W[i];
		U[i] = (float)p->p3_u * (64.0f / 65536.0f);
		V[i] = (float)p->p3_v * (64.0f / 65536.0f);
		if (U[i] < umin) umin = U[i];
		if (U[i] > umax) umax = U[i];
		if (V[i] < vmin) vmin = V[i];
		if (V[i] > vmax) vmax = V[i];
	}
	/* 1/z, scaled for the engine's 2^31: the nearest corner 0.5 */
	for (int i = 0; i < nverts; i++) W[i] = 0.5f * zmin / W[i];
	float u0 = floorf(umin), v0 = floorf(vmin);
	int ext_s = (int)(umax - u0) + 1, ext_t = (int)(vmax - v0) + 1;
	if (ext_s > 4000 || ext_t > 4000) return 0;

	/* the planes from the three corners with the largest area on screen */
	int a = 0, b = 1, c = 2;
	float best = 0;
	for (int j = 1; j + 1 < nverts; j++) {
		float d = (X[j] - X[0]) * (Y[j + 1] - Y[0]) - (X[j + 1] - X[0]) * (Y[j] - Y[0]);
		if (fabsf(d) > fabsf(best)) { best = d; b = j; c = j + 1; }
	}
	if (fabsf(best) < 2.0f) return 0;
	float id = 1.0f / best, X0 = X[a], Y0 = Y[a];
	float x1 = X[b] - X0, y1 = Y[b] - Y0, x2 = X[c] - X0, y2 = Y[c] - Y0;
#define PLANE(q0, q1, q2, o, dx, dy) do { \
		float d1_ = (q1) - (q0), d2_ = (q2) - (q0); \
		dx = (d1_ * y2 - d2_ * y1) * id; \
		dy = (x1 * d2_ - x2 * d1_) * id; \
		o = (q0) - X0 * dx - Y0 * dy; } while (0)
	float zo, zdx, zdy, so, sdx, sdy, to, tdx, tdy;
	PLANE(W[a], W[b], W[c], zo, zdx, zdy);
	PLANE((U[a] - u0) * W[a], (U[b] - u0) * W[b], (U[c] - u0) * W[c], so, sdx, sdy);
	PLANE((V[a] - v0) * W[a], (V[b] - v0) * W[b], (V[c] - v0) * W[c], to, tdx, tdy);
#undef PLANE
	int es = sp_exponent(so, sdx, sdy), et = sp_exponent(to, tdx, tdy);
	int32_t su = sp_fix(sdx, es), sv = sp_fix(sdy, es), s0 = sp_origin(so, sdx, sdy, su, sv, es);
	int32_t tu = sp_fix(tdx, et), tv = sp_fix(tdy, et), t0 = sp_origin(to, tdx, tdy, tu, tv, et);
	int32_t zu = sp_fix(zdx, 31), zv = sp_fix(zdy, 31), z0 = sp_origin(zo, zdx, zdy, zu, zv, 31);

	/* the light, 256 - brightness, as a + b s + c t (least squares over the corners) */
	float L[MAX_TMAP_VERTS];
	for (int i = 0; i < nverts; i++)
		L[i] = lighting ? 256.0f - light_scale(vb[i]->p3_l * NUM_LIGHTING_LEVELS) : 128.0f;
	float la = 0, lb = 0, lc = 0;
	{
		float S00 = (float)nverts, S0s = 0, S0t = 0, Sss = 0, Sst = 0, Stt = 0, R0 = 0, Rs = 0, Rt = 0;
		for (int i = 0; i < nverts; i++) {
			float s = U[i] - u0, t = V[i] - v0;
			S0s += s; S0t += t; Sss += s * s; Sst += s * t; Stt += t * t;
			R0 += L[i]; Rs += L[i] * s; Rt += L[i] * t;
		}
		float m00 = Sss * Stt - Sst * Sst, m01 = S0t * Sst - S0s * Stt, m02 = S0s * Sst - S0t * Sss;
		float dd = S00 * m00 + S0s * m01 + S0t * m02;
		if (fabsf(dd) > 1e-3f * (1.0f + Sss * Stt)) {
			float m11 = S00 * Stt - S0t * S0t, m12 = S0t * S0s - S00 * Sst, m22 = S00 * Sss - S0s * S0s;
			float idd = 1.0f / dd;
			la = (m00 * R0 + m01 * Rs + m02 * Rt) * idd;
			lb = (m01 * R0 + m11 * Rs + m12 * Rt) * idd;
			lc = (m02 * R0 + m12 * Rs + m22 * Rt) * idd;
		} else {
			la = R0 / (float)nverts;
		}
	}
	int ext = ext_s > ext_t ? ext_s : ext_t, k = 0;
	while ((ext >> k) > 6 && k < 7) k++;   /* up to 8 x 8 samples, 2^7 texels apart at most */
	int lw = (ext_s >> k) + 2, lh = (ext_t >> k) + 2;
	if (lw > 31 || lh > 31) return 0;
	uint32_t bytes = (uint32_t)(lw * lh + 63) & ~63u;
	if (lm_pos + bytes > LM_RING) {   /* the ring is full: once the engine is idle it has them all */
		m20_engine_wait();
		lm_pos = 0;
	}
	uint8_t *lm = lm_ring + lm_pos;
	lm_pos += bytes;
	for (int j = 0; j < lh; j++)
		for (int i = 0; i < lw; i++) {
			int q = (int)(la + lb * (float)(i << k) + lc * (float)(j << k) + 0.5f);
			lm[j * lw + i] = (uint8_t)(q < 0 ? 0 : q > 255 ? 255 : q);
		}
	cache_clean(lm, (uint32_t)(lw * lh));

	/* the canvas's (0, 0) in the target */
	SPAN_HW[16] = SDRAM_OFF(target + cb->bm_y * target_stride + cb->bm_x);
	SPAN_HW[17] = target_stride;
	if (tex_dirty) {   /* textures changed: a new texture base with lighting off empties the texel cache */
		SPAN_HW[0] = LIT_B;
		SPAN_HW[1] = SDRAM_OFF(bp->bm_data);
		tex_dirty = 0;
	}
	SPAN_HW[0] = LIT_B | 1u << 27 | (uint32_t)lh << 22 | (uint32_t)lw << 17 | SDRAM_OFF(lm) >> 6;
	SPAN_HW[0] = LIT_A | (uint32_t)k << 26 | 6u << 22 | 6u << 18 |
	             ((uint32_t)(int)v0 & 63u) << 9 | ((uint32_t)(int)u0 & 63u);
	SPAN_HW[1] = SDRAM_OFF(bp->bm_data);
	SPAN_HW[2] = (uint32_t)es << 12 | (uint32_t)et << 18;
	SPAN_HW[3] = (uint32_t)s0;
	SPAN_HW[4] = (uint32_t)su;
	SPAN_HW[5] = (uint32_t)sv;
	SPAN_HW[6] = (uint32_t)t0;
	SPAN_HW[7] = (uint32_t)tu;
	SPAN_HW[8] = (uint32_t)tv;
	SPAN_HW[9] = (uint32_t)z0;
	SPAN_HW[10] = (uint32_t)zu;
	SPAN_HW[11] = (uint32_t)zv;
	SPAN_HW[12] = 0;
	SPAN_HW[13] = 0;
	SPAN_HW[14] = (uint32_t)(((ext_s - 1) << 16) | 0xFFFF);
	SPAN_HW[15] = (uint32_t)(((ext_t - 1) << 16) | 0xFFFF);
	hw_queued = 1;
	m20_engine_faces++;
	m20_engine_face_on = 1;
	return 1;
}

/* A scanline of the engine's polygon (canvas coordinates, x0..x1
 * inclusive): the span, and holes in the canvas */
void m20_engine_span(int y, int x0, int x1) {
	if (y < 0 || y >= cv_h) return;
	if (x0 < Window_clip_left) x0 = Window_clip_left;
	if (x1 > Window_clip_right) x1 = Window_clip_right;
	if (x0 < 0) x0 = 0;
	if (x1 >= cv_w) x1 = cv_w - 1;
	int n = x1 - x0 + 1;
	if (n <= 0) return;
	SPAN_HW[0] = (uint32_t)n << 19 | (uint32_t)y << 10 | (uint32_t)x0;
	/* The canvas under it: holes already, except where the CPU drew earlier
	 * in this frame (the composing left the view all holes); written only
	 * there, so its lines mostly stay clean in the cache */
	grs_bitmap *cb = &grd_curcanv->cv_bitmap;
	uint8_t *p = cb->bm_data + y * cb->bm_rowsize + x0, *e = p + n;
	while (p < e && ((uintptr_t)p & 3u)) { if (*p != M20_HOLE) *p = M20_HOLE; p++; }
	for (; p + 16 <= e; p += 16) {   /* 16 at a time: one test */
		uint32_t *w = (uint32_t *)p;
		if ((w[0] & w[1] & w[2] & w[3]) != 0xFFFFFFFFu) w[0] = w[1] = w[2] = w[3] = 0xFFFFFFFFu;
	}
	for (; p + 4 <= e; p += 4) if (*(uint32_t *)p != 0xFFFFFFFFu) *(uint32_t *)p = 0xFFFFFFFFu;
	for (; p < e; p++) if (*p != M20_HOLE) *p = M20_HOLE;
	m20_engine_spans++;
}
