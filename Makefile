# Vivi's Dream builds the PS1 FF9 decompilation in this checkout for 32-bit Windows.
# Run make or make win32 on Linux/WSL with MinGW-w64 (i686), Python 3, and SDL2 for i686.
# Set SDL_DIR to the SDL2 SDK root if it differs from the default in mk/win32.mk.
#
# build/win32/ contains ff9.exe, ff9_launcher.exe, SDL2.dll, and psxrel.bin.
# Generating psxrel.bin uses local disc extracts under disks/ and split assembly under asm/.

DECOMP   ?= .
PYTHON   ?= python3
# NTSC-U is the default. Other configured game versions build under build/<VERSION>/win32/.
VERSION  ?= us
PAL_VERSIONS := es it de fr en
BUILD    ?= $(if $(filter us,$(VERSION)),build,build/$(VERSION))
export FF9_VERSION := $(VERSION)

.DEFAULT_GOAL := all
.PHONY: all single-screen-inputs FORCE
.SECONDARY:

all: win32

# The decomp's binaries: main + the FF9.IMG dir-0 code overlays.
OVLS     := $(shell awk '/^[0-9a-f]/ {print $$1}' $(DECOMP)/config/overlays.$(VERSION).txt)
# Battle effect modules (FF9.IMG dir 13) built natively; the rest run in the effect VM (port/game/effect_bridge.c).
# Only complete C (no INCLUDE_ASM) is used (tools/ff9sym.py native_fxmods); the build needs no disc.
FXNATIVE ?= $(notdir $(wildcard $(DECOMP)/src/fxmod/fx_*))
export FXNATIVE
FXMODS   := $(foreach m,$(FXNATIVE),$(if $(wildcard $(DECOMP)/src/fxmod/$(m)/*.c),\
              $(if $(shell grep -l INCLUDE_ASM $(DECOMP)/src/fxmod/$(m)/*.c),,$(m))))
BINS     := main $(addprefix ovl_,$(OVLS)) $(FXMODS)

# Decomp C paths relative to the source root, without .c, in link priority order:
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
weak_src  = $(filter src_equiv/% docs/wip/%,$(1))
header_of = $(if $(filter main,$(1)),ff9.h,$(if $(filter fx_%,$(1)),btlfx_mod.h,$(1).h))

# Prepare sources and symbol inputs for the Win32 single-screen front end.
SINGLE := $(BUILD)/single-screen

# The save overlay lists 99 files across seven emulated memory cards (port/psx/card.c).
# Use a generated header to size its state for that list.
SAVE_FILES  := 99
SAVE_HEADER := $(SINGLE)/gen/include/ovl_39.h
PORT_HDRS   := $(wildcard port/include/*.h) $(SAVE_HEADER)
DECOMP_HDRS := $(wildcard $(DECOMP)/include/*.h)

# Run PAL content at 60 Hz and use the non-matching C implementations where available.
VERSION_DEFS  := -DVERSION_$(shell echo $(VERSION) | tr a-z A-Z)=1 $(if $(filter $(PAL_VERSIONS),$(VERSION)),-DVERSION_PAL=1) \
                 -DPAL_TV=0 -DNON_MATCHING -DFF9_VERSION='"$(VERSION)"'
# PS1 semantics: signed char, no strict aliasing, wrapping overflow; K&R-era C (gcc 2.8) needs gnu89 + permissive.
DECOMP_CFLAGS := -std=gnu89 -fpermissive -O2 -g -fsigned-char -fno-strict-aliasing -fwrapv \
                 -fno-delete-null-pointer-checks -fno-builtin-memcpy -ffunction-sections -fdata-sections -w \
                 -I$(DECOMP)/include -Iport/include -include port_prelude.h \
                 $(VERSION_DEFS) \
                 $(addprefix -I,$(wildcard $(DECOMP)/src_equiv/*/)) # their "../src_equiv.h" resolves from here
PORT_CFLAGS   := -std=gnu17 -O2 -g -fno-strict-aliasing -Wall -Wextra -Wno-unused-parameter -Wno-builtin-declaration-mismatch -ffunction-sections -fdata-sections \
                 -Iport/include -isystem $(DECOMP)/include $(VERSION_DEFS)

# port/game/ includes the decomp's headers, whose inline helpers call functions declared only for other binaries
GAME_CFLAGS   := -Wno-error=implicit-function-declaration -Wno-implicit-function-declaration

$(SAVE_HEADER): $(DECOMP)/include/ovl_39.h Makefile
	@mkdir -p $(dir $@)
	@test "$$(grep -c '^#define SAVE_FILES   15 ' $<)" = 1 || { echo "$<: SAVE_FILES is not where the Makefile expects it"; exit 1; }
	@sed 's/^#define SAVE_FILES   15 /#define SAVE_FILES   $(SAVE_FILES) /' $< > $@

# The generated save header takes precedence over the original decomp header.
SINGLE_GAME := anim_key disc_change effect_bridge effect_exports effect_native field_mesh file_copy libcrypt \
               mesh_native movie rot_native save_touch scenario scenario_battle scenario_field spu_regs \
               wm_mesh world_faces world_native world_verts
SINGLE_SRCS := $(wildcard port/psx/*.c) $(addprefix port/game/,$(addsuffix .c,$(SINGLE_GAME)))

single-screen-inputs: $(SINGLE)/port.rsp $(SINGLE)/config/renames.txt $(SINGLE)/config/overrides.txt \
                      $(addprefix $(SINGLE)/portified/,$(addsuffix .c,$(DECOMP_SRCS)))

# Compiler response file for the shared PS1 and single-screen game sources.
$(SINGLE)/port.rsp: Makefile $(SINGLE_SRCS) $(SAVE_HEADER)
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
