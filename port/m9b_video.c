// Descent on the m20 SoC: video (D1X's arch/sdl/gr.c's interface).
//
// The game draws into its screen canvas (screen_buf, 8 bpp) and calls
// gr_update() when a frame is done; that copies it into one of three
// display buffers, cleans it from the data cache and has the
// vertical-blank interrupt show it from the next frame, with the palette
// loaded at the same time. The screen fills the 1280 x 720 picture: its
// rows are spread over the 720 lines (320 x 240: 3 each), and its columns
// are doubled by the line table's 2x lines, and doubled once more in the
// copy when the screen is 320 wide or less (an 8 bpp line fetches up to
// 768 bytes): 320 x 240 shows each pixel as 4 x 3, 640 x 360 as 2 x 2.
//
// Palette: Descent's 6-bit entries (plus gr_palette_gamma) as RGB565.
// The fades step it once per vertical blank.
//
// m9b_screenshot() (0x1C on the UART, see m9b_input.c) sends the screen
// for ../core/tools/m9bctl.py shot (../core/runtime/shot.c).
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "error.h"
#include "gr.h"
#include "gamefont.h"
#include "grdef.h"
#include "palette.h"
#include "u_mem.h"
#include "m9b_map.h"
#include "clock.h"   // CLOCK_HZ: ../../core/firmware
#include "m20_hw.h"  // the cache and interrupt instructions (none in the host harness)

#define VRAM          ((volatile uint32_t*)M9B_VRAM)
#define VRAM_PALETTE  (VRAM + 512)   // 256 x RGB565, two per word
#define VRAM_TABLE    (VRAM + 640)   // one entry per line
#define VIDEO_CTRL    (*(volatile uint32_t*)M9B_CTRL)
#define VIDEO_HWIN    (*(volatile uint32_t*)(M9B_CTRL + 0x18u))
#define PSRAM_BASE    M9B_PSRAM_BASE
#define LINE_BLANK    (0u << 22)
#define LINE_8BPP     (2u << 22)
#define LINE_16BPP    (1u << 22)
#define LINE_2X       (1u << 28)

int gr_installed = 0;

static uint32_t scr_w, scr_h;
static uint8_t *screen_buf;          // the game's canvas
#define NBUF 3
static uint8_t *disp[NBUF];
static volatile int shown = -1, pending = -1;
static uint32_t pal_words[128];      // the palette in the hardware's format
static volatile uint32_t pal_dirty;  // load it at the next vertical blank
static volatile uint32_t vblanks;
#define LINES 720
static uint16_t row_of[LINES];       // the screen row each of the 720 lines shows
static uint32_t disp_w;              // a display buffer's row: scr_w, or 2 scr_w when doubled

#ifdef M20_ENGINE
// The span engine's frames (port/m20_engine.c): RGB565, the engine's
// polygons with the canvas's other pixels written over them (compose(); what
// the CPU drew under an engine polygon is already there, m20_engine.c).
// A frame without the engine's polygons is shown 8 bpp as before, unless the
// canvas still has its holes (a menu over the game): then it's composed over
// the last engine frame ("world").
#include "m20_engine.h"
static uint8_t disp_fmt[NBUF];       // 1: RGB565
static uint16_t pal565[256];         // the palette as set_colors() makes it
static uint32_t pal888[256], pal_gen;
static uint16_t *scratch16;          // the engine's target when the display is doubled (320 wide)
static int world = -1;               // where the last engine frame is: a display buffer, or 0 (scratch16)
static int has_holes;                // the canvas has holes: compose it
static int eng_b = -1;               // the display buffer the engine draws into (640 wide)
static int view_x, view_y, view_w, view_h;   // the 3D view (m20_video_view)
static int view_holes;               // the last frame was the engine's with this view: its canvas all holes

int m20_video_view(int x, int y, int w, int h) {
    int same = x == view_x && y == view_y && w == view_w && h == view_h;
    view_x = x; view_y = y; view_w = w; view_h = h;
    return same && view_holes;
}

const uint16_t *m20_video_pal565(void) { return pal565; }

static void cache_flush(const void *p, uint32_t len) {
    for (uintptr_t a = (uintptr_t)p & ~63u; a < (uintptr_t)p + len; a += 64u)
        CBO_FLUSH(a);
}
#endif

uint32_t m9b_copy_cycles;   // gr_update's copy (the profile report)
unsigned int m9b_ph[4];     // frame phases (game.c, profile builds)

static uint32_t line_8bpp(uintptr_t addr) {
    uint32_t off = (uint32_t)addr - PSRAM_BASE;
    return LINE_8BPP | ((off & 255u) / 2u) << 15 | (off >> 8);
}

static uint32_t line_16bpp(uintptr_t addr) {
    uint32_t off = (uint32_t)addr - PSRAM_BASE;
    return LINE_16BPP | ((off & 255u) / 2u) << 15 | (off >> 8);
}

static uint32_t irq_off(void) {
    uint32_t m;
    IRQ_OFF(m);
    return m & 8u;
}

static void irq_restore(uint32_t m) {
    if (m) IRQ_ON();
}

static void cache_clean(const void *p, uint32_t len) {
    for (uintptr_t a = (uintptr_t)p & ~63u; a < (uintptr_t)p + len; a += 64u)
        CBO_CLEAN(a);
}

// From the trap handler (../../core/runtime/trap.c) on each vertical blank.
void vblank_flip(void) {
    vblanks++;
    if (pal_dirty) {
        for (uint32_t i = 0; i < 128u; i++) VRAM_PALETTE[i] = pal_words[i];
        pal_dirty = 0;
    }
    int p = pending;
    if (p < 0) return;
    const uint8_t *buf = disp[p];
    // All 720 lines (the 30 blank lines leave about 0.67 ms before line 0
    // is fetched), each showing screen row row_of[y] (set by gr_set_mode).
#ifdef M20_ENGINE
    if (disp_fmt[p]) {
        for (uint32_t y = 0; y < LINES; y++)
            VRAM_TABLE[y] = line_16bpp((uintptr_t)&buf[row_of[y] * disp_w * 2u]) | LINE_2X;
    } else
#endif
    for (uint32_t y = 0; y < LINES; y++)
        VRAM_TABLE[y] = line_8bpp((uintptr_t)&buf[row_of[y] * disp_w]) | LINE_2X;
    shown = p;
    pending = -1;
}

static void wait_vblank(void) {
    uint32_t v = vblanks;
    while (vblanks == v) {
#ifdef M20_HOST
        m20_host_vblank();
#endif
    }
}

// 256 RGB entries (0..63 each) to the hardware, at the next vertical blank.
static void set_colors(const ubyte *rgb, int gamma, int dr, int dg, int db) {
    uint32_t words[128];
    for (int i = 0; i < 256; i++) {
        int r = rgb[3 * i] + gamma + dr, g = rgb[3 * i + 1] + gamma + dg, b = rgb[3 * i + 2] + gamma + db;
        r = r < 0 ? 0 : r > 63 ? 63 : r;
        g = g < 0 ? 0 : g > 63 ? 63 : g;
        b = b < 0 ? 0 : b > 63 ? 63 : b;
        uint32_t c = (uint32_t)(r >> 1) << 11 | (uint32_t)g << 5 | (uint32_t)(b >> 1);
        if (i & 1) words[i / 2] |= c << 16;
        else words[i / 2] = c;
#ifdef M20_ENGINE
        pal565[i] = (uint16_t)c;
        pal888[i] = (uint32_t)(r << 2 | r >> 4) << 16 | (uint32_t)(g << 2 | g >> 4) << 8 | (uint32_t)(b << 2 | b >> 4);
#endif
    }
#ifdef M20_ENGINE
    pal_gen++;
#endif
    uint32_t m = irq_off();
    memcpy(pal_words, words, sizeof(words));
    pal_dirty = 1;
    irq_restore(m);
}

#ifdef M20_ENGINE
const uint32_t *m20_video_pal888(uint32_t *generation) {
    *generation = pal_gen;
    return pal888;
}

// The engine's target for this frame: a free display buffer (640 wide), or
// scratch16 (doubled displays), out of the data cache first
uint16_t *m20_video_engine_target(uint32_t *stride) {
    *stride = scr_w;
    if (disp_w == scr_w) {
        int b = 0;
        uint32_t m = irq_off();
        while (b == shown || b == pending) b++;
        irq_restore(m);
        eng_b = b;   // (no display buffer's lines are left in the data cache: see compose and gr_update)
        return (uint16_t *)disp[b];
    }
    if (!scratch16) {
        scratch16 = aligned_alloc(64, (2u * scr_w * scr_h + 63u) & ~63u);
        if (!scratch16) return NULL;
    }
    cache_flush(scratch16, 2u * scr_w * scr_h);
    return scratch16;
}

// The frame in display buffer b as RGB565: the canvas's pixels over the
// engine's (holes keep them). engine: this frame's own engine pixels are in
// the target; otherwise the last engine frame's ("world") are.
static void compose(int b, int engine) {
    uint8_t *src = screen_buf;
    uint32_t n = scr_w * scr_h, holes = 0;
    // An engine frame's 3D view goes back to holes as it's read (the view is
    // drawn whole every frame; menus and the status bar's gauges aren't),
    // as the next engine frame starts it (m20_engine_begin)
    uint32_t vx0 = 0, vx1 = 0, vy0 = 0, vy1 = 0;
    if (engine) {
        vx0 = (uint32_t)view_x; vx1 = (uint32_t)(view_x + view_w);
        vy0 = (uint32_t)view_y; vy1 = (uint32_t)(view_y + view_h);
    }
    if (disp_w == scr_w) {
        uint16_t *dst = (uint16_t *)disp[b];
        int copied = !engine && b != world;
        if (copied) memcpy(dst, disp[world], 2u * n);
        // Four pixels at a time (all holes is the common case); each line
        // written goes out of the data cache once done with (the engine may
        // draw into this buffer next), so no line of it stays there
        uintptr_t line = 0;
        for (uint32_t y = 0; y < scr_h; y++) {
            uint32_t *s4 = (uint32_t *)(src + y * scr_w);
            uint16_t *drow = dst + y * scr_w;
            int in_rows = y >= vy0 && y < vy1;
            for (uint32_t x = 0; x < scr_w; x += 4u, s4++) {
                if (!(x & 15u) && (s4[0] & s4[1] & s4[2] & s4[3]) == 0xFFFFFFFFu) {   // 16 holes: one test
                    holes += 16; x += 12u; s4 += 3;
                    continue;
                }
                uint32_t v = *s4;
                if (v == 0xFFFFFFFFu) { holes += 4; continue; }
                uint16_t *d = drow + x;
                uintptr_t l = (uintptr_t)d & ~(uintptr_t)63;
                if (l != line) {
                    if (line) CBO_FLUSH(line);
                    line = l;
                }
                int reset = in_rows && x + 4u > vx0 && x < vx1;
                if (reset && x >= vx0 && x + 4u <= vx1) { *s4 = 0xFFFFFFFFu; reset = 0; }
                for (uint32_t k = 0; k < 4u; k++, v >>= 8) {
                    uint32_t c = v & 0xFFu;
                    if (c == M20_HOLE) holes++;
                    else {
                        d[k] = pal565[c];
                        if (reset && x + k >= vx0 && x + k < vx1) src[y * scr_w + x + k] = M20_HOLE;   // (the view's edge columns)
                    }
                }
            }
        }
        if (line) CBO_FLUSH(line);
        if (copied) cache_flush(dst, 2u * n);
        world = b;
    } else {   // doubled: every pixel, from scratch16 where there's a hole
        uint32_t *dst = (uint32_t *)disp[b];
        for (uint32_t y = 0; y < scr_h; y++) {
            uint8_t *srow = src + y * scr_w;
            const uint16_t *wrow = scratch16 + y * scr_w;
            uint32_t *drow = dst + y * scr_w;
            int in_rows = y >= vy0 && y < vy1;
            for (uint32_t x = 0; x < scr_w; x++) {
                uint32_t c = srow[x], v;
                if (c == M20_HOLE) { holes++; v = wrow[x]; }
                else {
                    v = pal565[c];
                    if (in_rows && x >= vx0 && x < vx1) srow[x] = M20_HOLE;
                }
                drow[x] = v | v << 16;
            }
        }
        cache_clean(dst, 4u * n);
        world = 0;
    }
    disp_fmt[b] = 1;
    has_holes = holes != 0;
    view_holes = engine;
}
#endif

void gr_update(void) {
    if (!screen_buf) return;
    int b = 0;
    while (b == shown || b == pending) b++;
#ifdef M9B_PROFILE
    extern uint32_t m9b_copy_cycles;
    uint32_t c0 = *(volatile uint32_t *)(M9B_TIMING + 0xCu);
#endif
#ifdef M20_ENGINE
    if (m20_engine_frame) {
        m20_engine_wait();
        m20_engine_frame = 0;
        if (disp_w == scr_w) b = eng_b;
        compose(b, 1);
    } else if (has_holes && world >= 0) {
        compose(b, 0);
    } else {
    disp_fmt[b] = 0;
    view_holes = 0;
#endif
    if (disp_w == scr_w) {
        memcpy(disp[b], screen_buf, scr_w * scr_h);
    } else {   // each pixel twice: four in, two words out
        const uint32_t *src = (const uint32_t *)screen_buf;
        uint32_t *dst = (uint32_t *)disp[b];
        for (uint32_t i = 0; i < scr_w * scr_h / 4u; i++) {
            uint32_t v = src[i];
            uint32_t lo = (v & 0xFFu) | (v & 0xFF00u) << 8, hi = (v >> 16 & 0xFFu) | (v >> 8 & 0xFF0000u);
            dst[2u * i] = lo | lo << 8;
            dst[2u * i + 1u] = hi | hi << 8;
        }
    }
#ifdef M20_ENGINE
    cache_flush(disp[b], disp_w * scr_h);   // (none of its lines left in the cache: compose)
    }
#else
    cache_clean(disp[b], disp_w * scr_h);
#endif
#ifdef M9B_PROFILE
    m9b_copy_cycles += *(volatile uint32_t *)(M9B_TIMING + 0xCu) - c0;
#endif
    uint32_t m = irq_off();
    pending = b;
    irq_restore(m);
#ifdef M20_HOST
    m20_host_frame();
#endif
#ifdef M9B_PROFILE
    // Every 5 s: frames, sound time, misaligned accesses emulated; every
    // 15 s the PC samples (../../core/runtime/trap.c).
    extern uint32_t sound_cycles, misaligned_traps;
    static uint32_t frames, t0, snd0, mis0, reports, cp0;
    uint32_t now = *(volatile uint32_t *)(M9B_TIMING + 0xCu);
    if (frames++ == 0) { t0 = now; snd0 = sound_cycles; mis0 = misaligned_traps; cp0 = m9b_copy_cycles; }
    else if (now - t0 >= 5u * CLOCK_HZ) {
        uint32_t dt = now - t0;
        printf("%lu.%lu fps, sound %lu%%, frame copy %lu%%, %lu misaligned\n",
               (unsigned long)((frames - 1) * (10ull * CLOCK_HZ) / dt / 10), (unsigned long)((frames - 1) * (10ull * CLOCK_HZ) / dt % 10),
               (unsigned long)((uint64_t)(sound_cycles - snd0) * 100 / dt),
               (unsigned long)((uint64_t)(m9b_copy_cycles - cp0) * 100 / dt), (unsigned long)(misaligned_traps - mis0));
#ifdef M9B_PERF
        {   // L1 bus counters (a PERF_COUNTERS bitstream, ../../core/rtl/soc.v)
            volatile uint32_t *perf = (volatile uint32_t *)M9B_PERF;
            static uint32_t p0[5];
            uint32_t p[5];
            for (int i = 0; i < 5; i++) p[i] = perf[i];
            printf("  data L1 bus %lu%% (%lu refills, %lu write-backs), fetch L1 bus %lu%% (%lu refills)\n",
                   (unsigned long)((uint64_t)(p[0] - p0[0]) * 100 / dt), (unsigned long)(p[2] - p0[2]), (unsigned long)(p[3] - p0[3]),
                   (unsigned long)((uint64_t)(p[1] - p0[1]) * 100 / dt), (unsigned long)(p[4] - p0[4]));
            for (int i = 0; i < 5; i++) p0[i] = p[i];
        }
#endif
        frames = 0;
        {
            extern unsigned int m9b_mask_in, m9b_mask_out, m9b_mask_sets;
            printf("  cockpit mask: %u frames, %u pixels asked, %u drawn\n", m9b_mask_sets, m9b_mask_in, m9b_mask_out);
            m9b_mask_in = m9b_mask_out = m9b_mask_sets = 0;
            extern unsigned int m9b_tmap_cycles, m9b_tmap_calls, m9b_tmap_pixels;
            printf("  tmap: %u%% of the time, %u calls, %u pixels, %u cycles/pixel\n",
                   (unsigned)((uint64_t)m9b_tmap_cycles * 100 / dt), m9b_tmap_calls, m9b_tmap_pixels,
                   m9b_tmap_pixels ? m9b_tmap_cycles / m9b_tmap_pixels : 0);
            m9b_tmap_cycles = m9b_tmap_calls = m9b_tmap_pixels = 0;
            extern unsigned int m9b_ph[4];
            printf("  render_frame %u%%, hud %u%%, cockpit+gauges %u%%, game_render_frame %u%% (the rest: game logic, gr_update)\n",
                   (unsigned)((uint64_t)m9b_ph[0] * 100 / dt), (unsigned)((uint64_t)m9b_ph[1] * 100 / dt),
                   (unsigned)((uint64_t)m9b_ph[2] * 100 / dt), (unsigned)((uint64_t)m9b_ph[3] * 100 / dt));
            m9b_ph[0] = m9b_ph[1] = m9b_ph[2] = m9b_ph[3] = 0;
            extern unsigned int m9b_draw_tmap_cycles, m9b_draw_tmap_calls;
            printf("  draw_tmap %u%%, %u polygons\n", (unsigned)((uint64_t)m9b_draw_tmap_cycles * 100 / dt), m9b_draw_tmap_calls);
            m9b_draw_tmap_cycles = m9b_draw_tmap_calls = 0;
#ifdef M20_ENGINE
            {   // the engine's counters (../../core/rtl/span_engine.v): pixels, texel misses, busy clocks
                volatile uint32_t *sp = (volatile uint32_t *)0x490000u;
                static uint32_t p0, mi0, b0;
                uint32_t pp = sp[21], mi = sp[22], bb = sp[23];
                printf("  engine %s: %u polygons, %u EDGE, %u spans (rows: %s), %u pixels, %u misses, busy %u%%, CPU waits %u%%\n",
                       m20_engine_enable ? "on" : "off", m20_engine_faces, m20_engine_edges, m20_engine_spans,
                       m20_engine_rows ? "the mapper's" : "EDGE", pp - p0, mi - mi0,
                       (unsigned)((uint64_t)(bb - b0) * 100 / dt), (unsigned)((uint64_t)m20_engine_wait_cycles * 100 / dt));
                printf("  CPU drawing composed under engine polygons: %u times, %u pixels, %u%% (with the waits)\n",
                       m20_flushes, m20_flush_px, (unsigned)((uint64_t)m20_flush_cycles * 100 / dt));
                p0 = pp; mi0 = mi; b0 = bb;
                m20_engine_faces = m20_engine_spans = m20_engine_edges = m20_engine_wait_cycles = 0;
                m20_flushes = m20_flush_px = m20_flush_cycles = 0;
            }
#endif
        }
#ifdef M9B_MEMPROF
        extern void m9b_memprof_report(void);
        m9b_memprof_report();
#endif
        if (++reports % 3u == 0) {
            extern void prof_report(void);
            prof_report();
        }
    }
#endif
}

int gr_set_mode(u_int32_t mode) {
    if (mode <= 0) return 0;
    uint32_t w = SM_W(mode), h = SM_H(mode);
    if (w > 640u || h > LINES || (w & 3u)) Error("Can't set %dx%d video mode\n", (int)w, (int)h);
    if (w != scr_w || h != scr_h) {
        uint32_t m = irq_off();
        pending = -1;
        shown = -1;
        irq_restore(m);
        free(screen_buf);
        for (int i = 0; i < NBUF; i++) free(disp[i]);
        uint32_t dw = w <= 320u ? 2u * w : w;
        screen_buf = aligned_alloc(64, (w * h + 63u) & ~63u);
#ifdef M20_ENGINE
        free(scratch16);
        scratch16 = NULL;
        world = -1;
        has_holes = 0;
        view_holes = 0;
        for (int i = 0; i < NBUF; i++) { disp[i] = aligned_alloc(256, (2u * dw * h + 255u) & ~255u); disp_fmt[i] = 0; }
#else
        for (int i = 0; i < NBUF; i++) disp[i] = aligned_alloc(256, (dw * h + 255u) & ~255u);
#endif
        if (!screen_buf || !disp[NBUF - 1]) Error("No memory for a %dx%d screen\n", (int)w, (int)h);
        memset(screen_buf, 0, w * h);
        scr_w = w;
        scr_h = h;
        disp_w = dw;
        for (uint32_t y = 0; y < LINES; y++) {
            VRAM_TABLE[y] = LINE_BLANK;
            row_of[y] = (uint16_t)(y * h / LINES);
        }
        uint32_t cols = 2u * dw;   // centred in the 1280 columns
        VIDEO_HWIN = (640u + cols / 2u) << 16 | (640u - cols / 2u);
        VIDEO_CTRL = 1;
    }
    memset(grd_curscreen, 0, sizeof(grs_screen));
    grd_curscreen->sc_mode = mode;
    grd_curscreen->sc_w = w;
    grd_curscreen->sc_h = h;
    grd_curscreen->sc_aspect = fixdiv(grd_curscreen->sc_w * 3, grd_curscreen->sc_h * 4);
    grd_curscreen->sc_canvas.cv_bitmap.bm_x = 0;
    grd_curscreen->sc_canvas.cv_bitmap.bm_y = 0;
    grd_curscreen->sc_canvas.cv_bitmap.bm_w = w;
    grd_curscreen->sc_canvas.cv_bitmap.bm_h = h;
    grd_curscreen->sc_canvas.cv_bitmap.bm_rowsize = w;
    grd_curscreen->sc_canvas.cv_bitmap.bm_type = BM_LINEAR;
    grd_curscreen->sc_canvas.cv_bitmap.bm_data = screen_buf;
    gr_set_current_canvas(NULL);
    gamefont_choose_game_font(w, h);
    return 0;
}

int gr_check_fullscreen(void) { return 1; }
int gr_toggle_fullscreen(void) { return 1; }

int gr_init(int mode) {
    if (gr_installed) return -1;
    MALLOC(grd_curscreen, grs_screen, 1);
    memset(grd_curscreen, 0, sizeof(grs_screen));
    int r = gr_set_mode(mode);
    if (r) return r;
    grd_curscreen->sc_canvas.cv_color = 0;
    grd_curscreen->sc_canvas.cv_drawmode = 0;
    grd_curscreen->sc_canvas.cv_font = NULL;
    grd_curscreen->sc_canvas.cv_font_fg_color = 0;
    grd_curscreen->sc_canvas.cv_font_bg_color = 0;
    gr_set_current_canvas(&grd_curscreen->sc_canvas);
    gr_installed = 1;
    return 0;
}

void gr_close(void) {
    if (gr_installed) {
        gr_installed = 0;
        free(grd_curscreen);
    }
}

// -------------------------------------------------------------------------
// Palette (as arch/sdl/gr.c, with gr_palette_gamma)
// -------------------------------------------------------------------------
static int last_r, last_g, last_b;
static ubyte shown_pal[768];   // what the hardware has (0..63, before gamma), for gr_palette_read

void gr_palette_clear(void) {
    static const ubyte black[768];
    set_colors(black, 0, 0, 0, 0);
    memset(shown_pal, 0, sizeof(shown_pal));
    gr_palette_faded_out = 1;
}

void gr_palette_step_up(int r, int g, int b) {
    if (gr_palette_faded_out) return;
    if (r == last_r && g == last_g && b == last_b) return;
    last_r = r; last_g = g; last_b = b;
    set_colors(gr_palette, gr_palette_gamma, r, g, b);
}

void gr_palette_load(ubyte *pal) {
    for (int i = 0; i < 768; i++) gr_current_pal[i] = pal[i] > 63 ? 63 : pal[i];
    set_colors(gr_current_pal, gr_palette_gamma, 0, 0, 0);
    memcpy(shown_pal, gr_current_pal, sizeof(shown_pal));
    gr_palette_faded_out = 0;
    init_computed_colors();
}

int gr_palette_fade_out(ubyte *pal, int nsteps, int allow_keys) {
    (void)allow_keys;
    if (gr_palette_faded_out) return 0;
    if (!pal) pal = gr_current_pal;
    ubyte step[768];
    for (int i = 0; i < 768; i++) gr_current_pal[i] = pal[i];
    for (int j = nsteps - 1; j >= 0; j--) {
        for (int i = 0; i < 768; i++) step[i] = (ubyte)((pal[i] + gr_palette_gamma) * j / nsteps);
        set_colors(step, 0, 0, 0, 0);
        wait_vblank();
    }
    memset(shown_pal, 0, sizeof(shown_pal));
    gr_palette_faded_out = 1;
    return 0;
}

int gr_palette_fade_in(ubyte *pal, int nsteps, int allow_keys) {
    (void)allow_keys;
    if (!gr_palette_faded_out) return 0;
    ubyte step[768];
    for (int i = 0; i < 768; i++) gr_current_pal[i] = pal[i];
    for (int j = 1; j <= nsteps; j++) {
        for (int i = 0; i < 768; i++) step[i] = (ubyte)((pal[i] + gr_palette_gamma) * j / nsteps);
        set_colors(step, 0, 0, 0, 0);
        wait_vblank();
    }
    gr_palette_load(pal);
    gr_palette_faded_out = 0;
    return 0;
}

void gr_palette_read(ubyte *pal) {
    memcpy(pal, shown_pal, 768);
}

// -------------------------------------------------------------------------
// Screenshots over the UART
// -------------------------------------------------------------------------
extern void m20_screenshot(uint32_t w, uint32_t h, const uint16_t *pal565,
                           const uint8_t *pixels, uint32_t stride);   // ../core/runtime/shot.c

extern void m20_screenshot16(uint32_t w, uint32_t h, const uint16_t *pixels, uint32_t stride);

void m9b_screenshot(void) {
#ifdef M20_ENGINE
    if (shown >= 0 && disp_fmt[shown]) {   // (doubled: as shown, twice as wide)
        m20_screenshot16(disp_w, scr_h, (const uint16_t *)disp[shown], disp_w);
        cache_flush(disp[shown], 2u * disp_w * scr_h);   // (read: out of the cache again)
        return;
    }
#endif
    const uint8_t *px = shown >= 0 ? disp[shown] : screen_buf;
    if (!px) return;
    // (a doubled display buffer: every other byte)
    if (shown >= 0 && disp_w != scr_w) px = screen_buf;
    m20_screenshot(scr_w, scr_h, (const uint16_t *)pal_words, px, scr_w);
}
