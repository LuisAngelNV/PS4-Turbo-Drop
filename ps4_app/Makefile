# PS4 TurboDrop Makefile (OpenOrbis PS4 Toolchain + Host test target)

TITLE       := PS4 TurboDrop
TITLE_ID    := TDRO00001
CONTENT_ID  := IV0000-TDRO00001_00-PS4TURBODROP0001
VERSION     := 01.00

SRCS := \
	src/main.c \
	src/server.c \
	src/tar_stream.c \
	src/fs_utils.c \
	src/sha256.c \
	src/pkg_install.c \
	src/ps4_sandbox.c \
	src/qrcode.c \
	src/display.c

HOST_CC     ?= cc
HOST_CFLAGS := -std=gnu11 -O2 -Wall -Wextra -Iinclude -pthread
HOST_BIN    := build/ps4turbodrop-host

.PHONY: all ps4 host clean embed-web

all: ps4

embed-web:
	python3 ../tools/embed_web.py

host:
	@mkdir -p build
	$(HOST_CC) $(HOST_CFLAGS) $(SRCS) -o $(HOST_BIN)

# --- OpenOrbis PS4 Target ---
ifndef OO_PS4_TOOLCHAIN
OO_PS4_TOOLCHAIN := /opt/OpenOrbis/PS4Toolchain
endif

CC      := clang
LD      := ld.lld
FSELF   := $(shell command -v create-fself 2>/dev/null || echo $(OO_PS4_TOOLCHAIN)/bin/linux/create-fself)
GP4TOOL := $(shell command -v create-gp4 2>/dev/null || echo $(OO_PS4_TOOLCHAIN)/bin/linux/create-gp4)
PKGTOOL_BIN := $(shell command -v PkgTool.Core 2>/dev/null || echo dotnet $(OO_PS4_TOOLCHAIN)/bin/linux/PkgTool.Core.dll)

ORBIS_CFLAGS := \
	--target=x86_64-pc-freebsd12-elf \
	-fPIC -funwind-tables -O2 -std=gnu11 \
	-D__ORBIS__ -Iinclude \
	-I$(OO_PS4_TOOLCHAIN)/include \
	-I$(OO_PS4_TOOLCHAIN)/include/orbis

ORBIS_LIBS := \
	-L$(OO_PS4_TOOLCHAIN)/lib \
	-lc -lkernel -lSceNet -lSceNetCtl -lScePad -lSceUserService

ifdef LIBJBC_DIR
ORBIS_CFLAGS += -DHAVE_LIBJBC
LIBJBC_CFLAGS := --target=x86_64-pc-freebsd12-elf -fPIC -O2 -std=gnu99 -I$(LIBJBC_DIR) -isystem $(OO_PS4_TOOLCHAIN)/include
LIBJBC_SRCS  := $(wildcard $(LIBJBC_DIR)/jailbreak.c $(LIBJBC_DIR)/kernelrw.c $(LIBJBC_DIR)/utils.c)
endif

ifeq ($(USE_SDL2),1)
ORBIS_CFLAGS += -DHAVE_SDL2 -I$(OO_PS4_TOOLCHAIN)/include/SDL2
ORBIS_LIBS   += -lSDL2 -lSceVideoOut -lSceAudioOut
endif

PS4_BUILD := build/ps4
PS4_OBJS  := $(patsubst %.c,$(PS4_BUILD)/%.o,$(SRCS))
ifdef LIBJBC_DIR
PS4_OBJS  += $(patsubst $(LIBJBC_DIR)/%.c,$(PS4_BUILD)/libjbc_%.o,$(LIBJBC_SRCS))
endif

PS4_ELF   := $(PS4_BUILD)/app.elf
PS4_OELF  := $(PS4_BUILD)/app.oelf
STAGE_DIR := $(PS4_BUILD)/stage
EBOOT_BIN := $(STAGE_DIR)/eboot.bin
PARAM_SFO := $(STAGE_DIR)/sce_sys/param.sfo
GP4_FILE  := $(STAGE_DIR)/$(CONTENT_ID).gp4
PKG_OUT   := $(PS4_BUILD)/PS4TurboDrop.pkg

ps4: $(PKG_OUT)

$(PS4_BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(ORBIS_CFLAGS) -c $< -o $@

ifdef LIBJBC_DIR
$(PS4_BUILD)/libjbc_%.o: $(LIBJBC_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(LIBJBC_CFLAGS) -c $< -o $@
endif

$(PS4_ELF): $(PS4_OBJS)
	$(LD) -m elf_x86_64 -pie --script $(OO_PS4_TOOLCHAIN)/link.x --eh-frame-hdr \
		-o $@ $(OO_PS4_TOOLCHAIN)/lib/crt1.o $(PS4_OBJS) $(ORBIS_LIBS)

$(EBOOT_BIN): $(PS4_ELF)
	@mkdir -p $(STAGE_DIR)
	$(FSELF) -in $(PS4_ELF) --out $(PS4_OELF) --eboot $@ --paid 0x3800000000000011

$(PARAM_SFO):
	@mkdir -p $(STAGE_DIR)/sce_sys
	$(PKGTOOL_BIN) sfo_new $@
	$(PKGTOOL_BIN) sfo_setentry $@ APP_TYPE --type Integer --maxsize 4 --value 1
	$(PKGTOOL_BIN) sfo_setentry $@ APP_VER --type Utf8 --maxsize 8 --value "$(VERSION)"
	$(PKGTOOL_BIN) sfo_setentry $@ ATTRIBUTE --type Integer --maxsize 4 --value 0
	$(PKGTOOL_BIN) sfo_setentry $@ CATEGORY --type Utf8 --maxsize 4 --value "gd"
	$(PKGTOOL_BIN) sfo_setentry $@ CONTENT_ID --type Utf8 --maxsize 48 --value "$(CONTENT_ID)"
	$(PKGTOOL_BIN) sfo_setentry $@ DOWNLOAD_DATA_SIZE --type Integer --maxsize 4 --value 0
	$(PKGTOOL_BIN) sfo_setentry $@ FORMAT --type Utf8 --maxsize 4 --value "obs"
	$(PKGTOOL_BIN) sfo_setentry $@ SYSTEM_VER --type Integer --maxsize 4 --value 0
	$(PKGTOOL_BIN) sfo_setentry $@ TITLE --type Utf8 --maxsize 128 --value "$(TITLE)"
	$(PKGTOOL_BIN) sfo_setentry $@ TITLE_ID --type Utf8 --maxsize 12 --value "$(TITLE_ID)"
	$(PKGTOOL_BIN) sfo_setentry $@ VERSION --type Utf8 --maxsize 8 --value "$(VERSION)"

$(PKG_OUT): $(EBOOT_BIN) $(PARAM_SFO)
	@mkdir -p $(STAGE_DIR)/sce_sys/about $(STAGE_DIR)/sce_module
	@cp -f pkg/icon0.png $(STAGE_DIR)/sce_sys/icon0.png
	@cp -f pkg/pic0.png $(STAGE_DIR)/sce_sys/pic0.png
	@RIGHT_SPRX=$$(find $(OO_PS4_TOOLCHAIN) -name "right.sprx" -type f | head -n 1); \
	if [ -n "$$RIGHT_SPRX" ]; then cp -f "$$RIGHT_SPRX" $(STAGE_DIR)/sce_sys/about/right.sprx; echo "Copied $$RIGHT_SPRX"; fi
	@LIBC_PRX=$$(find $(OO_PS4_TOOLCHAIN) -name "libc.prx" -type f | head -n 1); \
	if [ -n "$$LIBC_PRX" ]; then cp -f "$$LIBC_PRX" $(STAGE_DIR)/sce_module/libc.prx; echo "Copied $$LIBC_PRX"; fi
	@FIOS_PRX=$$(find $(OO_PS4_TOOLCHAIN) -name "libSceFios2.prx" -type f | head -n 1); \
	if [ -n "$$FIOS_PRX" ]; then cp -f "$$FIOS_PRX" $(STAGE_DIR)/sce_module/libSceFios2.prx; echo "Copied $$FIOS_PRX"; fi
	@rm -f $(GP4_FILE)
	@cd $(STAGE_DIR) && FILES=$$(find . -type f | sed 's|^\./||' | sort | paste -sd ' ' -) && \
		echo "GP4 files: $$FILES" && \
		$(GP4TOOL) -out $(notdir $(GP4_FILE)) --content-id=$(CONTENT_ID) --files "$$FILES"
	$(PKGTOOL_BIN) pkg_build $(GP4_FILE) $(PS4_BUILD)
	@PKG_GEN=$$(ls -1 $(PS4_BUILD)/*.pkg | head -n 1); \
	if [ -n "$$PKG_GEN" ] && [ "$$PKG_GEN" != "$(PKG_OUT)" ]; then mv "$$PKG_GEN" $(PKG_OUT); fi
	@echo "Built PS4 package: $(PKG_OUT)"

clean:
	rm -rf build
