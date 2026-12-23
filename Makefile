# Castlevania: Aria of Sorrow for Nintendo 3DS, built on the cvaos
# decompilation. Needs devkitPro (devkitARM, libctru, citro3d, the 3DS tools)
# and Python 3; the ROM is only needed on the console.
#
#   make            build/cvaos.3dsx
#   make clean
#
# PYTHON=...  the Python 3 command (on Windows: PYTHON=py)
# V=1         show the commands

.DEFAULT_GOAL := all
.DELETE_ON_ERROR:

include $(DEVKITPRO)/devkitARM/3ds_rules

PYTHON ?= python3

APP_TITLE := Castlevania: Aria of Sorrow
VERSION := $(shell sed -n 's/^.define CVAOS_VERSION "\(.*\)"/\1/p' platform/common/version.h)
APP_DESCRIPTION := Native port for 3DS, v$(VERSION)$(if $(strip $(DEV)),-dev)
APP_AUTHOR :=
APP_ICON := icon.png

ARCH := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft -marm -mword-relocations
COMMON_FLAGS := $(ARCH) -O2 -g -ffunction-sections -fno-strict-aliasing -fwrapv

# DEV=DIR: a development build with the hooks of platform/common/dev.h from
# the sources in DIR/common and DIR/3ds (not part of this repository)
ifneq ($(strip $(DEV)),)
B := build/dev
DEV_FLAGS := -DCVAOS_DEV -I$(DEV)/common -I$(DEV)/3ds
else
B := build
endif
GEN := build/gen
OUTPUT := $(B)/cvaos

# ---- the game: the decompiled sources, adapted by tools/prepare.py ----

GAME_SRC := $(sort $(shell find decomp/src -name '*.c' 2>/dev/null))
ifeq ($(GAME_SRC),)
ifneq ($(MAKECMDGOALS),clean)
$(error decomp/ is empty: run "git submodule update --init")
endif
endif
GAME_OBJ := $(GAME_SRC:decomp/src/%.c=build/game/%.o)
GAME_FLAGS := $(COMMON_FLAGS) -std=gnu89 -fcommon -fno-aggressive-loop-optimizations \
	-DPLATFORM_PC -DNONMATCHING -I$(GEN)/include \
	-Wno-int-conversion -Wno-incompatible-pointer-types -Wno-implicit-function-declaration \
	-Wno-int-to-pointer-cast -Wno-pointer-to-int-cast

# ---- the platform layer ----

PLAT_DIRS := platform/common platform/3ds $(if $(DEV),$(DEV)/common $(DEV)/3ds)
PLAT_SRC := $(foreach d,$(PLAT_DIRS),$(wildcard $(d)/*.c))
PLAT_ASM := $(wildcard platform/3ds/*.S)
PLAT_OBJ := $(addprefix $(B)/platform/,$(notdir $(PLAT_SRC:.c=.o) $(PLAT_ASM:.S=.o)))
# -fno-math-errno: sqrtf and the like become single VFP instructions
PLAT_FLAGS := $(COMMON_FLAGS) -std=gnu99 -fno-math-errno -D__3DS__ $(DEV_FLAGS) \
	-Iplatform/common -Iplatform/3ds -I$(B) -I$(GEN)/include -I$(CTRULIB)/include
vpath %.c $(PLAT_DIRS)
vpath %.S platform/3ds

OBJ := $(GAME_OBJ) $(PLAT_OBJ)

.PHONY: all clean
all: $(OUTPUT).3dsx

clean:
	rm -rf build

$(GEN)/report.txt: tools/prepare.py overrides.txt replacements.txt romdata.txt $(GAME_SRC) \
		$(shell find decomp/include platform/common/append -type f 2>/dev/null)
	$(SILENTMSG) prepare the game sources
	$(SILENTCMD)mkdir -p build
	$(SILENTCMD)$(PYTHON) tools/prepare.py --out $(GEN)

$(GAME_OBJ): build/game/%.o: $(GEN)/report.txt
	$(SILENTMSG) $*.c
	$(SILENTCMD)mkdir -p $(@D)
	$(SILENTCMD)$(CC) $(GAME_FLAGS) -w -c $(GEN)/src/$*.c -o $@

$(B)/platform/%.o: %.c $(GEN)/report.txt
	$(SILENTMSG) $(notdir $<)
	$(SILENTCMD)mkdir -p $(@D)
	$(SILENTCMD)$(CC) $(PLAT_FLAGS) -MMD -MP -c $< -o $@

# the commit the program is built from, for the log: written when it changes
BUILD_ID := $(shell git describe --tags --always --dirty 2>/dev/null || echo unknown)
.PHONY: build_id
$(B)/build_id.h: build_id
	$(SILENTCMD)mkdir -p $(@D)
	$(SILENTCMD)echo '#define CVAOS_BUILD "$(BUILD_ID)"' > $@.new
	$(SILENTCMD)cmp -s $@.new $@ && rm $@.new || mv $@.new $@
# (main.c has the time of the build too: compiled whenever anything else is)
$(B)/platform/main.o: $(B)/build_id.h $(filter-out $(B)/platform/main.o,$(OBJ))

$(B)/platform/%.o: %.S
	$(SILENTMSG) $(notdir $<)
	$(SILENTCMD)mkdir -p $(@D)
	$(SILENTCMD)$(CC) $(ARCH) -c $< -o $@

# ---- link ----
# The game's data that is not C yet or is listed in romdata.txt stays in the
# ROM, which the port maps at its GBA address: the symbols the objects leave
# undefined and gba_symbols.txt knows become absolute addresses.

$(B)/gba_syms.ld: $(OBJ) gba_symbols.txt tools/gen_syms.py
	$(file >$(B)/objects.rsp,$(OBJ))
	$(SILENTCMD)$(PREFIX)nm @$(B)/objects.rsp > $(B)/objects.txt
	$(SILENTCMD)$(PYTHON) tools/gen_syms.py gba_symbols.txt $(B)/objects.txt $@

# --no-gc-sections: functions referenced only from ROM data must stay
$(OUTPUT).elf: $(B)/gba_syms.ld tools/fixrelocs.py
	$(SILENTMSG) link
	$(SILENTCMD)$(CC) -specs=3dsx.specs -g $(ARCH) -Wl,-Map,$(OUTPUT).map -Wl,--no-gc-sections \
		@$(B)/objects.rsp $(B)/gba_syms.ld -L$(CTRULIB)/lib -lcitro3d -lctru -lm -o $@
	$(SILENTCMD)$(PYTHON) tools/fixrelocs.py $@

# ---- romfs (shader, GBA -> 3DS function map) and the .3dsx ----

$(B)/romfs/gpu.shbin: platform/3ds/gpu.v.pica
	$(SILENTCMD)mkdir -p $(@D)
	$(SILENTCMD)picasso -o $@ $<

$(B)/romfs/funcmap.txt: $(OUTPUT).elf gba_symbols.txt tools/gen_funcmap.py
	$(SILENTCMD)mkdir -p $(@D)
	$(SILENTCMD)$(PREFIX)nm $< > $(B)/cvaos.nm
	$(SILENTCMD)$(PYTHON) tools/gen_funcmap.py gba_symbols.txt $(B)/cvaos.nm $@

$(OUTPUT).smdh: Makefile icon.png platform/common/version.h
	$(SILENTCMD)mkdir -p $(@D)
	$(SILENTCMD)smdhtool --create "$(APP_TITLE)" "$(APP_DESCRIPTION)" "$(APP_AUTHOR)" $(APP_ICON) $@

$(OUTPUT).3dsx: $(OUTPUT).elf $(OUTPUT).smdh $(B)/romfs/gpu.shbin $(B)/romfs/funcmap.txt
	$(SILENTCMD)3dsxtool $< $@ --smdh=$(OUTPUT).smdh --romfs=$(B)/romfs
	$(SILENTMSG) built $@

-include $(PLAT_OBJ:.o=.d)
