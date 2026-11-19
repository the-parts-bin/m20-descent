/* Descent on the m20: the span engine for the 3D view's opaque textured
 * polygons (port/m20_engine.c) and what it needs from the video
 * (port/m9b_video.c). */
#ifndef M20_ENGINE_H
#define M20_ENGINE_H

#include <stdint.h>
#include "gr.h"
#include "3d.h"

#define M20_HOLE 255   /* a view canvas pixel the CPU hasn't drawn (the transparent colour) */

extern int m20_engine_enable;   /* Ctrl-K on the terminal */
extern int m20_engine_on;       /* in the 3D view's render_frame */
extern int m20_engine_face_on;  /* the polygon being mapped is the engine's: the mapper sends its rows */
extern int m20_engine_frame;    /* the engine drew in this frame */
extern int m20_engine_rows;     /* (tests) Ctrl-R: the rows from the mapper, not EDGE */
extern unsigned int m20_engine_faces, m20_engine_spans, m20_engine_edges, m20_engine_wait_cycles;
extern unsigned int m20_flushes, m20_flush_px, m20_flush_cycles;

int m20_engine_begin(void);
int m20_engine_face(grs_bitmap *bp, int nverts, g3s_point **vb, int lighting);
void m20_engine_span(int y, int x0, int x1);
/* The CPU draws into the view (the 3D library, the mappers): a box (16.16,
 * inclusive), a polygon's projected corners, 16.16 x, y pairs */
void m20_cpu_drew(fix x0, fix y0, fix x1, fix y1);
void m20_cpu_drew_points(int n, g3s_point **p);
void m20_cpu_drew_xy(int n, const fix *xy);
void m20_engine_wait(void);
void m20_tex_written(void *p, int n, int do_remap);

/* port/m9b_video.c: the frame the engine draws into (RGB565, the screen's
 * (0, 0); stride in pixels), chosen at the frame's first engine polygon;
 * and the palette as RGB888 with a count of its changes */
uint16_t *m20_video_engine_target(uint32_t *stride);
const uint32_t *m20_video_pal888(uint32_t *generation);
const uint16_t *m20_video_pal565(void);
/* the 3D view's place on the screen (composing its frame leaves it all
 * holes); 1: it is all holes now */
int m20_video_view(int x, int y, int w, int h);

#endif
