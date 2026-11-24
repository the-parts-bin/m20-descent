/* Descent on the m20: the span engine (../core/rtl/span_engine.v) draws the
 * 3D view's opaque textured polygons, RGB565, straight into the frame shown
 * (port/m9b_video.c: the engine's target), while the CPU draws everything
 * else into the game's 8 bpp canvas as before.
 *
 * Sharing the frame: the view's canvas starts the frame all HOLE (255, the
 * transparent colour: no drawing writes it), as the last frame's composing
 * left it (m20_engine_begin(), from game.c, makes sure). What the CPU draws
 * in the view (the 3D library's ways into 2D: m20_cpu_drew() from draw.c,
 * rod.c, the texture mappers, render.c's portal clears) is kept as a few
 * boxes; before an engine polygon that comes over one, the engine finishes
 * and the CPU's pixels in it are composed onto the engine's frame, leaving
 * holes (flush_cpu_over()). So Descent's painter's order holds: what
 * the CPU drew before a polygon is under it, what it draws after is still
 * in the canvas, which gr_update() writes over the engine's pixels, through
 * the palette, when the frame is done (and leaves all holes again). The CPU
 * waits for the engine only for those.
 *
 * A polygon goes to the engine when its bitmap is 64 x 64, opaque and not
 * RLE (expanded ones are); draw_tmap (texmap/ntmap.c) asks m20_engine_face(),
 * which sets up the engine's registers (perspective planes from three
 * corners, a small lightmap fitted to the corners' light) and sends its rows
 * as EDGE commands: the texture mapper's own edge walk (ntexture_map_lighted)
 * done here a run of rows at a time, between the corners where an edge
 * changes, so the engine covers the same pixels the CPU would have. Ctrl-R
 * (tests: m20_engine_rows) has the mapper's edge walk send a span a row
 * instead (m20_engine_span()), as before the EDGE command.
 *
 * Light: the game's lighting picks one of 32 rows of a fade table (a palette
 * remap); each row is matched as one brightness factor (least squares over
 * the palette), which the engine multiplies each colour by. The engine leaves
 * colours 224..255 unlit (Quake's fullbright colours), so the textures'
 * 224..253 are moved to the nearest other colour as they are loaded
 * (m20_tex_written(); 254 and 255 are transparency).
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "gr.h"
#include "grdef.h"
#include "3d.h"
#include "maths.h"
#include "texmap.h"
#include "texmapl.h"
#include "m20_engine.h"
#include "m20_hw.h"

extern int Window_clip_left, Window_clip_right, Window_clip_top, Window_clip_bot;   /* main/render.c */
extern g3ds_tmap Tmap1;   /* texmap/ntmap.c: the polygon draw_tmap maps */

/* The engine's registers: SPAN_W(r, v) is SPAN_HW[r] = v, SPAN_R(r) reads
 * one (port/m20_hw.h: the engine's C model in the host harness) */
#define SPAN_BUSY    (1u << 31)
#ifdef M20_HOST
#define SDRAM_OFF(p) m20_host_sdram_off(p)   /* (checked: in the harness's 8 MB at 0x800000) */
#else
#define SDRAM_OFF(p) ((uint32_t)(uintptr_t)(p) - 0x800000u)
#endif
#define LIT_A        (1u << 30)
#define LIT_B        (2u << 30)
#define EDGE         (3u << 30)
#define CLOCK_CNT    M20_CLOCK_PEEK   /* (the counters only) */

int m20_engine_enable = 1;  /* Ctrl-K switches it (m9b_input.c) */
int m20_engine_on;          /* within the 3D view's render_frame (game.c) */
int m20_engine_face_on;     /* the polygon being mapped is the engine's: its rows from the mapper */
int m20_engine_frame;       /* the engine drew in this frame */
int m20_engine_rows;        /* (tests, Ctrl-R) the rows from the mapper's edge walk instead of EDGE */
unsigned int m20_engine_faces, m20_engine_spans, m20_engine_edges, m20_engine_wait_cycles;   /* for the profile report */
unsigned int m20_flushes, m20_flush_px, m20_flush_cycles;   /* the CPU's drawing composed before engine polygons */

static int hw_queued;
static int tex_dirty = 1;   /* textures were written: empty the engine's texel cache */
static uint16_t *view16;    /* the view canvas's (0, 0) in the engine's target */
static uint32_t target_stride;
static uint32_t cur_pal_gen = ~0u;
static int16_t zdummy[1024] __attribute__((aligned(64)));   /* the engine's z writes: one row */
static uint8_t *cv_bits;    /* the view canvas */
static int cv_row;
static int eng_cl = -1, eng_cr = -1;   /* the window EDGE has (-1: not sent this frame) */

/* What the CPU drew in the view since it was last composed: a few boxes
 * (canvas pixels, x1 and y1 past them), each composed when an engine
 * polygon over it comes */
#define NBOX 8
static struct { int x0, y0, x1, y1; } box[NBOX];
static int nbox;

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
		CBO_CLEAN(a);
}

void m20_engine_wait(void) {
	if (!hw_queued) return;
	uint32_t t = CLOCK_CNT;
	while (SPAN_R(20) & SPAN_BUSY) {}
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
 * The frame
 * --------------------------------------------------------------------- */

/* The 3D view's rendering starts (game.c, the view canvas current): the
 * engine's target, buffers and palette, and the canvas all holes. 0: not
 * this frame (the CPU draws it all). */
int m20_engine_begin(void) {
	grs_bitmap *cb = &grd_curcanv->cv_bitmap;
	if (!m20_engine_enable || cb->bm_type != BM_LINEAR) return 0;
	if (cb->bm_w < 1 || cb->bm_w > 1024 || cb->bm_h < 1 || cb->bm_h > 511) return 0;   /* (EDGE's fields) */
	if (m20_engine_frame) return cb->bm_data == cv_bits;   /* (a second view in the frame: only the same) */
	uint32_t stride;
	uint16_t *t = m20_video_engine_target(&stride);
	if (!t) return 0;
	m20_engine_frame = 1;
	target_stride = stride;
	view16 = t + cb->bm_y * stride + cb->bm_x;
	lm_pos = 0;
	nbox = 0;
	eng_cl = eng_cr = -1;
	if (!rows_ready) make_rows();
	uint32_t gen;
	const uint32_t *pal = m20_video_pal888(&gen);
	if (gen != cur_pal_gen) {
		m20_engine_wait();
		SPAN_W(24, 0);
		for (int k = 0; k < 256; k++) SPAN_W(25, pal[k]);
		cur_pal_gen = gen;
	}
	SPAN_W(16, SDRAM_OFF(view16));   /* the canvas's (0, 0) */
	SPAN_W(17, target_stride);
	SPAN_W(18, SDRAM_OFF(zdummy));
	SPAN_W(19, 0);
	/* no depth test: no reset clears it, and with it on the engine writes
	 * depths at zdummy - target past each pixel, into the program */
	SPAN_W(26, 0);
	cv_bits = cb->bm_data;
	cv_row = cb->bm_rowsize;
	cv_w = cb->bm_w;
	cv_h = cb->bm_h;
	/* Holes already when the last frame was the engine's with this view
	 * (its composing left them); else (a menu, a CPU frame) made so */
	if (!m20_video_view(cb->bm_x, cb->bm_y, cv_w, cv_h))
		for (int y = 0; y < cv_h; y++) memset(cv_bits + y * cv_row, M20_HOLE, (size_t)cv_w);
	return 1;
}

/* A box (canvas pixels, 16.16; inclusive) the CPU draws into */
void m20_cpu_drew(fix x0, fix y0, fix x1, fix y1) {
	if (!m20_engine_on || !m20_engine_frame || grd_curcanv->cv_bitmap.bm_data != cv_bits) return;
	int a = f2i(x0) - 1, b = f2i(y0) - 1, c = f2i(x1) + 2, d = f2i(y1) + 2;
	if (a < 0) a = 0;
	if (b < 0) b = 0;
	if (c > cv_w) c = cv_w;
	if (d > cv_h) d = cv_h;
	if (a >= c || b >= d) return;
	/* into a box it touches, else a new one, else the one it grows least */
	int best = -1;
	long grow = 0;
	for (int i = 0; i < nbox; i++) {
		int ua = box[i].x0 < a ? box[i].x0 : a, ub = box[i].y0 < b ? box[i].y0 : b;
		int uc = box[i].x1 > c ? box[i].x1 : c, ud = box[i].y1 > d ? box[i].y1 : d;
		long g = (long)(uc - ua) * (ud - ub) - (long)(box[i].x1 - box[i].x0) * (box[i].y1 - box[i].y0) - (long)(c - a) * (d - b);
		if (a <= box[i].x1 && c >= box[i].x0 && b <= box[i].y1 && d >= box[i].y0) g = -1;   /* (touching: always) */
		if (best < 0 || g < grow) { best = i; grow = g; }
	}
	if (best < 0 || (grow >= 0 && nbox < NBOX)) {
		box[nbox].x0 = a; box[nbox].y0 = b; box[nbox].x1 = c; box[nbox].y1 = d;
		nbox++;
		return;
	}
	if (a < box[best].x0) box[best].x0 = a;
	if (b < box[best].y0) box[best].y0 = b;
	if (c > box[best].x1) box[best].x1 = c;
	if (d > box[best].y1) box[best].y1 = d;
}

/* The same for a polygon's corners: projected points, or 16.16 x, y pairs */
void m20_cpu_drew_points(int n, g3s_point **p) {
	if (!m20_engine_on || n <= 0) return;
	fix x0 = p[0]->p3_sx, x1 = x0, y0 = p[0]->p3_sy, y1 = y0;
	for (int i = 1; i < n; i++) {
		fix x = p[i]->p3_sx, y = p[i]->p3_sy;
		if (x < x0) x0 = x;
		if (x > x1) x1 = x;
		if (y < y0) y0 = y;
		if (y > y1) y1 = y;
	}
	m20_cpu_drew(x0, y0, x1, y1);
}

void m20_cpu_drew_xy(int n, const fix *xy) {
	if (!m20_engine_on || n <= 0) return;
	fix x0 = xy[0], x1 = x0, y0 = xy[1], y1 = y0;
	for (int i = 1; i < n; i++) {
		fix x = xy[2 * i], y = xy[2 * i + 1];
		if (x < x0) x0 = x;
		if (x > x1) x1 = x;
		if (y < y0) y0 = y;
		if (y > y1) y1 = y;
	}
	m20_cpu_drew(x0, y0, x1, y1);
}

/* The CPU's pixels in a box composed onto the engine's frame (the engine
 * idle), leaving holes */
static void compose_box(int x0, int y0, int x1, int y1, const uint16_t *pal) {
	unsigned px = 0;
	for (int y = y0; y < y1; y++) {
		uint8_t *s = cv_bits + y * cv_row;
		uint16_t *d = view16 + y * target_stride;
		int any = 0;
		for (int x = x0; x < x1;) {   /* a word of holes at a time where aligned */
			if (!((uintptr_t)(s + x) & 3u) && x + 4 <= x1 && *(const uint32_t *)(s + x) == 0xFFFFFFFFu) { x += 4; continue; }
			uint32_t c = s[x];
			if (c != M20_HOLE) { d[x] = pal[c]; s[x] = M20_HOLE; any = 1; px++; }
			x++;
		}
		if (any)   /* (out of the data cache before the engine writes there again) */
			for (uintptr_t a = (uintptr_t)(d + x0) & ~(uintptr_t)63; a < (uintptr_t)(d + x1); a += 64u)
				CBO_FLUSH(a);
	}
	m20_flush_px += px;
}

/* Before an engine polygon over canvas pixels x0..x1, y0..y1 (inclusive):
 * the boxes it comes over composed (else they wait: they're over it or
 * apart from it) */
static void flush_cpu_over(int x0, int y0, int x1, int y1) {
	int hit = 0;
	for (int i = 0; i < nbox; i++)
		if (x0 < box[i].x1 && x1 >= box[i].x0 && y0 < box[i].y1 && y1 >= box[i].y0) { hit = 1; break; }
	if (!hit) return;
	uint32_t t = CLOCK_CNT;
	m20_engine_wait();
	const uint16_t *pal = m20_video_pal565();
	for (int i = 0; i < nbox;) {
		if (x0 < box[i].x1 && x1 >= box[i].x0 && y0 < box[i].y1 && y1 >= box[i].y0) {
			compose_box(box[i].x0, box[i].y0, box[i].x1, box[i].y1, pal);
			box[i] = box[--nbox];
		} else i++;
	}
	m20_flushes++;
	m20_flush_cycles += CLOCK_CNT - t;
}

#ifdef M20_CHECK
/* (a test, make EXTRA=-DM20_CHECK) the view's rendering ends: what the CPU
 * drew outside the boxes (a drawing m20_cpu_drew wasn't told of) */
void m20_engine_render_end(void) {
	if (!m20_engine_frame) return;
	unsigned missed = 0;
	int mx0 = 1 << 30, my0 = 1 << 30, mx1 = -1, my1 = -1;
	for (int y = 0; y < cv_h; y++)
		for (int x = 0; x < cv_w; x++)
			if (cv_bits[y * cv_row + x] != M20_HOLE) {
				int in = 0;
				for (int i = 0; i < nbox; i++)
					if (x >= box[i].x0 && x < box[i].x1 && y >= box[i].y0 && y < box[i].y1) in = 1;
				if (in) continue;
				missed++;
				if (x < mx0) mx0 = x;
				if (x > mx1) mx1 = x;
				if (y < my0) my0 = y;
				if (y > my1) my1 = y;
			}
	static unsigned reports;
	if (missed && reports < 20) {
		reports++;
		printf("m20 check: %u pixels drawn outside the boxes, in (%d, %d)-(%d, %d)\n", missed, mx0, my0, mx1, my1);
	}
}
#endif

/* ---------------------------------------------------------------------
 * A polygon's rows
 * --------------------------------------------------------------------- */

/* A row of the engine's polygon (canvas coordinates, x0..x1 inclusive):
 * a span (from the mapper's edge walk, or rows EDGE can't do) */
void m20_engine_span(int y, int x0, int x1) {
	if (y < 0 || y >= cv_h) return;
	if (x0 < Window_clip_left) x0 = Window_clip_left;
	if (x1 > Window_clip_right) x1 = Window_clip_right;
	if (x0 < 0) x0 = 0;
	if (x1 >= cv_w) x1 = cv_w - 1;
	int n = x1 - x0 + 1;
	if (n <= 0) return;
	SPAN_W(0, (uint32_t)n << 19 | (uint32_t)y << 10 | (uint32_t)x0);
	m20_engine_spans++;
}

/* Row y between the edges at xleft and xright as the mapper would draw it
 * (ntmap_scanline_lighted's tests) */
static void row_span(int y, fix xleft, fix xright) {
	int xl = f2i(xleft), xr = f2i(xright);
	if (xr < Window_clip_left || xl > Window_clip_right) return;
	if (xr - xl < 0 || xright < 0 || xleft > xright) return;
	m20_engine_span(y, xl, xr);
}

/* An edge's x step per row, as ntexture_map_lighted works it out */
static fix edge_dx(g3ds_tmap *t, int top, int bot) {
	int dy = f2i(t->verts[bot].y2d) - f2i(t->verts[top].y2d);
	fix r = dy >= 0 && dy < FIX_RECIP_TABLE_SIZE ? fix_recip[dy] : F1_0 / dy;
	return compute_dx_dy(t, top, bot, r);
}

/* x after k rows (the mapper adds the step each row: 32 bits, wrapping) */
static inline fix x_at(fix x, fix dx, int k) {
	return (fix)((uint32_t)x + (uint32_t)dx * (uint32_t)k);
}

/* The polygon's rows as EDGE commands: ntexture_map_lighted's edge walk
 * (its left edge from the top corner going back round, the right going on;
 * each edge's x from its top corner's, stepped once a row), a run of rows
 * at a time between the rows where an edge ends. The engine makes each
 * row's span from min(x) >> 16 to max(x) >> 16 (exclusive), so the right
 * x goes + 1.0 to cover f2i(xleft) .. f2i(xright) inclusive as the mapper
 * does; the same pixels wherever xleft <= xright, which holds on the whole
 * run when it does at its ends (both are linear). Runs where it doesn't
 * (the mapper draws nothing there, the engine would) go a span a row. The
 * mapper's last row (after its loop, the edges stepped on) ends the last
 * run when it can. */
static void face_edges(g3ds_tmap *t) {
	g3ds_vertex *v = t->verts;
	int vlt, vrt, vlb, vrb, max_y_vertex;
	compute_y_bounds(t, &vlt, &vlb, &vrt, &vrb, &max_y_vertex);
	int topy = f2i(v[vlt].y2d), boty = f2i(v[max_y_vertex].y2d);
	if (topy > Window_clip_bot) return;
	if (boty > Window_clip_bot) boty = Window_clip_bot;
	int cl = Window_clip_left < 0 ? 0 : Window_clip_left;
	int cr = Window_clip_right >= cv_w ? cv_w - 1 : Window_clip_right;
	int rt = Window_clip_top < 0 ? 0 : Window_clip_top;   /* the rows drawn: rt .. cv_h - 1 */
	if (cr < cl) return;   /* (no column: the mapper draws nothing either) */
	fix xl = v[vlt].x2d, xr = v[vrt].x2d;
	fix dl = edge_dx(t, vlt, vlb), dr = edge_dx(t, vrt, vrb);
	int nbl = f2i(v[vlb].y2d), nbr = f2i(v[vrb].y2d);   /* the rows the edges end at */
	int eng_y = -1;          /* the row the engine's edges are at (-1: none it can go on with) */
	int newl = 1, newr = 1;  /* an edge the engine hasn't */
	int last_done = 0;
	int y = topy;
	while (y < boty) {
		if (y == nbl) {   /* the left edge ends: the next (past corners on this row) */
			for (int g = 0; g < t->nv && y == f2i(v[vlb].y2d); g++) { vlt = vlb; vlb = prevmod(vlb, t->nv); }
			nbl = f2i(v[vlb].y2d);
			dl = edge_dx(t, vlt, vlb);
			xl = v[vlt].x2d;
			newl = 1;
		}
		if (y == nbr) {
			for (int g = 0; g < t->nv && y == f2i(v[vrb].y2d); g++) { vrt = vrb; vrb = succmod(vrb, t->nv); }
			nbr = f2i(v[vrb].y2d);
			dr = edge_dx(t, vrt, vrb);
			xr = v[vrt].x2d;
			newr = 1;
		}
		int ye = boty;   /* (an edge ending above y never ends for the mapper either) */
		if (nbl > y && nbl < ye) ye = nbl;
		if (nbr > y && nbr < ye) ye = nbr;
		int y0 = y < rt ? rt : y, y1 = ye < cv_h ? ye : cv_h;
		if (y0 < y1) {
			int64_t al = (int64_t)xl + (int64_t)dl * (y0 - y), ar = (int64_t)xr + (int64_t)dr * (y0 - y);
			int64_t bl = (int64_t)xl + (int64_t)dl * (y1 - 1 - y), br = (int64_t)xr + (int64_t)dr * (y1 - 1 - y);
			const int64_t lim = (int64_t)1 << 30;   /* (no wrapping: the mapper's x are these) */
			if (al <= ar && bl <= br && al > -lim && bl > -lim && ar < lim && br < lim) {
				if (y1 == boty && boty < cv_h) {   /* the last row too, if it's the same */
					int64_t cl_ = bl + dl, cr_ = br + dr;
					if (cl_ <= cr_ && cl_ > -lim && cr_ < lim) { y1++; last_done = 1; }
				}
				uint32_t fl = newl || eng_y != y0, fr = newr || eng_y != y0;
				uint32_t fc = cl != eng_cl || cr != eng_cr;
				SPAN_W(0, EDGE | fl << 29 | fr << 28 | fc << 27 | (uint32_t)y0 << 9 | (uint32_t)y1);
				if (fc) {
					SPAN_W(0, (uint32_t)cr << 16 | (uint32_t)cl);
					eng_cl = cl;
					eng_cr = cr;
				}
				if (fl) {
					SPAN_W(0, (uint32_t)(int32_t)al);
					SPAN_W(0, (uint32_t)dl);
				}
				if (fr) {
					SPAN_W(0, (uint32_t)(int32_t)ar + 0x10000u);
					SPAN_W(0, (uint32_t)dr);
				}
				eng_y = y1;
				newl = newr = 0;
				m20_engine_edges++;
			} else {
				for (int r = y0; r < y1; r++) row_span(r, x_at(xl, dl, r - y), x_at(xr, dr, r - y));
				eng_y = -1;
			}
		}
		xl = x_at(xl, dl, ye - y);
		xr = x_at(xr, dr, ye - y);
		y = ye;
	}
	if (!last_done) row_span(y, xl, xr);   /* the mapper's last row, after its loop */
}

/* ---------------------------------------------------------------------
 * A polygon
 * --------------------------------------------------------------------- */
int m20_engine_face(grs_bitmap *bp, int nverts, g3s_point **vb, int lighting) {
	m20_engine_face_on = 0;
	if (!m20_engine_on || !m20_engine_enable || !m20_engine_frame) return 0;
	if (bp->bm_w != 64 || bp->bm_h != 64 || bp->bm_rowsize != 64) return 0;
	if (bp->bm_flags & (BM_FLAG_TRANSPARENT | BM_FLAG_SUPER_TRANSPARENT | BM_FLAG_RLE)) return 0;
	if (nverts < 3 || nverts > MAX_TMAP_VERTS) return 0;
	if (grd_curcanv->cv_bitmap.bm_data != cv_bits) return 0;

	/* the corners: screen (canvas) position, 1/z, texels (16.16 -> float) */
	float X[MAX_TMAP_VERTS], Y[MAX_TMAP_VERTS], W[MAX_TMAP_VERTS], U[MAX_TMAP_VERTS], V[MAX_TMAP_VERTS];
	float umin = 1e30f, umax = -1e30f, vmin = 1e30f, vmax = -1e30f, zmin = 1e30f;
	fix bx0 = vb[0]->p3_sx, bx1 = bx0, by0 = vb[0]->p3_sy, by1 = by0;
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
		if (p->p3_sx < bx0) bx0 = p->p3_sx;
		if (p->p3_sx > bx1) bx1 = p->p3_sx;
		if (p->p3_sy < by0) by0 = p->p3_sy;
		if (p->p3_sy > by1) by1 = p->p3_sy;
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
	{   /* each row's start in float, its samples stepped in 20.12 (up to 30
	     * steps: no overflow while |start| < 2^16 and |step| < 2^11; a wild
	     * fit outside that stays in float) */
		float fa = la + 0.5f, fs = lb * (float)(1 << k), ft = lc * (float)(1 << k);
		int step_ok = fabsf(fs) < 2048.0f;
		int32_t qs = step_ok ? (int32_t)(fs * 4096.0f) : 0;
		for (int j = 0; j < lh; j++) {
			float r0 = fa + ft * (float)j;
			uint8_t *row = lm + j * lw;
			if (step_ok && fabsf(r0) < 65536.0f) {
				int32_t q = (int32_t)(r0 * 4096.0f);
				for (int i = 0; i < lw; i++, q += qs) {
					int32_t v = q >> 12;
					row[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
				}
			} else
				for (int i = 0; i < lw; i++) {
					float v = r0 + fs * (float)i;
					row[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : (int)v);
				}
		}
	}
	cache_clean(lm, (uint32_t)(lw * lh));

	/* what the CPU drew before this polygon, where it comes */
	flush_cpu_over(f2i(bx0) - 1, f2i(by0) - 1, f2i(bx1) + 1, f2i(by1) + 1);

	if (tex_dirty) {   /* textures changed: a new texture base with lighting off empties the texel cache */
		SPAN_W(0, LIT_B);
		SPAN_W(1, SDRAM_OFF(bp->bm_data));
		tex_dirty = 0;
	}
	SPAN_W(0, LIT_B | 1u << 27 | (uint32_t)lh << 22 | (uint32_t)lw << 17 | SDRAM_OFF(lm) >> 6);
	SPAN_W(0, LIT_A | (uint32_t)k << 26 | 6u << 22 | 6u << 18 |
	             ((uint32_t)(int)v0 & 63u) << 9 | ((uint32_t)(int)u0 & 63u));
	SPAN_W(1, SDRAM_OFF(bp->bm_data));
	SPAN_W(2, (uint32_t)es << 12 | (uint32_t)et << 18);
	SPAN_W(3, (uint32_t)s0);
	SPAN_W(4, (uint32_t)su);
	SPAN_W(5, (uint32_t)sv);
	SPAN_W(6, (uint32_t)t0);
	SPAN_W(7, (uint32_t)tu);
	SPAN_W(8, (uint32_t)tv);
	SPAN_W(9, (uint32_t)z0);
	SPAN_W(10, (uint32_t)zu);
	SPAN_W(11, (uint32_t)zv);
	SPAN_W(12, 0);
	SPAN_W(13, 0);
	SPAN_W(14, (uint32_t)(((ext_s - 1) << 16) | 0xFFFF));
	SPAN_W(15, (uint32_t)(((ext_t - 1) << 16) | 0xFFFF));
	hw_queued = 1;
	m20_engine_faces++;
	if (m20_engine_rows) m20_engine_face_on = 1;   /* (tests) the mapper's edge walk sends the rows */
	else face_edges(&Tmap1);
	return 1;
}
