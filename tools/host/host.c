// A host (x86, 32-bit Linux) test harness for the port: the same game and
// port code as the board (port/*.c but m9b_posix.c), built with M20_HOST
// (make host), the span engine's drawing done by its C model
// (../core/firmware/span_emu.c).
//
// Memory: the program is linked at 0x800000 (-Ttext-segment) and its heap
// is an arena in its .bss the size of the board's (M20_HEAP, from the board
// ELF's __heap_start: the Makefile), so everything the engine reads or
// writes (frames, textures, lightmaps) is in the board's SDRAM window
// 0x800000..0xFFFFFF and the port's SDRAM_OFF(p) = p - 0x800000 holds (it
// is checked: m20_host_sdram_off). The I/O window (0x400000..0x7FFFFF) is
// plain memory at its own address, so the port's other register accesses
// land in it; the harness reads the video's line table and palette from it
// for the screenshots, and writes the USB keyboard's registers.
//
// Time is virtual, so runs are reproducible: CLOCK_CNT (m20_host_clock)
// goes on 1 us at each read, and each frame (gr_update) takes at least
// M20_FRAME_MS (default 50: 20 fps, about the board's). Each frame is shown
// at once (vblank_flip), waiting for a vertical blank takes 1/60 s, and the
// audio interrupt mixes the frame's audio halves (thrown away). With a
// window (below) the clock is the real one and the sound plays.
//
// usage: descent-host DATADIR OUTDIR [SCRIPT]
//   DATADIR holds descent.hog and descent.pig (the card's DESCENT/);
//   OUTDIR is the card's root: DESCENT links to DATADIR, the pilot files and
//   descent.cfg are written there, and the screenshots (NAME.ppm).
//   SCRIPT lines: "WHEN OP ARGS", WHEN a frame number (frames counted at
//   gr_update) or virtual milliseconds with "ms" (e.g. 2500ms; menus that
//   wait without drawing count no frames). OPs:
//     key HID [MS]    press a USB key (HID usage, hex with 0x), released MS
//                     (default 100) virtual ms later
//     down HID / up HID
//     uart TEXT       bytes to the UART, with C escapes (\r \e \x12 ...):
//                     the terminal's keys (arrows as \e[A, Ctrl-R \x12
//                     EDGE/rows, Ctrl-K \x0b the engine off/on)
//     shot NAME       the picture shown now to OUTDIR/NAME.ppm
//     sdlkey HID [MS] as key, but through the window's key handling (an
//                     SDL key event pushed; plain key without a window)
//     quit
//   '#' starts a comment.
// Environment: M20_FRAMES=N quits after frame N; M20_SHOTS=a,b,... saves
// frames a, b, ... as fNNNNN.ppm; M20_FRAME_MS=n; M20_SHOT_FULL=1 saves the
// whole 1280 x 720 picture instead of the game's resolution.
//
// The window (built in when SDL2 for i386 is there: make host SDL=1, the
// default then): M20_WINDOW=1 opens it, M20_WINDOW=0 never; unset, it opens
// when there's no SCRIPT, M20_FRAMES or M20_SHOTS (and the run stays
// headless if it can't). It shows the whole 1280 x 720 picture (the line
// table and palette, as the screenshots), scaled to the window, and the
// keys are the USB keyboard's (SDL's scancodes are the HID usages, the
// modifiers its modifier byte; 4 keys at once, as the hardware reports).
// F12 saves the picture (OUTDIR/winNNNN.ppm), F11 is the terminal's Ctrl-K
// (the span engine off/on) and Shift-F11 its Ctrl-R (EDGE or rows), on the
// UART. The sound plays (M20_AUDIO=0: not). With a window the clock is the
// real one (M20_CLOCK=virtual or real chooses), and each frame takes at
// least M20_FRAME_MS (default 16 then: up to 60 fps, the video's rate).
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <glob.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifdef M20_SDL
#define SDL_MAIN_HANDLED
#include <SDL.h>
#endif

#include "m9b_map.h"
#include "clock.h"
#include "span_emu.h"
#include "gr.h"

#define IO_SIZE       0x00400000u
#define REG(a)        (*(volatile uint32_t *)(uintptr_t)(a))
#define VRAM_PALETTE  ((volatile uint32_t *)(uintptr_t)(M9B_VRAM + 0x800u))
#define VRAM_TABLE    ((volatile uint32_t *)(uintptr_t)(M9B_VRAM + 0xA00u))
#define VIDEO_HWIN    REG(M9B_CTRL + 0x18u)
#define AUDIO_CTRL    REG(M9B_CTRL + 0xCu)
#define USB(p, o)     REG(M9B_USB + 0x20u * (p) + (o))
#define SDRAM_BASE    0x800000u
#define SDRAM_END     0x1000000u

#ifndef M20_HEAP
#define M20_HEAP 0x540000u
#endif

extern void vblank_flip(void);
extern void sound_irq(unsigned int pending);
extern char _end[];

static uint64_t vclock;                 // CLOCK_CNT, 64 bits
static uint64_t frame_cycles = 50u * CLOCK_PER_MS, next_frame, next_audio;
static unsigned frame_no;
static unsigned max_frames;
static const char *out_dir = ".";
static int shot_full;
static unsigned *shot_frames, nshot_frames;

static unsigned vms(void) { return (unsigned)(vclock / CLOCK_PER_MS); }

// -------------------------------------------------------------------------
// The I/O window
// -------------------------------------------------------------------------
__attribute__((constructor)) static void map_io(void) {
    void *p = mmap((void *)(uintptr_t)M9B_IO_BASE, IO_SIZE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != (void *)(uintptr_t)M9B_IO_BASE) {
        perror("host: mapping the I/O window at 0x400000");
        exit(1);
    }
}

uint32_t m20_host_sdram_off(const void *p) {
    uintptr_t a = (uintptr_t)p;
    if (a < SDRAM_BASE || a >= SDRAM_END) {
        fprintf(stderr, "host: SDRAM_OFF(%p): outside the SDRAM window 0x800000..0xFFFFFF (frame %u)\n", p, frame_no);
        abort();
    }
    return (uint32_t)(a - SDRAM_BASE);
}

// -------------------------------------------------------------------------
// The heap: first fit over an arena the board's size, 8-byte headers
// (size with bit 0 = in use, the previous block's size), coalescing.
// aligned_alloc puts a shim (an even magic, the block's pointer) before
// its pointer.
// -------------------------------------------------------------------------
typedef struct { uint32_t size, prev; } blk_t;
static uint8_t arena[M20_HEAP] __attribute__((aligned(4096)));
static int arena_ready;
static size_t heap_use, heap_peak;
static unsigned heap_refused;
#define ALIGN_MAGIC 0xA11C0DE0u

static blk_t *blk_next(blk_t *b) {
    uint8_t *n = (uint8_t *)b + (b->size & ~7u);
    return n < arena + (M20_HEAP & ~7u) ? (blk_t *)n : NULL;
}

static void *arena_alloc(size_t size) {
    if (!arena_ready) {
        blk_t *b = (blk_t *)arena;
        b->size = M20_HEAP & ~7u;
        b->prev = 0;
        arena_ready = 1;
    }
    if (size > M20_HEAP) goto refuse;
    uint32_t need = (uint32_t)((size + sizeof(blk_t) + 7u) & ~7u);
    for (blk_t *b = (blk_t *)arena; b; b = blk_next(b)) {
        if ((b->size & 1u) || b->size < need) continue;
        if (b->size - need >= 64u) {
            blk_t *rest = (blk_t *)((uint8_t *)b + need);
            rest->size = b->size - need;
            rest->prev = need;
            blk_t *after = blk_next(rest);
            if (after) after->prev = rest->size;
            b->size = need;
        }
        b->size |= 1u;
        heap_use += b->size & ~7u;
        if (heap_use > heap_peak) heap_peak = heap_use;
        void *p = b + 1;
        memset(p, 0xA5, (b->size & ~7u) - sizeof(blk_t));   // (the board's heap isn't cleared)
        return p;
    }
refuse:
    if (heap_refused++ < 20)
        printf("[host] malloc(%u) refused: %u KB of %u KB in use\n", (unsigned)size, (unsigned)(heap_use >> 10), M20_HEAP >> 10);
    return NULL;
}

static int in_arena(const void *p) { return (const uint8_t *)p >= arena && (const uint8_t *)p < arena + M20_HEAP; }

extern void __real_free(void *p);
void __wrap_free(void *p) {
    if (!p) return;
    if (!in_arena(p)) { __real_free(p); return; }   // (the C library's own)
    uint32_t *w = (uint32_t *)p - 2;
    if (w[0] == ALIGN_MAGIC) p = (void *)(uintptr_t)w[1];
    blk_t *b = (blk_t *)p - 1;
    if (!(b->size & 1u)) { fprintf(stderr, "host: free(%p) of a free block\n", p); abort(); }
    b->size &= ~1u;
    heap_use -= b->size;
    blk_t *n = blk_next(b);
    if (n && !(n->size & 1u)) {
        b->size += n->size;
        blk_t *nn = blk_next(b);
        if (nn) nn->prev = b->size;
    }
    if (b->prev) {
        blk_t *pb = (blk_t *)((uint8_t *)b - b->prev);
        if (!(pb->size & 1u)) {
            pb->size += b->size;
            blk_t *nn = blk_next(pb);
            if (nn) nn->prev = pb->size;
        }
    }
}

void *__wrap_malloc(size_t n) { return arena_alloc(n); }

void *__wrap_calloc(size_t n, size_t m) {
    void *p = arena_alloc(n * m);
    if (p) memset(p, 0, n * m);
    return p;
}

void *__wrap_aligned_alloc(size_t a, size_t n) {
    if (a <= 8) return arena_alloc(n);
    uint8_t *p = arena_alloc(n + a + 8);
    if (!p) return NULL;
    uint8_t *q = (uint8_t *)(((uintptr_t)p + 8 + a - 1) & ~(uintptr_t)(a - 1));
    ((uint32_t *)q)[-2] = ALIGN_MAGIC;
    ((uint32_t *)q)[-1] = (uint32_t)(uintptr_t)p;
    return q;
}

void *__wrap_realloc(void *p, size_t n) {
    if (!p) return arena_alloc(n);
    if (!in_arena(p)) { fprintf(stderr, "host: realloc of a pointer not from the arena\n"); abort(); }
    blk_t *b = (blk_t *)p - 1;
    size_t have = (b->size & ~7u) - sizeof(blk_t);
    if (have >= n) return p;
    void *q = arena_alloc(n);
    if (q) {
        memcpy(q, p, have);
        __wrap_free(p);
    }
    return q;
}

char *__wrap_strdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = arena_alloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

// -------------------------------------------------------------------------
// glob, as the board's (port/m9b_posix.c): * and ? in the last part only,
// case-insensitive
// -------------------------------------------------------------------------
static int match(const char *p, const char *s) {
    for (; *p; p++, s++) {
        if (*p == '*') {
            for (const char *t = s;; t++) {
                if (match(p + 1, t)) return 1;
                if (!*t) return 0;
            }
        }
        if (!*s) return 0;
        if (*p != '?' && tolower((unsigned char)*p) != tolower((unsigned char)*s)) return 0;
    }
    return !*s;
}

int __wrap_glob(const char *pattern, int flags, int (*errfunc)(const char *, int), glob_t *g) {
    (void)flags; (void)errfunc;
    memset(g, 0, sizeof(*g));
    const char *slash = strrchr(pattern, '/');
    char dir[256] = "";
    const char *pat = pattern;
    if (slash) {
        size_t n = (size_t)(slash - pattern);
        if (n >= sizeof(dir)) return GLOB_NOMATCH;
        memcpy(dir, pattern, n);
        dir[n] = 0;
        pat = slash + 1;
    }
    DIR *d = opendir(*dir ? dir : ".");
    if (!d) return GLOB_NOMATCH;
    size_t cap = 0;
    struct dirent *e;
    char *names[256];
    int nn = 0;
    while ((e = readdir(d)) && nn < 256)
        if (e->d_type != DT_DIR && match(pat, e->d_name)) names[nn++] = strdup(e->d_name);
    closedir(d);
    for (int i = 1; i < nn; i++)   // (sorted: readdir's order isn't reproducible)
        for (int j = i; j > 0 && strcmp(names[j - 1], names[j]) > 0; j--) { char *t = names[j]; names[j] = names[j - 1]; names[j - 1] = t; }
    for (int i = 0; i < nn; i++) {
        if (g->gl_pathc + 1 >= cap) {
            cap = cap ? 2 * cap : 16;
            g->gl_pathv = __wrap_realloc(g->gl_pathv, sizeof(char *) * cap);
        }
        size_t len = strlen(dir) + 1 + strlen(names[i]) + 1;
        char *path = arena_alloc(len);
        snprintf(path, len, "%s%s%s", dir, *dir ? "/" : "", names[i]);
        free(names[i]);
        g->gl_pathv[g->gl_pathc++] = path;
        g->gl_pathv[g->gl_pathc] = NULL;
    }
    return g->gl_pathc ? 0 : GLOB_NOMATCH;
}

void __wrap_globfree(glob_t *g) {
    for (size_t i = 0; i < g->gl_pathc; i++) __wrap_free(g->gl_pathv[i]);
    __wrap_free(g->gl_pathv);
    g->gl_pathv = NULL;
    g->gl_pathc = 0;
}

// -------------------------------------------------------------------------
// Screenshots: the picture as the video hardware makes it from the line
// table and palette (the frame shown), at the game's resolution (each
// screen pixel's first picture pixel) or 1280 x 720
// -------------------------------------------------------------------------
static uint32_t rgb565_to_888(uint32_t c) {
    uint32_t r = c >> 11 & 31u, g = c >> 5 & 63u, b = c & 31u;
    return (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
}

static void picture(uint32_t *pic) {   // 1280 x 720
    uint32_t hw = VIDEO_HWIN, l = hw & 0xFFFFu, r = hw >> 16;
    for (uint32_t y = 0; y < 720u; y++) {
        uint32_t e = VRAM_TABLE[y], type = e >> 22 & 3u, dbl = e >> 28 & 1u;
        uint32_t off = (e & 0x7FFFu) << 8 | (e >> 15 & 0x7Fu) * 2u;
        const uint8_t *src = (const uint8_t *)(uintptr_t)(SDRAM_BASE + off);
        for (uint32_t x = 0; x < 1280u; x++) {
            uint32_t c = 0;
            if (type && x >= l && x < r) {
                uint32_t i = dbl ? (x - l) / 2u : x - l;
                if (type == 2u) {
                    uint32_t k = src[i];
                    c = rgb565_to_888(VRAM_PALETTE[k / 2u] >> (16u * (k & 1u)) & 0xFFFFu);
                } else if (type == 1u)
                    c = rgb565_to_888(((const uint16_t *)src)[i]);
            }
            pic[y * 1280u + x] = c;
        }
    }
}

static void screenshot(const char *name) {
    static uint32_t *pic;   // (the C library's memory, not the game's)
    extern void *__real_malloc(size_t n);
    if (!pic) pic = __real_malloc(4u * 1280u * 720u);
    picture(pic);
    int w = 1280, h = 720, fx = 1, fy = 1;
    if (!shot_full && grd_curscreen && grd_curscreen->sc_w > 0 && grd_curscreen->sc_h > 0 &&
        1280 % grd_curscreen->sc_w == 0 && 720 % grd_curscreen->sc_h == 0) {
        w = grd_curscreen->sc_w; h = grd_curscreen->sc_h;
        fx = 1280 / w; fy = 720 / h;
    }
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s.ppm", out_dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return; }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t c = pic[y * fy * 1280 + x * fx];
            uint8_t rgb[3] = {(uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c};
            fwrite(rgb, 1, 3, f);
        }
    fclose(f);
    printf("[host frame %u, %u ms] shot %s\n", frame_no, vms(), path);
}

// -------------------------------------------------------------------------
// Script
// -------------------------------------------------------------------------
enum { DOWN, UP, UART, SHOT, QUIT, SDLDOWN, SDLUP };
typedef struct { unsigned when; int op, a; char *text; } step_t;
typedef struct { step_t *v; int n, next; } queue_t;
static queue_t by_frame, by_ms;
static uint8_t uart_q[4096];
static unsigned uart_head, uart_tail;
static uint8_t held[4];

// (the harness's own memory from the C library, not the game's heap)
extern void *__real_malloc(size_t n);
extern void *__real_realloc(void *p, size_t n);

static void push(queue_t *q, step_t s) {
    q->v = __real_realloc(q->v, sizeof(step_t) * (size_t)(q->n + 1));
    int i = q->n++;
    while (i > 0 && q->v[i - 1].when > s.when) { q->v[i] = q->v[i - 1]; i--; }   // (stable)
    q->v[i] = s;
}

static char *unescape(const char *s, int *len) {   // (\x00 counts: the length)
    char *o = __real_malloc(strlen(s) + 1), *d = o;
    while (*s) {
        if (*s != '\\') { *d++ = *s++; continue; }
        s++;
        switch (*s) {
        case 'r': *d++ = '\r'; s++; break;
        case 'n': *d++ = '\n'; s++; break;
        case 'e': *d++ = 27; s++; break;
        case 's': *d++ = ' '; s++; break;
        case '\\': *d++ = '\\'; s++; break;
        case 'x': { unsigned v; int k; if (sscanf(s + 1, "%2x%n", &v, &k) == 1) { *d++ = (char)v; s += 1 + k; } break; }
        default: if (*s) *d++ = *s++;
        }
    }
    *d = 0;
    *len = (int)(d - o);
    return o;
}

static void load_script(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); exit(1); }
    char line[1024];
    int ln = 0;
    while (fgets(line, sizeof(line), f)) {
        ln++;
        char *h = strchr(line, '#');
        if (h) *h = 0;
        char when[32], op[32], rest[900] = "";
        int n = sscanf(line, "%31s %31s %899[^\n]", when, op, rest);
        if (n < 2) continue;
        char *end;
        unsigned t = (unsigned)strtoul(when, &end, 0);
        queue_t *q = !strcmp(end, "ms") ? &by_ms : !*end ? &by_frame : NULL;
        if (!q) { fprintf(stderr, "%s:%d: bad time '%s'\n", path, ln, when); exit(1); }
        step_t s = {t, 0, 0, NULL};
        if (!strcmp(op, "key") || !strcmp(op, "down") || !strcmp(op, "up") || !strcmp(op, "sdlkey")) {
            unsigned rel = 100;
            int sdl = !strcmp(op, "sdlkey");
            sscanf(rest, "%i %u", &s.a, &rel);
            s.op = sdl ? SDLDOWN : !strcmp(op, "up") ? UP : DOWN;
            push(q, s);
            if (!strcmp(op, "key") || sdl) {   // the release, MS later (ms) or MS/frame time later (frames)
                step_t r = s;
                r.op = sdl ? SDLUP : UP;
                if (q == &by_ms) r.when = t + rel;
                else r.when = t + (rel * CLOCK_PER_MS + frame_cycles - 1) / frame_cycles;
                push(q, r);
            }
            continue;
        }
        if (!strcmp(op, "uart")) {
            char *e = rest + strlen(rest);
            while (e > rest && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) *--e = 0;
            s.op = UART; s.text = unescape(rest, &s.a);
        } else if (!strcmp(op, "shot")) {
            s.op = SHOT; s.text = __real_malloc(strlen(rest) + 1); strcpy(s.text, rest);
            char *e = strpbrk(s.text, " \t\r");
            if (e) *e = 0;
        } else if (!strcmp(op, "quit")) s.op = QUIT;
        else { fprintf(stderr, "%s:%d: unknown '%s'\n", path, ln, op); exit(1); }
        push(q, s);
    }
    fclose(f);
}

// The window's keys (HID usages, in the order pressed) and modifiers
static uint8_t win_keys[8], win_mods;
static unsigned nwin_keys;

static void report_keys(void) {
    uint8_t k[4];   // the script's, then the window's in the free places
    memcpy(k, held, 4);
    for (unsigned w = 0, i = 0; w < nwin_keys && i < 4; i++)
        if (!k[i]) k[i] = win_keys[w++];
    USB(0, 0x04) = win_mods | (uint32_t)k[0] << 8 | (uint32_t)k[1] << 16 | (uint32_t)k[2] << 24;
    USB(0, 0x08) = k[3];
    USB(0, 0x00) = 1u | ((USB(0, 0x00) >> 8) + 1u & 0xFFu) << 8;   // a keyboard, the next report
}

static void quit(void);
static int window;
static int window_push_key(int hid, int down);

static void do_step(step_t *s) {
    if ((s->op == SDLDOWN || s->op == SDLUP) && window_push_key(s->a, s->op == SDLDOWN)) return;
    switch (s->op) {
    case SDLDOWN:   // (no window: as down and up)
    case DOWN:
        for (int i = 0; i < 4; i++) if (!held[i]) { held[i] = (uint8_t)s->a; break; }
        report_keys();
        break;
    case UP:
    case SDLUP:
        for (int i = 0; i < 4; i++) if (held[i] == s->a) held[i] = 0;
        report_keys();
        break;
    case UART:
        for (const char *c = s->text; c < s->text + s->a; c++) {
            uart_q[uart_tail % sizeof(uart_q)] = (uint8_t)*c;
            uart_tail++;
        }
        break;
    case SHOT:
        screenshot(s->text);
        break;
    case QUIT:
        quit();
    }
}

static void run_queue(queue_t *q, unsigned now) {
    while (q->next < q->n && q->v[q->next].when <= now) do_step(&q->v[q->next++]);
}

// -------------------------------------------------------------------------
// The real clock (with a window): CLOCK_CNT the time since the start
// -------------------------------------------------------------------------
static int real_clock;
static uint64_t real_t0;

static uint64_t real_ticks(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * CLOCK_HZ + (uint64_t)ts.tv_nsec * CLOCK_PER_US / 1000u - real_t0;
}

static void window_idle(void);

static void real_now(void) {
    uint64_t t = real_ticks();
    if (t > vclock) vclock = t;
}

static void sleep_until(uint64_t t) {   // (the window kept alive meanwhile)
    for (;;) {
        real_now();
        window_idle();
        if (vclock >= t) return;
        uint64_t d = t - vclock;
        if (d > 5u * CLOCK_PER_MS) d = 5u * CLOCK_PER_MS;
        struct timespec ts = {0, (long)(d * 1000u / CLOCK_PER_US)};
        nanosleep(&ts, NULL);
    }
}

// -------------------------------------------------------------------------
// The SDL window and sound
// -------------------------------------------------------------------------
static void uart_push(const char *s) {
    for (; *s; s++) {
        uart_q[uart_tail % sizeof(uart_q)] = (uint8_t)*s;
        uart_tail++;
    }
}

#ifdef M20_SDL
static SDL_Window *win;
static SDL_Renderer *ren;
static SDL_Texture *tex;
static uint32_t *win_pic;
static uint64_t win_polled;
static SDL_AudioDeviceID audio_dev;
static unsigned win_shots;

static void window_close(void) {
    if (audio_dev) SDL_CloseAudioDevice(audio_dev);
    SDL_Quit();
}

static int window_open(int audio) {
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "host: no window: %s\n", SDL_GetError());
        SDL_Quit();   // (its SIGINT and SIGTERM handlers gone again)
        return 0;
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    win = SDL_CreateWindow("Descent (m20 host)", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1280, 720,
                           SDL_WINDOW_RESIZABLE);
    if (win) ren = SDL_CreateRenderer(win, -1, 0);
    if (ren) tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGB888, SDL_TEXTUREACCESS_STREAMING, 1280, 720);
    if (!tex) {
        fprintf(stderr, "host: no window: %s\n", SDL_GetError());
        SDL_Quit();
        return 0;
    }
    SDL_RenderSetLogicalSize(ren, 1280, 720);
    extern void *__real_malloc(size_t n);
    win_pic = __real_malloc(4u * 1280u * 720u);
    memset(win_pic, 0, 4u * 1280u * 720u);
    if (audio && SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
        SDL_AudioSpec want = {0}, have;
        want.freq = 48000;
        want.format = AUDIO_S16LSB;
        want.channels = 2;
        want.samples = 512;
        audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
        if (audio_dev) SDL_PauseAudioDevice(audio_dev, 0);
    }
    if (audio && !audio_dev) fprintf(stderr, "host: no sound: %s\n", SDL_GetError());
    atexit(window_close);
    return 1;
}

// A half of the audio engine's (256 frames, 48 kHz 16-bit stereo) to the
// sound device: 60 ms of silence first after running dry, none past 200 ms
static void audio_half(int half) {
    if (!audio_dev) return;
    const void *p = (const void *)(uintptr_t)(M9B_PSRAM_BASE + REG(M9B_CTRL + 0x10u + 4u * (uint32_t)half));
    uint32_t q = SDL_GetQueuedAudioSize(audio_dev);
    if (q > 48000u * 4u / 5u) return;
    if (q == 0) {
        static const uint32_t silence[2880];
        SDL_QueueAudio(audio_dev, silence, sizeof(silence));
    }
    SDL_QueueAudio(audio_dev, p, 256u * 4u);
}

static void win_key(int hid, int down) {
    if (hid >= 0xE0 && hid <= 0xE7) {
        uint8_t b = (uint8_t)(1u << (hid - 0xE0));
        win_mods = down ? win_mods | b : win_mods & ~b;
    } else {
        unsigned i = 0;
        while (i < nwin_keys && win_keys[i] != hid) i++;
        if (down && i == nwin_keys && nwin_keys < sizeof(win_keys)) win_keys[nwin_keys++] = (uint8_t)hid;
        if (!down && i < nwin_keys) {
            memmove(win_keys + i, win_keys + i + 1, nwin_keys - i - 1);
            nwin_keys--;
        }
    }
    report_keys();
}

static void window_events(void) {
    win_polled = vclock;
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) quit();
        if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_FOCUS_LOST && (nwin_keys || win_mods)) {
            nwin_keys = 0;   // (nothing held while away)
            win_mods = 0;
            report_keys();
        }
        if (e.type != SDL_KEYDOWN && e.type != SDL_KEYUP) continue;
        int down = e.type == SDL_KEYDOWN, sc = e.key.keysym.scancode;
        if (down && e.key.repeat) continue;   // (the game repeats keys itself)
        if (sc == SDL_SCANCODE_F12) {
            if (down) {
                char name[32];
                snprintf(name, sizeof(name), "win%04u", win_shots++);
                screenshot(name);
            }
        } else if (sc == SDL_SCANCODE_F11) {
            if (down) uart_push(e.key.keysym.mod & KMOD_SHIFT ? "\x12" : "\x0b");
        } else if (sc >= 4 && sc <= 0xE7)
            win_key(sc, down);
    }
}

static void window_present(void) {
    picture(win_pic);
    SDL_UpdateTexture(tex, NULL, win_pic, 1280 * 4);
    SDL_RenderClear(ren);
    SDL_RenderCopy(ren, tex, NULL, NULL);
    SDL_RenderPresent(ren);
    window_events();
}

static void window_idle(void) {
    if (window && vclock - win_polled >= 5u * CLOCK_PER_MS) window_events();
}

static int window_push_key(int hid, int down) {
    if (!window) return 0;
    SDL_Event e;
    memset(&e, 0, sizeof(e));
    e.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    e.key.state = down ? SDL_PRESSED : SDL_RELEASED;
    e.key.keysym.scancode = (SDL_Scancode)hid;
    e.key.keysym.sym = SDL_GetKeyFromScancode((SDL_Scancode)hid);
    SDL_PushEvent(&e);
    window_events();   // (now, as the script's other keys)
    return 1;
}
#else
static int window_open(int audio) {
    (void)audio;
    fprintf(stderr, "host: built without SDL (make host SDL=1, with SDL2 for i386): no window\n");
    return 0;
}
static void audio_half(int half) { (void)half; }
static void window_present(void) {}
static void window_idle(void) {}
static int window_push_key(int hid, int down) { (void)hid; (void)down; return 0; }
#endif

// -------------------------------------------------------------------------
// The hardware's side
// -------------------------------------------------------------------------
uint32_t m20_host_clock(void) {
    if (real_clock) {
        real_now();
        window_idle();
    } else
        vclock += CLOCK_PER_US;
    if (by_ms.next < by_ms.n) run_queue(&by_ms, vms());
    return (uint32_t)vclock;
}

uint32_t m20_host_clock_peek(void) { return (uint32_t)vclock; }

uint32_t m20_host_uart_rx(void) {
    if (uart_head == uart_tail) return 0;
    uint32_t c = uart_q[uart_head % sizeof(uart_q)];
    uart_head++;
    return c | 0x100u;   // (UART_RX_VALID)
}

void m20_host_vblank(void) {
    if (real_clock) sleep_until((vclock / (CLOCK_HZ / 60u) + 1u) * (CLOCK_HZ / 60u));
    else vclock += CLOCK_HZ / 60u;
    vblank_flip();
    if (window) window_present();
}

void m20_host_frame(void) {
    frame_no++;
    if (real_clock) {
        real_now();
        next_frame += frame_cycles;
        if (vclock < next_frame) sleep_until(next_frame);
        else next_frame = vclock;
    } else {
        next_frame += frame_cycles;
        if (vclock < next_frame) vclock = next_frame;
        else next_frame = vclock;
    }
    vblank_flip();
    if (window) window_present();
    // the audio interrupts of the frame's time (256 frames at 48 kHz each;
    // with the real clock exactly 48 kHz, a late start skipped)
    static int half;
    uint64_t period = real_clock ? (uint64_t)CLOCK_HZ * 256u / 48000u : CLOCK_HZ / 187u;
    if (!next_audio) next_audio = vclock;
    if (real_clock && next_audio + 16u * period < vclock) next_audio = vclock - 4u * period;
    while (next_audio + period <= vclock) {
        next_audio += period;
        if (AUDIO_CTRL) {
            sound_irq(half ? 4u : 2u);
            if (window) audio_half(half);
        }
        half ^= 1;
    }
    run_queue(&by_ms, vms());
    run_queue(&by_frame, frame_no);
    for (unsigned i = 0; i < nshot_frames; i++)
        if (shot_frames[i] == frame_no) {
            char name[32];
            snprintf(name, sizeof(name), "f%05u", frame_no);
            screenshot(name);
        }
    if (max_frames && frame_no >= max_frames) quit();
}

static void report(void) {
    printf("[host] frame %u, %u ms; heap peak %u KB of %u KB, %u refused\n", frame_no, vms(),
           (unsigned)(heap_peak >> 10), M20_HEAP >> 10, heap_refused);
    printf("[host] span_emu: %u spans, %u pixels (%u processed), %u EDGE, %u lightmaps, %u zero spans, %u z layout, %u z stale\n",
           span_emu_stats.spans, span_emu_stats.pixels, span_emu_stats.pixels_in, span_emu_stats.edges,
           span_emu_stats.lightmaps, span_emu_stats.zero_spans, span_emu_stats.z_layout, span_emu_stats.z_stale);
    fflush(stdout);
}

static void quit(void) {
    printf("[host] quit\n");
    exit(0);
}

// The board's UART screenshots (../core/runtime/shot.c): none here
void m20_screenshot(uint32_t w, uint32_t h, const uint16_t *pal565, const uint8_t *pixels, uint32_t stride) {
    (void)w; (void)h; (void)pal565; (void)pixels; (void)stride;
}
void m20_screenshot16(uint32_t w, uint32_t h, const uint16_t *pixels, uint32_t stride) {
    (void)w; (void)h; (void)pixels; (void)stride;
}

extern int __real_main(int argc, char **argv);
int __wrap_main(int argc, char **argv) {
    if (argc < 3 || argc > 4) {
        fprintf(stderr, "usage: %s DATADIR OUTDIR [SCRIPT]  (M20_WINDOW=1: a window, see tools/host/host.c)\n", argv[0]);
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    if ((uintptr_t)arena < SDRAM_BASE || (uintptr_t)_end > SDRAM_END) {
        fprintf(stderr, "host: the image and heap (0x%x..%p) don't fit the SDRAM window 0x800000..0xFFFFFF\n",
                SDRAM_BASE, (void *)_end);
        return 1;
    }
    printf("[host] image 0x800000..%p, heap %p..%p (%u KB), free to 0x1000000: %u KB\n", (void *)arena, (void *)arena,
           (void *)(arena + M20_HEAP), M20_HEAP >> 10, (unsigned)((SDRAM_END - (uintptr_t)_end) >> 10));
    const char *e;
    if ((e = getenv("M20_FRAME_MS"))) frame_cycles = (uint64_t)atoi(e) * CLOCK_PER_MS;
    if ((e = getenv("M20_FRAMES"))) max_frames = (unsigned)atoi(e);
    if ((e = getenv("M20_SHOT_FULL"))) shot_full = atoi(e);
    if ((e = getenv("M20_SHOTS"))) {
        for (const char *p = e; *p;) {
            char *end;
            unsigned v = (unsigned)strtoul(p, &end, 0);
            if (end == p) break;
            shot_frames = __real_realloc(shot_frames, sizeof(unsigned) * (nshot_frames + 1));
            shot_frames[nshot_frames++] = v;
            p = *end ? end + 1 : end;
        }
    }
    char *data = realpath(argv[1], NULL);
    if (!data) { perror(argv[1]); return 1; }
    mkdir(argv[2], 0777);
    out_dir = realpath(argv[2], NULL);
    if (!out_dir) { perror(argv[2]); return 1; }
    if (argc == 4) load_script(argv[3]);
    // the window: M20_WINDOW=1, or unset without a script, M20_FRAMES or M20_SHOTS
    int want = (e = getenv("M20_WINDOW")) ? atoi(e) : -1;
    if (want < 0) want = argc == 3 && !max_frames && !nshot_frames ? 2 : 0;   // (2: if it can)
    if (want) {
        window = window_open(!(e = getenv("M20_AUDIO")) || atoi(e));
        if (!window && want == 1) return 1;
    }
    real_clock = window;
    if ((e = getenv("M20_CLOCK"))) real_clock = !strcmp(e, "real");
    if (real_clock) {
        real_t0 = 0;
        real_t0 = real_ticks();
        if (!getenv("M20_FRAME_MS")) frame_cycles = 16u * CLOCK_PER_MS;
    }
    if (window) printf("[host] window, %s clock\n", real_clock ? "real" : "virtual");
    char link[1200];
    snprintf(link, sizeof(link), "%s/DESCENT", out_dir);
    struct stat st;
    if (lstat(link, &st) == 0) {
        if (S_ISLNK(st.st_mode)) unlink(link);
        else { fprintf(stderr, "host: %s exists and isn't a link\n", link); return 1; }
    }
    if (symlink(data, link)) { perror(link); return 1; }
    if (chdir(out_dir)) { perror(out_dir); return 1; }
    span_emu_init((void *)(uintptr_t)SDRAM_BASE);
    USB(0, 0x00) = 1u;   // a keyboard on port 0
    atexit(report);
    static char *no_args[] = {NULL};   // (as picolibc starts main on the board: the built-in options)
    return __real_main(0, no_args);
}

// picolibc's strupr and strlwr (d1x's include/strutil.h)
char *strupr(char *s) {
    for (char *p = s; *p; p++) *p = (char)toupper((unsigned char)*p);
    return s;
}
char *strlwr(char *s) {
    for (char *p = s; *p; p++) *p = (char)tolower((unsigned char)*p);
    return s;
}

// Time as the board has it (port/m9b_posix.c: from CLOCK_CNT), virtual here
// (or the real clock's)
int __wrap_usleep(useconds_t us) {
    if (real_clock) sleep_until(vclock + (uint64_t)us * CLOCK_PER_US);
    else vclock += (uint64_t)us * CLOCK_PER_US;
    if (by_ms.next < by_ms.n) run_queue(&by_ms, vms());
    return 0;
}
int __wrap_gettimeofday(struct timeval *tv, void *tz) {
    (void)tz;
    m20_host_clock();
    tv->tv_sec = (time_t)(vclock / CLOCK_HZ);
    tv->tv_usec = (suseconds_t)(vclock % CLOCK_HZ / CLOCK_PER_US);
    return 0;
}
clock_t __wrap_clock(void) { m20_host_clock(); return (clock_t)(vclock / (CLOCK_HZ / CLOCKS_PER_SEC)); }
time_t __wrap_time(time_t *t) {
    time_t v = (time_t)(vclock / CLOCK_HZ);
    if (t) *t = v;
    return v;
}

// strcpy a byte at a time from the front, as the board's: D1X copies
// overlapping strings (main/text.c's strcpy(p + 1, p + 2)), which glibc's
// doesn't do (built with -fno-builtin-strcpy)
char *__wrap_strcpy(char *d, const char *s) {
    char *r = d;
    while ((*d++ = *s++)) {}
    return r;
}
