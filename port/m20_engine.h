/* Descent on the m20: the span engine for the 3D view's opaque textured
 * polygons (port/m20_engine.c) and what it needs from the video
 * (port/m9b_video.c). */
#ifndef M20_ENGINE_H
#define M20_ENGINE_H

#include <stdint.h>
#include "gr.h"
#include "3d.h"

#define M20_HOLE 255   /* a canvas pixel the engine drew (the transparent colour) */

extern int m20_engine_enable;   /* 'e' on the terminal */
extern int m20_engine_on;       /* in the 3D view's render_frame */
extern int m20_engine_face_on;  /* the polygon being mapped is the engine's */
extern int m20_engine_frame;    /* the engine drew in this frame */
extern unsigned int m20_engine_faces, m20_engine_spans, m20_engine_wait_cycles;

int m20_engine_face(grs_bitmap *bp, int nverts, g3s_point **vb, int lighting);
void m20_engine_span(int y, int x0, int x1);
void m20_engine_wait(void);
void m20_tex_written(void *p, int n, int do_remap);

/* port/m9b_video.c: the frame the engine draws into (RGB565, the screen's
 * (0, 0); stride in pixels), chosen at the frame's first engine polygon;
 * and the palette as RGB888 with a count of its changes */
uint16_t *m20_video_engine_target(uint32_t *stride);
const uint32_t *m20_video_pal888(uint32_t *generation);
/* the 3D view's place on the screen: composing its frame resets it to holes */
void m20_video_view(int x, int y, int w, int h);

#endif
