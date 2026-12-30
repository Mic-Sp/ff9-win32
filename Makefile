BUILD ?= build
DECOMP ?= .
PYTHON ?= python3
# ff9-3ds: FF9 (PS1, NTSC-U) on the Nintendo 3DS, built from the ff9-decomp C source in decomp/.
# Build targets run in the container: tools/docker.sh make [3ds|pc]
#
#   make / make 3ds   build/ff9.3dsx      3DS homebrew executable (devkitARM, libctru, citro3d); with any option
#                                         below, build/ff9-test.3dsx instead
#   make 3ds-full     build/ff9-full.3dsx the same with your discs packed inside (one file to copy; never share it)
#   make cia          build/ff9.cia       installable title (cia-full: with your discs; never share it)
#   make pc           build/pc/ff9ds      32-bit Linux host build of the same game code and port layer: fast
#                                         iteration, gdb, frame dumps, lockstep comparison with PCSX-Redux
#   AUTOPRESS="..."   3DS: scripted presses, as the PC's --press ("CROSS@2500,UP@2900+3")
#   AUTOTOUCH="..."  3DS: scripted taps on the bottom screen ("X,Y@FRAME ...")
#   TEST_NAME="..."  a test build's name in the Homebrew Launcher ("FF9 TEST: ...")
#   DUAL=1           3DS: the scene drawn by the software rasteriser too, each dump with both pictures (tools/sweep.py)
#   PXWATCH=x,y,f0,f1  with DUAL=1: the primitives that change the reference's pixel (x, y) in VBlanks f0..f1, logged
#   HAZARD=1         3DS: log CPU writes to what the frame the GPU may still be drawing uses ("hazard: ..."):
#                    on hardware they change that frame; an emulator draws at once, so this is how to see them there
#   SCENARIO=path     3DS: boot straight into a scenario (docs/scenario-testing.md)
#   PROFILE=1         3DS: frame-time and per-category timers on the bottom screen
#   PROFILE=3         3DS: PROFILE=1 and the sound voices' timers (steady, event): ~2 ms more on an Old 3DS's sound thread
#   DUMP_AT=N         3DS: at frame N write the VRAM mirror, shadow and textures to sdmc:/3ds/ff9/dump/
#   AZAHAR=1          3DS: a build for the emulator, where its arithmetic is not the console's (the dither's stage:
#                     render.c ctr_render_init); tools/sweep.py emu builds with it
#   SOFT=1            3DS: the software renderer, copied to the top screen by the CPU (reference)
#   VOICELOG=1        3DS: log each dialogue line shown (its voice-pack id) and each recording played
#   CLEARCHECK=1      3DS: each drawing-area clear the CPU's VRAM copy takes over (render.c clear_cpu) compared with the
#                     GPU's pixels, differences logged
#   AGENT=ip[:port]   3DS: the hardware test agent: takes jobs (scenario, presses, captures) from tools/hwrun.py on
#                     that PC, sends back the log and frames, starts itself again (docs/hardware-harness.md)

DECOMP   := .
# The game version (decomp docs/versions.md): us (NTSC-U 1.0 and 1.1), or PAL es / it / de / fr / en, or jp (Japanese). Another version than us
# builds into build/<VERSION>/.
VERSION  ?= us
PAL_VERSIONS := es it de fr en
BUILD    := $(if $(filter us,$(VERSION)),build,build/$(VERSION))
export FF9_VERSION := $(VERSION)
GEN      := $(BUILD)/gen
PYTHON   := python3
,        := ,

# The decomp's binaries: main + the FF9.IMG dir-0 code overlays.
OVLS     := $(shell awk '/^[0-9a-f]/ {print $$1}' $(DECOMP)/config/overlays.$(VERSION).txt)
# Battle effect modules (FF9.IMG dir 13) built natively; the rest run in the effect VM (port/game/effect_bridge.c).
# Only complete C (no INCLUDE_ASM) is used (tools/ff9sym.py native_fxmods); the build needs no disc.
FXNATIVE ?= $(notdir $(wildcard $(DECOMP)/src/fxmod/fx_*))
export FXNATIVE
FXMODS   := $(foreach m,$(FXNATIVE),$(if $(wildcard $(DECOMP)/src/fxmod/$(m)/*.c),\
              $(if $(shell grep -l INCLUDE_ASM $(DECOMP)/src/fxmod/$(m)/*.c),,$(m))))
BINS     := main $(addprefix ovl_,$(OVLS)) $(FXMODS)

# Decomp C, as paths relative to decomp/ without .c, in priority order (the link keeps the first definition):
#   src/<bin>/*.c              matched C
#   src_equiv/<bin>/*.c        port-only equivalents of asm routines (weak)
#   docs/wip/<bin>_<addr>.c    near-miss drafts of the last non-matching functions (weak, lowest priority)
src_of    = $(patsubst $(DECOMP)/%.c,%,$(wildcard $(DECOMP)/src/$(1)/*.c) $(wildcard $(DECOMP)/src/fxmod/$(1)/*.c) \
                                        $(wildcard $(DECOMP)/src_equiv/$(1)/*.c))
wip_bin   = $(patsubst %_$(lastword $(subst _, ,$(1))),%,$(1))
bin_of    = $(if $(filter docs/wip/%,$(1)),$(call wip_bin,$(notdir $(1))),$(if $(filter src/fxmod/%,$(1)),$(word 3,$(subst /, ,$(1))),$(word 2,$(subst /, ,$(1)))))
WIP_SRCS  := $(foreach f,$(patsubst $(DECOMP)/%.c,%,$(wildcard $(DECOMP)/docs/wip/*_[0-9A-F]*.c)),\
                 $(if $(filter $(call wip_bin,$(notdir $(f))),$(BINS)),$(f)))
DECOMP_SRCS := $(foreach b,$(BINS),$(call src_of,$(b))) $(WIP_SRCS)
# the effect modules' sources, all and per module (per module: fx_srcs_of)
FX_SRCS   := $(foreach f,$(DECOMP_SRCS),$(if $(filter fx_%,$(call bin_of,$(f))),$(f)))
fx_srcs_of = $(foreach f,$(FX_SRCS),$(if $(filter $(1),$(call bin_of,$(f))),$(f)))
weak_src  = $(filter src_equiv/% docs/wip/%,$(1))
header_of = $(if $(filter main,$(1)),ff9.h,$(if $(filter fx_%,$(1)),btlfx_mod.h,$(1).h))

# The save screen's file list: 99 files, not a card's 15 (port/psx/card.c keeps them in seven card files). The
# count sizes the screen's state (decomp include/ovl_39.h SAVE_FILES), so the header is compiled from a copy with
# that one line changed, found before the decomp's own (docs/decomp-requests.md R40 asks for an #ifndef there).
SAVE_FILES := 99
GEN_HDRS  := $(GEN)/include/ovl_39.h
PORT_HDRS := $(wildcard port/include/*.h) $(GEN_HDRS)
# (port/game/ compiles against the decomp's headers: a decomp update that changes a layout rebuilds them)
DECOMP_HDRS := $(wildcard $(DECOMP)/include/*.h)
# window_tween.c reimplemented func_80063118 before the decomp matched it; only its PSX comparison test uses it now.
PSX_SRCS  := $(filter-out port/game/window_tween.c,$(wildcard port/psx/*.c port/game/*.c))

# Each release's own place on the 3DS, so two can be installed side by side (their memory cards differ): the SD
# folder sdmc:/3ds/<SD_NAME> (its full build <SD_NAME>-full.3dsx) and the CIA's title id
SD_NAME       := ff9$(if $(filter us,$(VERSION)),,-$(VERSION))
UNIQUE_ID_us  := 0xF9F93
UNIQUE_ID_es  := 0xF9F94
UNIQUE_ID_it  := 0xF9F95
UNIQUE_ID_de  := 0xF9F96
UNIQUE_ID_fr  := 0xF9F97
UNIQUE_ID_en  := 0xF9F98
UNIQUE_ID_jp  := 0xF9F99
UNIQUE_ID     := $(UNIQUE_ID_$(VERSION))
# The version, for the decomp C and the port code that reads its headers: PAL content at 60 Hz (PAL_TV 0), and the
# C of every function (NON_MATCHING: a version's asm-only functions in their C)
VERSION_DEFS  := -DVERSION_$(shell echo $(VERSION) | tr a-z A-Z)=1 $(if $(filter $(PAL_VERSIONS),$(VERSION)),-DVERSION_PAL=1) \
                 -DPAL_TV=0 -DNON_MATCHING -DFF9_VERSION='"$(VERSION)"' -DFF9_BUILD_DIR='"$(BUILD)"' \
                 -DFF9_SD_NAME='"$(SD_NAME)"'
# PS1 semantics: signed char, no strict aliasing, wrapping overflow; K&R-era C (gcc 2.8) needs gnu89 + permissive.
DECOMP_CFLAGS := -std=gnu89 -fpermissive -O2 -g -fsigned-char -fno-strict-aliasing -fwrapv \
                 -fno-delete-null-pointer-checks -fno-builtin-memcpy -ffunction-sections -fdata-sections -w \
                 -I$(GEN)/include -I$(DECOMP)/include -Iport/include -include port_prelude.h \
                 $(VERSION_DEFS) \
                 $(addprefix -I,$(wildcard $(DECOMP)/src_equiv/*/)) # their "../src_equiv.h" resolves from here
PORT_CFLAGS   := -std=gnu17 -O2 -g -fno-strict-aliasing -Wall -Wextra -Wno-unused-parameter -Wno-builtin-declaration-mismatch -ffunction-sections -fdata-sections \
                 -Iport/include -I$(GEN)/include -I$(DECOMP)/include $(VERSION_DEFS)

# port/game/ includes the decomp's headers, whose inline helpers call functions declared only for other binaries
GAME_CFLAGS   := -Wno-error=implicit-function-declaration -Wno-implicit-function-declaration

.PHONY: all 3ds pc decomp-objs extract clean FORCE
.SECONDARY:

# Preparation only. Keep the single-screen sources and symbol inputs out of the shared pc/3ds tree.
SINGLE := $(BUILD)/single-screen

$(GEN)/include/ovl_39.h $(SINGLE)/gen/include/ovl_39.h: $(DECOMP)/include/ovl_39.h Makefile
	@mkdir -p $(dir $@)
	@test "$$(grep -c '^#define SAVE_FILES   15 ' $<)" = 1 || { echo "$<: SAVE_FILES is not where the Makefile expects it"; exit 1; }
	@sed 's/^#define SAVE_FILES   15 /#define SAVE_FILES   $(SAVE_FILES) /' $< > $@

all: 3ds

# Single-screen port layer. The generated save header must also precede decomp/include for the overlay.
SINGLE_GAME := anim_key disc_change effect_bridge effect_exports effect_native field_mesh file_copy libcrypt \
               mesh_native movie rot_native save_touch scenario scenario_battle scenario_field spu_regs \
               wm_mesh world_faces world_native world_verts
SINGLE_SRCS := $(wildcard port/psx/*.c) $(addprefix port/game/,$(addsuffix .c,$(SINGLE_GAME)))

.PHONY: single-screen-inputs
single-screen-inputs: $(SINGLE)/port.rsp $(SINGLE)/config/renames.txt $(SINGLE)/config/overrides.txt \
                      $(addprefix $(SINGLE)/portified/,$(addsuffix .c,$(DECOMP_SRCS)))

# Compiler response file for the port layer only. The platform must supply its own backend.
$(SINGLE)/port.rsp: Makefile $(SINGLE_SRCS) $(SINGLE)/gen/include/ovl_39.h
	@printf '%s\n' -DPORT_SINGLE_SCREEN -iquote$(SINGLE)/gen/include $(SINGLE_SRCS) > $@

# The original readers ignore these comment directives. Keep the order of the counted patches.
$(SINGLE)/config/%.txt: config/%.txt Makefile
	@mkdir -p $(dir $@)
	@awk '/^# @dual$$/ { if (dual) exit 1; dual=1; next } /^# @end$$/ { if (!dual) exit 1; dual=0; next } \
	      !dual { sub(/^# @single /, ""); print } END { if (dual) exit 1 }' $< > $@.tmp && mv $@.tmp $@

$(SINGLE)/portified/%.c: $(DECOMP)/%.c tools/portify.py config/addr_plain.txt $(SINGLE)/config/patches.txt
	@mkdir -p $(dir $@)
	@$(PYTHON) tools/portify.py $< $@ --patches $(SINGLE)/config/patches.txt --report $@.addr.txt


include mk/win32.mk
