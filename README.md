# Descent on the m20 SoC

Descent 1 as a program for the SoC in `../core`: D1X Rebirth 0.40 (2006),
which is Parallax's Descent 1.5 source release with its assembly rewritten
in C and a platform layer split out, built for the shareware data. It runs
from SDRAM, uses picolibc, and reads the game data from the SD card
through the core firmware's SD driver and FatFs.

**m20:** this is the m9b port (m9b-descent at `339b995`) moved to the m20:
the m20's CPU flags (the F extension, Zicboz), its clock (60 MHz, from
`../core/firmware/clock.h`; 54 MHz until 2026-11-16), its flash disk driver, and video for its
1280 x 720 picture (720 lines; columns doubled by the line table and, at
320 wide, once more in the copy). It starts at 320 x 240 (each pixel 4 x 3
on the screen; outside 320 x 200, D1X's view is full screen with the HUD
instead of the cockpit); `make RES=640x360` builds
`build-640x360/descent.bin`, which starts at 640 x 360 (2 x 2). The span
engine (`../core/rtl/span_engine.v`) draws the 3D view's walls and robots
(below).

## The span engine

`port/m20_engine.c` sends the 3D view's opaque textured polygons (64 x 64
bitmaps, most of the picture) to the span engine, which draws them in
RGB565 with perspective-correct texturing straight into the frame shown,
while the CPU keeps drawing everything else (sprites, transparent walls,
far flat polygons, the HUD) into the 8 bpp canvas. A polygon's rows go as
EDGE commands (the engine walks its edges): the texture mapper's own edge
walk, done a run of rows at a time, so the engine covers the same pixels
(checked against the mapper's rows on the host).

The view's canvas starts each frame all holes (colour 255, the transparent
colour). What the CPU draws in the view (the 3D library's ways into 2D,
the texture mappers, the portal clears) is kept as up to eight boxes; when
an engine polygon comes over one, the engine finishes and the CPU's pixels
there are composed onto its frame first, leaving holes, so Descent's back
to front order holds. When the frame is done the canvas's other pixels are
written over the engine's through the palette (`port/m9b_video.c`,
`compose()`), which leaves the view all holes again. Frames without the
engine (menus, briefings) are shown 8 bpp as before (the palette fades
work there), unless the canvas still has holes (a menu over the game):
then they're composed over the last engine frame.

The game lights a polygon by picking rows of a fade table (palette remaps)
per pixel; the engine multiplies each colour by a brightness from a small
lightmap fitted to the corners' light, each fade row matched as one factor
(least squares over the palette). The engine leaves colours 224..255 unlit
(Quake's fullbright colours), so the textures' 224..253 (3% of their
texels) are moved to the nearest other colour as they're loaded; 254 and
255 are transparency. Textures written at run time (paged in, merged with
their overlays, RLE-expanded) are cleaned from the data cache and empty the
engine's texel cache.

Ctrl-K on the terminal switches the engine off and on (as in the other
ports); Ctrl-R (tests) has the texture mapper's edge walk send a span
command per row instead of EDGE. `make EXTRA=-DM20_CHECK` reports CPU
drawing in the view outside the boxes (a way into 2D without its box).
The texture mappers can draw a row from x = -1, and the flat filler to
x = the canvas's width, a pixel of the row before or after at the other
edge, outside the boxes: `m9b_scanline` (`port/m9b_mask.c`) cuts rows to
the canvas (found with the host harness's check build).

The depth test is written off with the buffer registers every frame
(`SPAN_W(26, 0)`): Descent draws without z (its z base is a one-row
`zdummy`), but `SPAN_ZTEST` survives every reset, and left on by a game
run before (Quake, TRX) it made the engine write depths at
zdummy − target past each pixel, into Descent's memory (a trap in FatFs
or a black screen at start-up). The firmware also clears it before
starting a program.
`make PROFILE=1`
(`build-prof/`, `build-640x360-prof/`) prints the frame rate and the
engine's counters every 5 s, the PC profile every 15 s.

Measured on the board at 54 MHz (2026-11-08, level 1's start; the CPU
numbers are the m9b port's texture mapper):

| | engine | CPU only |
|---|---|---|
| 640 x 360 | 21.1 fps | 6.1 fps |
| 320 x 240 | 16.3 fps | 11.9 fps |

640 x 360 is the faster: at 320 x 240 the frame is doubled in the copy,
every pixel of it. The engine is about 30% busy with under 1% texel misses
(64-wide textures suit its cache); the rest is the CPU's: the composing,
the holes under the spans, each polygon's setup, the game.

The pilot's saved window size no longer overrides the build's screen
(`main/playsave.c`): a pilot made at 320 x 240 kept a 640 x 360 build
drawing a 320 x 240 view.

**Status:** it runs on the m20 board: pilots, menus, the levels, with the
span engine, sound effects and keyboard (and mouse) control. Music: the
HMP songs, pre-rendered (Music), if they're on the card. (On the m9b it ran
at about 10 fps in the first level, 320 x 200 with the full cockpit; the
Performance section below is that port's work, which the m20 keeps.)

Start it from the boot screen's browser (`DESCENT.BIN` on the card), or
with `../core/tools/run.py build/descent.bin`. The first start asks for a
pilot name and an input device.

**Input:** USB keyboards and mice on either USB port, the computer's over
the serial port (`../core/README.md`), and the terminal's keys (arrows, Enter, Esc, printable characters), with Descent's controls
(configurable in Options, Controls).

**License:** the Parallax license (`LICENSE`, a copy of `d1x/license.txt`): free for
non-commercial use. The shareware data is freely distributable and isn't in
the repository (`tools/get_data.sh` fetches it).

## Sources

| Part | Upstream | Version | Here |
|---|---|---|---|
| The game | [DXX Rebirth](https://github.com/dxx-rebirth/dxx-rebirth)'s D1X Rebirth 0.40 (Parallax's Descent 1.5 source release, its assembly rewritten in C) | `cde0244a0` (March 2006) | `d1x/`, trimmed, with changes (Changes to D1X) |
| Sound slots | D1X's `arch/sdl/digi.c` | the same | `port/m9b_digi.c`, with the m9b mixer in place of SDL's |
| Music renderer | [Wohlstand/libADLMIDI](https://github.com/Wohlstand/libADLMIDI) | `ef98fab` (`../core/tools/midirender/build.sh`) | used by `tools/make_music.sh` on the PC |

## Why D1X and not the Parallax release

Parallax's release (1998) is DOS code for Watcom C and MASM: 66 assembly
files, among them all of the fixed-point maths (`FIX`, `VECMAT`), the whole
3D pipeline (`3D`: 11 files) and most texture mappers. D1X Rebirth 0.40 is
the same code with those rewritten in C, file access through stdio, and the
platform code (video, input, sound, timer) in `arch/`; its earliest version
in the DXX Rebirth repository (commit `cde0244a0`, March 2006) is still
plain C without later dependencies (PhysFS, OpenGL requirements, C++).

## Layout

| Path | Contents |
|---|---|
| `d1x/` | D1X Rebirth 0.40, trimmed to what the build uses (no editor, `ui`, `arch`, makefiles or assembly), with small changes (below) |
| `port/m9b_input.c` | start-up (traps, interrupts), the timer, keyboard (USB and UART) into `main/key.c`, the mouse (D1X's SDL mouse functions), joystick stubs |
| `port/m9b_video.c` | `gr_init`, `gr_set_mode`, `gr_update` and the palette functions; screenshots over the UART |
| `port/m9b_digi.c` | D1X's `arch/sdl/digi.c` (sound slots, sounds linked to objects and positions) with the m9b audio mixer in place of SDL's |
| `port/m20_engine.c`, `port/m20_engine.h` | the span engine's driver: EDGE rows, the CPU's boxes, the composing hooks (Span engine) |
| `port/m9b_tmap.c` | the perspective texture mapper by 16-pixel spans (`-tmap m9b`) |
| `port/m9b_mask.c` | the cockpit mask: the 3D view's scanlines cut to the cockpit's transparent runs (Performance) |
| `port/m9b_memprof.c` | measurement builds only (`EXTRA=-DM9B_MEMPROF LDEXTRA=-Wl,--wrap=memcpy`): `memcpy`'s callers and sizes |
| `../core/firmware/m9b_div.h` | 64-by-32-bit division with the hardware divider, for the fixed-point maths (in the core) |
| `port/m9b_posix.c` | `glob` (pilot and mission lists) over FatFs, `access`, `usleep`, `gettimeofday`, `stdin` |
| `port/key_arch.h` | the `ARCH_KEY_*` codes: USB HID usages |
| `port/joy.h`, `port/mouse.h`, `port/SDL/SDL.h` | headers from D1X's platform code, and a stub for the one SDL call left in `game.c` |
| `tools/get_data.sh` | fetches and extracts the shareware data |
| `tools/make_music.sh`, `hmp2mid.py`, `hogx.py` | render the music to WAV files on a PC (see Music) and optionally copy them to the card |
| `tools/newgame.sh` | loads a build and starts level 1 from the UART (tests) |
| `tools/host/host.c`, `port/m20_hw.h` | the host test harness (Host test harness), and the hardware accesses it replaces |
| `../core/runtime/syscalls.c`, `string.c`, `trap.c`, `trap_entry.S` | the runtime all the ports share (in the core): files through FatFs, the UART console, misaligned access emulation, the trap handler and PC-sampling profiler |

## Building and the SD card

`make` builds `build/descent.bin` (about 700 KB, 320 x 240); `make
RES=640x360` builds `build-640x360/descent.bin` (`DESC640.BIN` on the
card). `make PROFILE=1` (`build-prof/`, `build-640x360-prof/`) reports
frames per second, the frame copy, the span engine's counters and emulated
misaligned accesses every 5 s and the PC profile every 15 s
(`../core/tools/prof.py ELF LOG`); add `EXTRA=-DM9B_PERF` with a
`PERF_COUNTERS` bitstream for the L1 bus counters.

The game data goes in `data/` (`data/README.md` says what goes there).
The whole card, all the games with their data and music, is built in
m20-system, which has this repository as a submodule:
`../sdcard/make_sdcard.sh` takes the data from here. The scripts below add or replace files on a card in the board,
through the serial port.

The card needs `DESCENT/descent.hog` and `DESCENT/descent.pig` (the 1.4
shareware: 2,339,773 and 5,092,871 bytes), and `DESCENT.BIN` in the root for
the boot screen's browser (and `DESC640.BIN` for 640 x 360). The pilot files and `descent.cfg` are written to
the root. `d1x.ini` in the root can add command-line options.

There's no command line: `main()` (in `main/inferno.c`) uses the build's
screen (`-320x240` or `-640x360`, from `RES`) and `-menu_gameres
-automap_gameres -nocdaudio -nojoystick -tmap m9b`.

## Host test harness

`make host` (`make host RES=640x360`) builds `build-host/descent-host`
(`build-host-640x360/`): the same game and port sources for 32-bit x86
Linux (gcc-multilib), with `tools/host/host.c` for the board and the span
engine's C model (`../core/firmware/span_emu.c`) for the engine. The port's
hardware accesses that differ are in `port/m20_hw.h` (`M20_HOST`; the
board build is unchanged). The program is linked at 0x800000 with a heap
the board's size (`__heap_start` of the board build, `build/descent.elf`,
when there is one), so frames, textures and lightmaps sit in the board's
SDRAM window and the engine's `SDRAM_OFF` holds (checked: a pointer
outside it stops the run). The C library's files stand in for FatFs.

    build-host/descent-host DATADIR OUTDIR [SCRIPT]

`DATADIR` holds `descent.hog` and `descent.pig` (`data/`); `OUTDIR` is the
card's root (`DESCENT` there links to `DATADIR`; the pilot and
`descent.cfg` are written there, and the screenshots). Start each run
with an empty `OUTDIR`: a pilot file changes the menus. The game's UART
output goes to stdout, the harness's lines start with `[host]`.

Time is virtual: each read of the clock is 1 us, each frame at least
`M20_FRAME_MS` (50), so a run is the same every time, to the pixel. The
script's lines are `WHEN OP ARGS`, `WHEN` a frame (counted at
`gr_update`) or virtual milliseconds (`2500ms`: menus that wait without
drawing count no frames); `#` comments:

| Op | |
|---|---|
| `key HID [MS]` | press a USB key (HID usage, `0x52` up arrow, `0x04` A, `0xE0` left Ctrl), released MS (100) later |
| `down HID`, `up HID` | hold, release |
| `uart TEXT` | bytes on the UART, with `\r`, `\e`, `\s` (space), `\xNN`: the terminal's keys, keyboard and mouse reports (`\xf5K...`), `\x12` Ctrl-R (EDGE or rows), `\x0b` Ctrl-K (the engine off) |
| `shot NAME` | the picture shown, made from the line table and palette as the video hardware does, at the game's resolution, to `OUTDIR/NAME.ppm` |
| `quit` | |

`M20_FRAMES=N` stops after frame N, `M20_SHOTS=a,b,...` saves those frames
(`fNNNNN.ppm`), `M20_SHOT_FULL=1` saves the whole 1280 x 720 picture.
`tools/host/level1.txt` makes a pilot, starts level 1 and takes a few
screenshots; with a first line `1 uart \x12` (rows) the pictures are the
same as with EDGE, to the pixel. At exit the harness prints the heap's
peak and the engine model's counters (`span_emu_stats`). `make host
HB=build-host-chk EXTRA=-DM20_CHECK` reports CPU drawing outside the boxes.
Without a window the sound is mixed and thrown away.

### Playing it in a window

With SDL2 for 32-bit x86 (`sudo apt install libsdl2-dev:i386`), `make
host` builds the window in: the Makefile asks `pkg-config` with
`PKG_CONFIG_PATH=/usr/lib/i386-linux-gnu/pkgconfig`, as Quake's does, and
the link line says `SDL=1`; `make host SDL=0` leaves it out (headless
only, as before). Only `host.o` and the link use SDL; the board build
doesn't change.

    build-host-640x360/descent-host data /tmp/descent-out          # a window (no SCRIPT)
    M20_WINDOW=1 build-host/descent-host data OUTDIR [SCRIPT]       # a window, also with a script

The window opens with `M20_WINDOW=1`, or by default when there's no
`SCRIPT`, `M20_FRAMES` or `M20_SHOTS` (if SDL can't open one then, the
run goes on headless; with `M20_WINDOW=1` it stops). `M20_WINDOW=0` never
opens it. It shows the whole 1280 x 720 picture, made from the line table
and palette as the screenshots are, scaled to the window (resizable, the
aspect kept), after each frame and each wait for a vertical blank. With
the window the clock is the real one, so the game runs at its real speed,
each frame at least `M20_FRAME_MS` (16 then: up to 60 frames a second);
`M20_CLOCK=virtual` keeps the virtual clock (a script's pictures are then
the same as headless), `M20_CLOCK=real` gives the real one without a
window. The sound plays (48 kHz stereo, what the audio engine would play;
`M20_AUDIO=0` without). Closing the window (or Ctrl-C) ends the run with
the usual exit report.

Keys: the window's keys are the USB keyboard's (port 0), so the game
sees what a keyboard on the board gives it: SDL's scancodes are the HID
usages, pressed and released, the modifiers (Ctrl, Shift, Alt, GUI, left
and right) in the report's modifier byte, at most 4 other keys at once
(the hardware's report; a fifth waits for one to be released). Repeats
are left to the game. Descent's own keys then work as on the board
(by default the arrows and the keypad to turn, A/Z forward and back,
Ctrl to fire, Space the missiles, Alt with the arrows to slide, Q/E to
bank, Esc for the menu, F1 help, F2 the options; the rest in its key
settings). The harness keeps three:

| Key | |
|---|---|
| F12 | the picture to `OUTDIR/winNNNN.ppm` (the game's resolution; `M20_SHOT_FULL=1` 1280 x 720) |
| F11 | the terminal's Ctrl-K on the UART: the span engine off and on |
| Shift-F11 | the terminal's Ctrl-R: the engine's rows from EDGE or the mapper |

Leaving the window releases the keys held. The script op `sdlkey HID
[MS]` presses a key through the window's key handling (an SDL event
pushed), for tests; without a window it is `key`.

## Video

The game draws into its 8 bpp screen (320 x 240 or 640 x 360);
`gr_update()` copies it into one of three display buffers, cleans it from
the data cache and has the vertical-blank interrupt show it, its rows
spread over the 720 lines and its columns doubled by the line table (and
once more in the copy at 320 wide), loading the palette (6-bit entries
plus the gamma setting, as RGB565) at the same time. Palette fades step
once per vertical blank. Frames the span engine drew in are RGB565 instead,
composed from the engine's pixels and the canvas (The span engine).

`../core/tools/m9bctl.py shot OUT.png` takes a screenshot of the running
game over the UART and `m9bctl.py keys ...` types keys.

## Sound

The audio interrupt mixes the next 256 frames of the 48 kHz output at
12 kHz (each result held for 4 frames): the playing slots' 8-bit 11025 Hz
samples, with D1X's pan and volume, and the music on top at 24 kHz.

## Music

Descent's songs are HMP files (HMI's MIDI variant) in `descent.hog`,
played through an OPL2 or General MIDI synthesizer, none of which fits
the CPU. `tools/make_music.sh descent.hog OUTDIR [--upload | --to CARDDIR]` takes them out
(`tools/hogx.py`), converts them to standard MIDI (`tools/hmp2mid.py`: HMI's
delta times, the HMP tempo as the division at 1,000,000 us per quarter
note), renders them with libADLMIDI (`../core/tools/midirender`: Nuked
OPL3, the "HMI (Descent, Asterix)" bank, Descent's own `melodic.bnk` and
`drum.bnk`, HMI's volume model) and makes 24 kHz 16-bit mono at a common
loudness; `--upload` puts them in `DESCENT/MUSIC/` (GAME0.WAV for
game0.hmp, ...). The shareware's 8 songs are 25 minutes, 69 MB.

`digi_play_midi_song` (`port/m9b_digi.c`) opens the song's WAV file and
the main loop (`m9b_digi_poll`, once a frame) keeps a 256 KB ring (5.5 s)
filled from the card, as Doom's music; the audio interrupt adds a sample
per 2 output frames. D1X's music volume (0..128, 64 by default) scales it,
64 playing the render as it is. A song without a file is silent.

## Performance (the m9b port, CPU texture mapper)

About 10 fps in the first level, from 5.0 at first:
- **Texture mapping** (two thirds of the time at first): D1X's C mapper
  divides u and v by z for every pixel, 70 cycles or more with this CPU's
  divider. `port/m9b_tmap.c` computes the texture coordinates exactly every
  16 pixels, from one reciprocal of z (a 32-bit divide and two multiplies),
  steps linearly in between with u and v packed in one word (as Doom's span
  drawer), and does four pixels at a time with the loads first.
- **Division:** `fixdiv`, `fixmuldiv` and `fixdivquadlong` (point
  projection: one bit per iteration) now divide 64 by 32 bits with two
  hardware divides (`../core/firmware/m9b_div.h`), and `fixmulaccum` multiplies with
  `mul`/`mulh` instead of 16-bit halves.
- **The cockpit** is a raw 320 x 200 bitmap (not RLE) drawn over the whole
  screen every frame, with colour 255 (the 3D window) transparent: 12% of
  the time even a word at a time. Its opaque runs are now found once per
  bitmap and each frame copies just those (`2d/bitblt.c`), about 3%.
- **What the cockpit covers:** the full cockpit's 3D view is the top 133
  lines, which is exactly where the cockpit's first fully opaque row is,
  but the pillars and the top of the dashboard still cover 22% of the
  view. While the view is rendered, the texture mappers' scanlines are cut
  to the cockpit's transparent runs (`port/m9b_mask.c`, through `SCANLINE`
  in `texmap/ntmap.c` and `tmapflat.c`): 6% less time in the mapper, about
  3% overall once the splitting's own cost is paid.
- **Drawing the cockpit once:** D1X redrew the whole cockpit every frame
  (`update_cockpits(1)`, and `init_gauges()` with it so every gauge
  redrew too). Now the whole cockpit is drawn only when needed (a mode
  change, or `reset_cockpit()` after a menu), and each frame only its rows
  over the 3D view (0..132), where sprites and window clears still draw
  over the pillars; the gauges sit in transparent holes of the cockpit and
  redraw themselves when they change (`main/game.c`). Cockpit and gauges
  went from 8% of the time to 1%.
- **Key polling:** every key query polls, and each poll checked all 256
  keys for repeats (6%); now only held keys are checked, and a key event
  finds its key through a table (`main/key.c`).

Where the time went on the m9b, timed directly (the profile build's phase
timers): `render_frame` about 84% of the time, of which the texture
mapper's scanlines 37% (about 40 cycles per pixel) and the rest of
`draw_tmap` (polygon and scanline set-up) about 20%; the cockpit and
gauges 1%; game logic and `gr_update` the rest.

The vertical-blank PC profile over-counts the texture mapper here (it
showed 65% where the timers measure 37%), so the timers are the better
guide for Descent. The L1 bus counters
show the data L1 busy about 9% of the time and the fetch L1 about 12%
(the code path per frame is much larger than the 8 KB fetch L1).

## Changes to D1X

Marked `M9B`:
- `main/inferno.c`: the built-in options (above).
- `main/game.h`: `Game_double_buffer` 0, so the 3D view is drawn straight
  onto the screen instead of off-screen and copied (about 3%).
- `maths/fixc.c`: the divisions and `fixmulaccum` (Performance).
- `texmap/scanline.c`: `-tmap m9b` selects the span mapper.
- `2d/bitblt.c`: the word-at-a-time masked copy, and the cached opaque
  runs of big masked bitmaps (the cockpit).
- `main/key.c`: the key polling shortcuts.
- `texmap/ntmap.c`, `texmap/tmapflat.c`: scanlines through `SCANLINE`
  (the cockpit mask); `main/game.c`: the mask set around `render_frame`,
  the cockpit drawn whole only when needed, and the phase timers (profile
  builds).
- `2d/scalec.c`: the scaled bitmaps (explosions, powerups) keep color 255
  transparent, as the original's assembly scaler did (D1X's C version drew
  it, as white rectangles).
- `include/strutil.h`, `misc/strutil.c`: picolibc's `strupr`/`strlwr`.

Marked `M20` (the span engine and the m20's screen):
- `main/game.c`, `main/render.c`, `main/endlevel.c`, `3d/draw.c`,
  `3d/rod.c`, `texmap/ntmap.c`, `texmap/tmapflat.c`: the opaque textured
  polygons to the span engine (`port/m20_engine.c`), and the boxes of what
  the CPU draws in the view (`m20_cpu_drew`).
- `main/piggy.c`, `main/texmerge.c`, `2d/rle.c`: textures written to SDRAM
  for the engine (`m20_tex_written`; `piggy.c` moves their colours off
  224..253).
- `main/inferno.c`: the screen from the Makefile's `RES` (`M20_SCREEN`).
- `main/playsave.c`: the build's screen wins over the pilot's saved
  window size.
- `main/gamefont.c`: D2's high-resolution fonts only when the file is
  there (the shareware hog has none; each miss put "Couldn't find font
  file" on the HUD).

## Next steps

- Music: the end-of-level and end-game songs (not in the shareware).
- Speed: the CPU's share of a frame (the composing, the holes under the
  spans, each polygon's setup), and grouping the hot code (the fetch L1
  misses). (Page flipping instead of
  `gr_update`'s copy would save 2%, but menus and the status bar rely on
  the screen keeping the last frame.)
- The pilot files and configuration in `DESCENT/` instead of the root.
