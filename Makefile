# Descent (D1X Rebirth 0.40, the Descent 1.5 source with its assembly
# rewritten in C) for the m20 SoC: builds descent.bin, which the core
# firmware's loader copies into SDRAM and runs (see README.md). Requires
# riscv64-unknown-elf-gcc and picolibc-riscv64-unknown-elf.

CROSS   ?= riscv64-unknown-elf-
CC      := $(CROSS)gcc
OBJCOPY := $(CROSS)objcopy
SIZE    := $(CROSS)size

# The m20 core (../core): its firmware (SD card, the flash disk, FatFs) and
# the runtime the programs share (system calls, trap handler, linker script).
CORE ?= ../core
CORE_FW := $(CORE)/firmware
CORE_RT := $(CORE)/runtime
D := d1x

# Memory map (SDRAM, $(CORE)/runtime/m9b.ld): the image (code, rodata,
# .data) from 0x800000, then bss and the heap up to a 128 KB stack at the
# top.

# The screen (D1X's mode, in the built-in command line): 320x240 (each pixel
# 4 x 3 on the 1280 x 720 picture) or 640x360 (2 x 2, in build-640x360/)
RES ?= 320x240
ifeq ($(RES),320x240)
B ?= build$(if $(PROFILE),-prof)
else
B ?= build-$(RES)$(if $(PROFILE),-prof)
endif

# The m20's CPU: the F extension (Descent is fixed point; picolibc's float
# code and the odd float in D1X use it) and Zicboz (the runtime's memset)
ARCH    := -march=rv32imf_zba_zicbop_zicsr_zifencei_zicbom_zicboz -mabi=ilp32f
CFLAGS  := $(ARCH) -O2 -g -std=gnu89 -specs=picolibc.specs --picolibc-buildtype=release \
           -ffunction-sections -fdata-sections -funsigned-char -fcommon \
           -DM9B -DM20 -DM20_ENGINE -DM20_SCREEN=\"-$(RES)\" -DNO_ASM -D__LINUX__ -DSHAREWARE -DNMONO -DRELEASE -DNDEBUG \
           -DD1XMAJOR=\"0\" -DD1XMINOR=\"40\" -DDESCENT_DATA_PATH=\"DESCENT/\" -DFF_FS_READONLY=0 \
           -Iport -I$(D)/include -I$(D)/main -I$(D)/texmap -I$(CORE_FW) -I$(CORE_FW)/fatfs \
           -Wall -Wno-unused-but-set-variable -Wno-unused-variable -Wno-parentheses \
           -Wno-pointer-sign -Wno-char-subscripts -Wno-format -Wno-unused-function \
           -Wno-implicit-int -Wno-missing-braces -Wno-unused-label -Wno-address
# make PROFILE=1 (build-prof/, build-WxH-prof/): the frame rate every 5 s and
# the PC samples every 15 s on the terminal (../core/tools/prof.py)
ifdef PROFILE
CFLAGS  += -DM9B_PROFILE -DPROF_TOP=0 -DPROF_SIZE=0x00100000u
endif
LDFLAGS := $(ARCH) -specs=picolibc.specs --picolibc-buildtype=release \
           -Wl,--defsym=__stack_size=0x20000 \
           -Wl,--gc-sections -Wl,-Map=$(B)/descent.map \
           -T$(CORE_RT)/m9b.ld

MAIN := inferno game gauges mglobal scores object laser physics bm menu switch effects \
        texmerge polyobj fireball ai aipath hostage powerup fuelcen render hash piggy args \
        gameseg wall collide lighting robot morph vclip weapon fvi newdemo titles gameseq \
        controls automap text newmenu gamefont hud playsave endlevel terrain kconfig \
        multi cntrlcen credits config kmatrix paging mission songs bmread state multibot \
        nocomlib slew dumpmine ignore custom multipow reorder m_inspak radar \
        d_gamecv d_conv mprofile hudlog cdplay mlticntl command ban pingstat vlcnfire \
        multiver reconfig altsound key gamesave gamemine snddecom
GAME_SRC := $(MAIN:%=$(D)/main/%.c) \
            $(addprefix $(D)/2d/, palette.c canvas.c pixel.c rect.c 2dsline.c line.c box.c poly.c \
              disc.c gpixel.c font.c bitmap.c bitblt.c pcx.c rle.c ibitblt.c circle.c tmerge.c scalec.c) \
            $(addprefix $(D)/3d/, clipper.c matrix.c rod.c draw.c instance.c points.c setup.c globvars.c interp.c) \
            $(addprefix $(D)/maths/, fixc.c tables.c vecmat.c rand.c) \
            $(addprefix $(D)/texmap/, ntmap.c scanline.c tmapflat.c) \
            $(D)/cfile/cfile.c $(D)/mem/mem.c $(D)/iff/iff.c \
            $(addprefix $(D)/misc/, error.c d_io.c d_glob.c strutil.c strio.c d_delay.c compare.c d_slash.c)
PORT_SRC := $(wildcard port/*.c) $(CORE_RT)/syscalls.c $(CORE_RT)/string.c $(CORE_RT)/trap.c $(CORE_RT)/shot.c
PORT_ASM := $(CORE_RT)/trap_entry.S
FW_SRC   := $(CORE_FW)/uart_rx.c $(CORE_FW)/sd.c $(CORE_FW)/diskio.c $(CORE_FW)/flashdisk.c $(CORE_FW)/fatfs/ff.c $(CORE_FW)/fatfs/ffunicode.c
SRC      := $(GAME_SRC) $(PORT_SRC) $(FW_SRC)
OBJ      = $(patsubst %.c,$(B)/%.o,$(notdir $(SRC))) $(patsubst %.S,$(B)/%.o,$(notdir $(PORT_ASM)))

vpath %.c $(D)/main $(D)/2d $(D)/3d $(D)/maths $(D)/texmap $(D)/cfile $(D)/mem $(D)/iff $(D)/misc \
          port $(CORE_RT) $(CORE_FW) $(CORE_FW)/fatfs tools/host
vpath %.S $(CORE_RT)

CFLAGS += -MMD -MP
CFLAGS += $(EXTRA)
LDFLAGS += $(LDEXTRA)   # e.g. -Wl,--wrap=memcpy with EXTRA=-DM9B_MEMPROF

all: $(B)/descent.bin

$(B)/%.o: %.c | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/string.o: CFLAGS += -fno-tree-loop-distribute-patterns -fno-builtin -fno-lto

# The platform layer and FatFs are C99 (the game is gnu89: implicit ints).
$(patsubst %.c,$(B)/%.o,$(notdir $(PORT_SRC) $(FW_SRC))): CFLAGS += -std=gnu11

$(B)/%.o: %.S | $(B)
	$(CC) $(CFLAGS) -c $< -o $@

$(B)/descent.elf: $(OBJ) $(CORE_RT)/m9b.ld Makefile
	$(CC) $(LDFLAGS) $(OBJ) -lm -o $@
	$(SIZE) $@

$(B)/descent.bin: $(B)/descent.elf
	$(OBJCOPY) -O binary $< $@
	@ls -l $@

$(B):
	mkdir -p $(B)

-include $(OBJ:.o=.d)

# -------------------------------------------------------------------------
# make host (RES=...): the test harness (tools/host/host.c, see README.md),
# 32-bit x86 Linux (gcc-multilib): the same game and port sources (but
# m9b_posix.c; the C library's files in place of FatFs), the span engine's
# C model (../core/firmware/span_emu.c), into build-host[-WxH]/. Linked at
# 0x800000 with a heap the board's size (from the board build's
# __heap_start when it has been built), so what the engine reads and
# writes is in the board's SDRAM window.
# -------------------------------------------------------------------------
ifeq ($(RES),320x240)
HB ?= build-host
else
HB ?= build-host-$(RES)
endif
comma := ,
BOARD_ELF = $(B)/descent.elf
M20_HEAP ?= $(if $(wildcard $(BOARD_ELF)),$(shell printf '0x%x' $$(( 0xFE0000 - 0x$$($(CROSS)nm $(BOARD_ELF) | awk '$$3 == "__heap_start" { print $$1 }') ))),0x540000)
HOST_PORT := $(filter-out port/m9b_posix.c,$(wildcard port/*.c))
HOST_SRC  := $(GAME_SRC) $(HOST_PORT) $(CORE_FW)/span_emu.c $(CORE_FW)/uart_rx.c tools/host/host.c
HOST_OBJ  = $(patsubst %.c,$(HB)/%.o,$(notdir $(HOST_SRC)))
HOST_CFLAGS := -m32 -msse2 -mfpmath=sse -fno-pie -fno-builtin-strcpy -O2 -g -ffunction-sections -fdata-sections -std=gnu89 -funsigned-char -fcommon -fno-strict-aliasing \
           -DM9B -DM20 -DM20_ENGINE -DM20_HOST -DM20_SCREEN=\"-$(RES)\" -DNO_ASM -D__LINUX__ -DSHAREWARE -DNMONO -DRELEASE -DNDEBUG \
           -DD1XMAJOR=\"0\" -DD1XMINOR=\"40\" -DDESCENT_DATA_PATH=\"DESCENT/\" -DM20_HEAP=$(M20_HEAP)u \
           -Iport -I$(D)/include -I$(D)/main -I$(D)/texmap -I$(CORE_FW) \
           -Wall -Wno-unused-but-set-variable -Wno-unused-variable -Wno-parentheses \
           -Wno-pointer-sign -Wno-char-subscripts -Wno-format -Wno-unused-function \
           -Wno-implicit-int -Wno-missing-braces -Wno-unused-label -Wno-address -MMD -MP $(EXTRA)
HOST_WRAP := $(addprefix -Wl$(comma)--wrap=,main malloc calloc realloc free aligned_alloc strdup strcpy glob globfree usleep gettimeofday clock time)
# The window (M20_WINDOW, tools/host/host.c) with SDL2 for i386 (libsdl2-dev:i386),
# built in when pkg-config finds it; SDL=0 without, SDL=1 to insist. Only
# host.o and the link use it.
HOST_PKG = PKG_CONFIG_PATH=/usr/lib/i386-linux-gnu/pkgconfig pkg-config
SDL ?= $(if $(shell $(HOST_PKG) --exists sdl2 && echo y),1,0)
HOST_SDL_CFLAGS = $(if $(filter 1,$(SDL)),-DM20_SDL $(shell $(HOST_PKG) --cflags sdl2))
HOST_SDL_LIBS = $(if $(filter 1,$(SDL)),$(shell $(HOST_PKG) --libs sdl2))

host: $(HB)/descent-host

$(HB)/%.o: %.c Makefile | $(HB)
	gcc $(HOST_CFLAGS) -c $< -o $@

$(patsubst %.c,$(HB)/%.o,$(notdir $(HOST_PORT) $(CORE_FW)/span_emu.c $(CORE_FW)/uart_rx.c tools/host/host.c)): HOST_CFLAGS += -std=gnu11 -D_GNU_SOURCE
$(HB)/host.o: HOST_CFLAGS += $(HOST_SDL_CFLAGS)

$(HB)/descent-host: $(HOST_OBJ) Makefile
	@echo "link $@ (heap $(M20_HEAP), SDL=$(SDL))"
	@gcc -m32 -no-pie -Wl,-Ttext-segment=0x800000 -Wl,--gc-sections $(HOST_OBJ) $(HOST_WRAP) -lm $(HOST_SDL_LIBS) -o $@
	@size $@

$(HB):
	mkdir -p $(HB)

-include $(HOST_OBJ:.o=.d)

clean:
	rm -rf build build-*

.PHONY: all host clean
