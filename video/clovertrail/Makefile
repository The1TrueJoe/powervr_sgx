# SPDX-License-Identifier: MIT
#
# VA-API driver for the Clover Trail MSVDX: the H.264 decoder of AOSP
# psb_video (pnw path, MIT) ported to libva 2.x on top of the vxdu backend,
# which talks to the msvdx kernel module.
#
#   make        pvr_drv_video.so for the build machine's architecture
#   make cc32   compile every unit for i386 only (no link: CI check)
#   make clean
#
# The tablet is i386, so the .so that gets installed is built there, against
# its own 32-bit libva and libdrm. A host-native build is for development and
# for the compiler check, not for deployment.

CC      ?= gcc
CFLAGS  ?= -O2 -g -fPIC
# -fcommon: psb_drv_debug.h defines globals without "extern" (2015 style).
CFLAGS  += -Wall -Wno-unused-parameter -Wno-unused-variable -Wno-unused-but-set-variable \
           -Wno-pointer-sign -Wno-sign-compare -Wno-missing-field-initializers \
           -fcommon \
           -D_GNU_SOURCE -DDEBUG -DLINUX -DPSB_PORT_PC -DPSBVIDEO_MRST -DPSBVIDEO_MFLD \
           -DPSBVIDEO_MRFL_DEC
CPPFLAGS += -Iinclude -Isrc -Isrc/hwdefs -Iwinsys -I../../drm/msvdx -I. \
           $(shell pkg-config --cflags libdrm 2>/dev/null)
LDFLAGS += -shared -Wl,--no-undefined
LIBS    += -lpthread -lm -ldl -ldrm

SRCS = src/psb_drv_video.c \
       src/object_heap.c \
       src/psb_buffer.c \
       src/psb_cmdbuf.c \
       src/psb_surface.c \
       src/psb_drv_debug.c \
       src/pnw_H264.c \
       src/pnw_cmdbuf.c \
       src/pnw_hostcode.c \
       src/pnw_hostheader.c \
       src/tng_vld_dec.c \
       src/port_glue.c \
       winsys/psb_ws_vxdu.c \
       winsys/vxdk.c

OBJS = $(SRCS:.c=.o)
TARGET = pvr_drv_video.so

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)

%.o: %.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<

# Every unit compiles as i386: the deployed .so is 32-bit, and a unit that only
# builds 64-bit would break on the tablet.
cc32:
	for f in $(SRCS); do $(CC) -m32 $(CFLAGS) $(CPPFLAGS) -c -o /dev/null $$f || exit 1; done

# Bring-up path of the root backend, for a machine with the decoder and root.
probe: build/root-backend-smoke
build/root-backend-smoke: tests/root-backend-smoke.c winsys/vxdu.c winsys/vxdu.h | build
	$(CC) $(CFLAGS) $(CPPFLAGS) -Iwinsys tests/root-backend-smoke.c winsys/vxdu.c -o $@

# Reopening the node with a BO in the cache. Run it on the tablet.
reopen: build/reopen
build/reopen: tests/reopen.c winsys/vxdk.c winsys/vxdu.h | build
	$(CC) $(CFLAGS) $(CPPFLAGS) tests/reopen.c winsys/vxdk.c -o $@ $(LIBS)

# Two VADisplays in one process. Needs libva; run it on the tablet.
two-displays: build/two-displays
build/two-displays: tests/two-displays.c | build
	$(CC) $(CFLAGS) $< -o $@ -lva -lva-drm -lpthread

build:
	mkdir -p $@

clean:
	rm -f $(OBJS) $(TARGET)
	rm -rf build

.PHONY: all clean cc32 probe reopen two-displays
