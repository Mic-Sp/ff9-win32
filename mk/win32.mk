# MinGW x86 uses the single-screen front end and its own COFF link metadata.
SDL_DIR ?= ../deps/SDL2-2.30.11/i686-w64-mingw32
WIN := $(BUILD)/win32
WG := $(WIN)/gen
WTOOL := i686-w64-mingw32
WCC := $(WTOOL)-gcc
WCXX := $(WTOOL)-g++
WFLAGS := -O2 -mno-ms-bitfields -DPORT_SINGLE_SCREEN -iquote$(SINGLE)/gen/include
# Reserve __main for MinGW constructor dispatch. Rename the SN runtime hook
# in game code, its irq.c implementation and the native pointer table.
WDECOMP_SN := -D__main=psx_sn_main
$(WIN)/port/psx/irq.o: private WFLAGS += $(WDECOMP_SN)
WHDRS := $(PORT_HDRS) $(DECOMP_HDRS) mk/win32.mk
WOBJ := $(addprefix $(WIN)/obj/,$(addsuffix .o,$(DECOMP_SRCS)))
# The Win32 source glob includes mod_registry.c, mod_watch.c and the override loaders.
WPORT := $(patsubst port/%.c,$(WIN)/port/%.o,$(SINGLE_SRCS) $(wildcard port/win32/*.c))
WNS := $(WOBJ:$(WIN)/obj/%=$(WIN)/nsobj/%)

.PRECIOUS: $(WIN)/portified/%.c
$(WIN)/portified/%.c: $(SINGLE)/portified/%.c tools/portify.py
	@mkdir -p $(dir $@)
	@$(PYTHON) tools/portify.py $< $@.tmp --win32-object $*
	@mv $@.tmp $@

$(WIN)/obj/%.o: $(WIN)/portified/%.c $(WHDRS)
	@mkdir -p $(dir $@)
	@$(WCC) $(WFLAGS) $(WDECOMP_SN) $(DECOMP_CFLAGS) -DPORT_HEADER='"$(call header_of,$(call bin_of,$*))"' -DPORT_BIN_$(call bin_of,$*) -c $< -o $@

$(WIN)/port/%.o: port/%.c $(WHDRS)
	@mkdir -p $(dir $@)
	@$(WCC) $(WFLAGS) $(PORT_CFLAGS) -I$(SDL_DIR)/include -DPORT_DISC_PACK $(if $(filter game/%,$*),$(GAME_CFLAGS)) -c $< -o $@

$(filter $(WIN)/port/win32/%,$(WPORT)): $(wildcard port/win32/*.h)
$(WIN)/port/win32/audio_vorbis.o: third_party/stb/stb_vorbis.c

$(WG)/fxmods.list: FORCE
	@mkdir -p $(WG)
	@echo '$(FXMODS)' | cmp -s - $@ || echo '$(FXMODS)' > $@

$(WG)/stamp: $(WOBJ) $(WG)/fxmods.list tools/gen_link.py tools/ff9sym.py tools/psxlink.py config/xrefs.txt config/raw_data.txt
	@GEN=$(WG) $(PYTHON) tools/gen_link.py --coff --nm $(WTOOL)-nm $(WIN)/obj
	@touch $@

$(WG)/psx_syms_port.ld: $(wildcard port/*/*.c port/*/*.h) tools/gen_link.py tools/ff9sym.py
	@mkdir -p $(WG)
	@GEN=$(WG) $(PYTHON) tools/gen_link.py --coff --port-syms $@

$(WG)/overrides.txt: $(SINGLE)/config/overrides.txt mk/win32.mk
	@mkdir -p $(WG)
	@awk '/^[^#[:space:]]/ {print "_" $$1}' $< > $@

$(WIN)/nsobj/%.o: $(WIN)/obj/%.o $(WG)/stamp $(WG)/overrides.txt $(SINGLE)/config/renames.txt
	@mkdir -p $(dir $@)
	@$(WTOOL)-objcopy $(if $(call weak_src,$*),--weaken) --redefine-syms=$(WG)/redefine_$(call bin_of,$*).txt $< $@.tmp
	@$(WTOOL)-objcopy $(shell awk '$$1 == "$*" {printf "--redefine-sym _%s=_%s ", $$2, $$3}' $(SINGLE)/config/renames.txt) --weaken-symbols=$(WG)/overrides.txt $@.tmp $@
	@rm -f $@.tmp

$(WG)/tramp_x86.o: $(WG)/stamp
	@$(WCC) $(WFLAGS) -c $(WG)/tramp_x86.s -o $@.tmp
	@$(WTOOL)-objcopy --redefine-sym ___main=_psx_sn_main $@.tmp $@
	@rm -f $@.tmp

# MinGW emits section-backed .weak.<symbol>.<owner> defaults and absolute
# zero aliases for declarations. Give ld one real fallback per symbol in
# link order. PROVIDE lets a strong definition override it.
$(WG)/weak_defaults.ld: $(WPORT) $(WG)/tramp_x86.o mk/win32.mk
	@$(WTOOL)-nm -g --defined-only $(WPORT) $(WG)/tramp_x86.o > $@.nm
	@awk '$$2 ~ /^[TDBR]$$/ && $$3 ~ /^\.weak\._/ { \
		split($$3, parts, /\./); name = parts[3]; \
		if (!seen[name]++) print "PROVIDE(" name " = " $$3 ");" \
	}' $@.nm > $@.tmp
	@mv $@.tmp $@
	@rm -f $@.nm

$(WIN)/psxrel.bin: $(WG)/stamp tools/gen_relocs.py
	@DECOMP=$(DECOMP) $(PYTHON) tools/gen_relocs.py $(WG)/linkinfo.json $@ $(WG)/relocs_report.txt

WIMGUI := third_party/imgui
WLAUNCH := $(WIN)/launcher
WIMGUI_SRC := imgui imgui_draw imgui_tables imgui_widgets backends/imgui_impl_sdl2
WIMGUI_OBJ := $(addprefix $(WLAUNCH)/imgui/,$(addsuffix .o,$(WIMGUI_SRC)))
WLAUNCH_OBJ := $(WLAUNCH)/main.o $(WLAUNCH)/ff9_asset_importer.o $(WLAUNCH)/LzmaDec.o $(WIMGUI_OBJ) $(WLAUNCH)/imgui/backends/imgui_impl_opengl2.o
WQUICKMENU_OBJ := $(WIN)/port/win32/gl_quickmenu.o $(WIMGUI_OBJ) $(WLAUNCH)/imgui/backends/imgui_impl_opengl3.o
WIMGUI_FLAGS := -O2 -std=c++17 -Wall -Wextra -I$(WIMGUI) -I$(SDL_DIR)/include/SDL2

$(WIN)/ff9.exe: $(WNS) $(WG)/tramp_x86.o $(WPORT) $(WQUICKMENU_OBJ) $(WG)/psx_syms_port.ld $(WG)/weak_defaults.ld
	@echo "LD   $@"
	@$(WCXX) $(WFLAGS) -static-libgcc -static-libstdc++ -Wl,--disable-dynamicbase,--disable-reloc-section,--defsym=_psx_ram=0x10000000 \
		-o $@ $(WNS) $(WG)/tramp_x86.o $(WPORT) $(WQUICKMENU_OBJ) $(WG)/psx_syms.ld $(WG)/psx_syms_port.ld $(WG)/weak_defaults.ld -Wl,-Map,$(WIN)/ff9.map -L$(SDL_DIR)/lib -lSDL2 -lm

$(WIN)/port/win32/gl_quickmenu.o: port/win32/gl_quickmenu.cpp mk/win32.mk
	@mkdir -p $(dir $@)
	@$(WCXX) $(WIMGUI_FLAGS) -MMD -MP -c $< -o $@

$(WLAUNCH)/main.o: port/win32/launcher/main.cpp mk/win32.mk
	@mkdir -p $(dir $@)
	@$(WCXX) $(WIMGUI_FLAGS) -MMD -MP -c $< -o $@

$(WLAUNCH)/ff9_asset_importer.o: tools/ff9_asset_importer.c tools/third_party/stb_truetype.h tools/third_party/LzmaDec.h tools/third_party/7zTypes.h mk/win32.mk
	@mkdir -p $(dir $@)
	@$(WCC) -O2 -std=gnu11 -Wall -Wextra -DFF9_IMPORTER_LIBRARY -Itools -isystem tools/third_party -MMD -MP -c $< -o $@

$(WLAUNCH)/LzmaDec.o: tools/third_party/LzmaDec.c mk/win32.mk
	@mkdir -p $(dir $@)
	@$(WCC) -O2 -std=gnu11 -Wall -Wextra -MMD -MP -c $< -o $@

$(WLAUNCH)/imgui/%.o: $(WIMGUI)/%.cpp mk/win32.mk
	@mkdir -p $(dir $@)
	@$(WCXX) $(WIMGUI_FLAGS) -MMD -MP -c $< -o $@

-include $(sort $(WLAUNCH_OBJ:.o=.d) $(WQUICKMENU_OBJ:.o=.d))

# mod_registry.o includes the header-only parser in mod_json.h.
$(WIN)/ff9_launcher.exe: $(WLAUNCH_OBJ) $(WIN)/port/win32/disc_setup.o $(WIN)/port/win32/mod_registry.o
	@echo "LD   $@"
	@$(WCXX) -mwindows -static-libgcc -static-libstdc++ -o $@ $^ \
		-L$(SDL_DIR)/lib -lSDL2 -lopengl32 -lole32 -luuid -lshell32

.PHONY: win32
win32: $(WIN)/SDL2.dll single-screen-inputs $(WIN)/ff9.exe $(WIN)/psxrel.bin $(WIN)/ff9_launcher.exe

$(WIN)/SDL2.dll: $(SDL_DIR)/bin/SDL2.dll
	@mkdir -p $(dir $@)
	@cp $< $@
