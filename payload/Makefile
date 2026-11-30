# SPDX-License-Identifier: GPL-3.0-or-later
# make TARGET=ps5   -> ../out/ps5/wup-ps5.elf   (needs PS5_PAYLOAD_SDK; scripts/build.sh runs this in the build image)
# make TARGET=host  -> ../out/host/wup-ps5-sim
# Libraries come from scripts/deps.sh (../out/$(TARGET)/deps); ProsperoSunshine's platform sources from ../.cache/src.
TARGET ?= ps5
ROOT   := $(abspath ..)
OUT    := $(ROOT)/out/$(TARGET)
DEPS   := $(OUT)/deps
PROS   := $(ROOT)/.cache/src/prospero/src
OBJDIR := $(OUT)/obj

SRCS := src/main.c src/config.c src/input.c src/motion.c src/stream.c src/overlay.c third_party/wupstream/wupstream.c
CFLAGS := -MMD -MP -O2 -g -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Isrc -Ithird_party/wupstream -I$(DEPS)/include
LIBS := $(DEPS)/lib/libavcodec.a $(DEPS)/lib/libswscale.a $(DEPS)/lib/libavutil.a $(DEPS)/lib/libx264.a

ifeq ($(TARGET),ps5)
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
BIN := $(OUT)/wup-ps5.elf
# ProsperoSunshine's platform layer, compiled as it is (GPL-3.0-only)
PROS_SRCS := $(PROS)/platform/ps5/capture.c $(PROS)/platform/ps5/ra_resolve.c $(PROS)/platform/ps5/diag.c \
             $(PROS)/platform/ps5/pad.c
SRCS += src/backend_ps5.c $(PROS_SRCS)
CFLAGS += -I$(PROS) -I$(PROS)/platform/ps5
LDLIBS := -lpthread
STRIP_BIN := $(STRIP)
else
CC  := clang-18
BIN := $(OUT)/wup-ps5-sim
SRCS += src/backend_sim.c
LDLIBS := -lpthread -lm
STRIP_BIN := llvm-strip-18
endif

OBJS := $(patsubst %.c,$(OBJDIR)/%.o,$(subst $(PROS)/,prospero/,$(SRCS)))

# The build's id: a hash of every source and header it is made from (the running copy and one sent over it compare it:
# the same build unloads, another replaces). build_id.h is rewritten only when the hash changes, so main.o follows it.
BUILD_HASH := $(shell cat $(sort $(SRCS) $(wildcard src/*.h third_party/wupstream/*.h $(PROS)/platform/ps5/*.h)) | sha256sum | cut -c1-12)
BUILD_LINE := \#define BUILD_HASH "$(BUILD_HASH)"
ifneq ($(BUILD_LINE),$(shell cat $(OBJDIR)/build_id.h 2>/dev/null))
$(shell mkdir -p $(OBJDIR) && echo '$(BUILD_LINE)' > $(OBJDIR)/build_id.h)
endif
CFLAGS += -I$(OBJDIR)

all: $(BIN)

$(BIN): $(OBJS) $(LIBS)
	$(CC) -o $@.debug $(OBJS) $(LIBS) $(LDLIBS)
	$(STRIP_BIN) -o $@ $@.debug
	@echo "built $@ (with symbols: $@.debug)"

$(OBJDIR)/prospero/%.o: $(PROS)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -w -c -o $@ $<

$(OBJDIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -rf $(OBJDIR) $(BIN)

# send it to the console's ELF loader: make TARGET=ps5 send PS5_HOST=<ps5-ip>
PS5_HOST ?= ps5
PS5_PORT ?= 9021
send: $(BIN)
	$(PS5_DEPLOY) -h $(PS5_HOST) -p $(PS5_PORT) $(BIN)

.PHONY: all clean send

# (each object also depends on the headers it included: -MMD)
-include $(OBJS:.o=.d)
