# MPP_CFLAGS / MPP_LIBS override where MPP comes from, RGA_CFLAGS / RGA_LIBS (below) do the same for librga; with
# static libraries and EXPORT_MAP=debian/bundled.map the driver carries both and exports only its entry point.
MPP_CFLAGS ?= -I/usr/include/rockchip
MPP_LIBS   ?= -lrockchip_mpp

# CFLAGS, CPPFLAGS and LDFLAGS belong to the caller: a package build passes the distribution's hardening flags in them
# (dpkg-buildflags). What the driver itself needs is in DRV_CFLAGS, DRV_LDFLAGS and DRV_LIBS; these come last on the
# command line, so the caller cannot switch off what the driver needs.
CC      := gcc
CFLAGS  ?= -O2
DRV_CFLAGS  := -Wall -Wextra -fPIC \
               $(shell pkg-config --cflags libva 2>/dev/null) \
               $(MPP_CFLAGS)
DRV_LDFLAGS := -shared -Wl,-z,defs
DRV_LIBS    := $(shell pkg-config --libs libva 2>/dev/null) \
               $(MPP_LIBS) -lpthread -ldl
ifneq ($(EXPORT_MAP),)
DRV_LDFLAGS += -Wl,--version-script=$(EXPORT_MAP)
endif

# RK3588 RGA 2D engine: the 10-bit NV15 -> P010 conversion and the optional 8-bit copy run on it.
#   RGA=required (default)  stop when librga is missing, so a build never silently loses the RGA lane
#                           (the v2.2.0 release download was built without it by accident)
#   RGA=no                  build without it; every copy then runs on the CPU
# RGA_CFLAGS / RGA_LIBS override the pkg-config lookup (e.g. headers unpacked from librga-dev).
RGA ?= required
ifneq ($(RGA),no)
RGA_CFLAGS ?= $(shell pkg-config --cflags librga 2>/dev/null)
RGA_LIBS   ?= $(shell pkg-config --libs librga 2>/dev/null)
ifeq ($(strip $(RGA_LIBS)),)
ifneq ($(filter-out clean,$(or $(MAKECMDGOALS),all)),)
$(error librga not found (no librga.pc): install librga-dev, pass RGA_CFLAGS= and RGA_LIBS=, or build with RGA=no)
endif
endif
DRV_CFLAGS += -DHAVE_RGA $(RGA_CFLAGS)
DRV_LIBS   += $(RGA_LIBS)
endif

TARGET  := rockchip_drv_video.so
SRCS    := src/rockchip_drv_video.c src/import.c src/vpp.c src/h264.c src/hevc.c src/av1.c src/av1/gstav1bitwriter.c src/av1/gstcompat.c
OBJS    := $(SRCS:.c=.o)
INSTALL_DIR := /usr/lib/aarch64-linux-gnu/dri

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) $(DRV_CFLAGS) $(LDFLAGS) $(DRV_LDFLAGS) -o $@ $^ $(DRV_LIBS)

src/av1/%.o: src/av1/%.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DRV_CFLAGS) -Isrc/av1 -DGST_USE_UNSTABLE_API -Wno-unused-function -Wno-unused-parameter -c $< -o $@

src/%.o: src/%.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(DRV_CFLAGS) -Isrc -Isrc/av1 -DGST_USE_UNSTABLE_API -Wno-unused-function -c $< -o $@

install: $(TARGET)
	sudo install -m 755 $(TARGET) $(INSTALL_DIR)/

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all install clean
