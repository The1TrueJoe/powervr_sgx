# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# libsgxemu: make, make test, make check-dis UK_RAW=... UK_DIS=...
# Plain C11 and a POSIX make; no dependency past libc.

CC      ?= cc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wno-unused-parameter -fPIC -Iinclude
# JIT=0|1|2: the mode when SGXEMU_JIT is not set (src/usse2_jit.h)
JIT     ?= 2
CFLAGS  += -DSGXEMU_JIT_DEFAULT=$(JIT)
AR      ?= ar
LDLIBS  += -lm
O       ?= build

SRCS := src/core.c src/profile.c src/mmu.c src/pds.c src/usse2.c src/edm.c \
        src/pds_sgx544.c src/sgx544.c src/sgx544_3d.c src/sgx544_ta.c src/usse2_float.c \
        src/sgx544_tex.c src/sgx544_time.c \
        src/usse2_lowp.c src/usse2_jit.c src/usse2_jit_x86.c \
        src/sgx545.c src/sgx545_ta.c src/sgx545_3d.c \
        src/usse1.c src/usse1_opnd.c src/usse1_float.c src/usse1_smp.c src/usse1_jit.c \
        src/pds_sgx545.c src/sgx545_tex.c
OBJS := $(SRCS:src/%.c=$(O)/%.o)
HDRS := include/sgxemu.h src/sgxemu_int.h src/sgxemu_hw.h src/pixel.h src/usse2_jit.h src/usse2_jit_x86.h \
        src/usse2_rsqrcp.h src/usse1.h src/usse1_jit.h src/sgx545.h src/sgx545_3d.h

all: $(O)/libsgxemu.a $(O)/sgxemu-dis $(O)/sgxemu-dis1 $(O)/sgxemu-test $(O)/sgxemu-edm

$(O):
	mkdir -p $(O)

$(O)/%.o: src/%.c $(HDRS) | $(O)
	$(CC) $(CFLAGS) -c -o $@ $<

$(O)/libsgxemu.a: $(OBJS)
	$(AR) rcs $@ $^

$(O)/sgxemu-dis: tests/sgxemu-dis.c $(O)/libsgxemu.a
	$(CC) $(CFLAGS) -o $@ $< $(O)/libsgxemu.a $(LDLIBS)

# the USSE1 decoder's text, for a diff with sgx-disasm's (check-dis1)
$(O)/sgxemu-dis1: tests/sgxemu-dis1.c $(O)/libsgxemu.a
	$(CC) $(CFLAGS) -o $@ $< $(O)/libsgxemu.a $(LDLIBS)

$(O)/sgxemu-usse1-test: tests/usse1-test.c tests/testmem.h $(O)/libsgxemu.a
	$(CC) $(CFLAGS) -o $@ $< $(O)/libsgxemu.a $(LDLIBS)

$(O)/sgxemu-usse1-float-test: tests/usse1-float-test.c tests/testmem.h $(O)/libsgxemu.a
	$(CC) $(CFLAGS) -o $@ $< $(O)/libsgxemu.a $(LDLIBS)

$(O)/sgxemu-sgx545-ta-test: tests/sgx545-ta-test.c tests/testmem.h $(O)/libsgxemu.a
	$(CC) $(CFLAGS) -o $@ $< $(O)/libsgxemu.a $(LDLIBS)

$(O)/sgxemu-sgx545-3d-test: tests/sgx545-3d-test.c tests/testmem.h $(O)/libsgxemu.a
	$(CC) $(CFLAGS) -o $@ $< $(O)/libsgxemu.a $(LDLIBS)

$(O)/sgxemu-test: tests/sgxemu-test.c tests/testmem.h $(O)/libsgxemu.a
	$(CC) $(CFLAGS) -o $@ $< $(O)/libsgxemu.a $(LDLIBS)

$(O)/sgxemu-edm: tests/sgxemu-edm.c tests/testmem.h $(O)/libsgxemu.a
	$(CC) $(CFLAGS) -o $@ $< $(O)/libsgxemu.a $(LDLIBS)

$(O)/sgxemu-float-test: tests/usse2-float-test.c $(O)/libsgxemu.a
	$(CC) $(CFLAGS) -o $@ $< $(O)/libsgxemu.a $(LDLIBS)

$(O)/sgxemu-lowp-test: tests/usse2-lowp-test.c $(O)/libsgxemu.a
	$(CC) $(CFLAGS) -o $@ $< $(O)/libsgxemu.a $(LDLIBS)

$(O)/sgxemu-jit-test: tests/usse2-jit-test.c tests/testmem.h $(O)/libsgxemu.a
	$(CC) $(CFLAGS) -o $@ $< $(O)/libsgxemu.a $(LDLIBS)

$(O)/sgxemu-usse1-jit-test: tests/usse1-jit-test.c tests/testmem.h $(O)/libsgxemu.a
	$(CC) $(CFLAGS) -o $@ $< $(O)/libsgxemu.a $(LDLIBS)

# libfakegpu-emu.so: tools/usc/fakegpu's drop-in with the model drawing (fakegpu/fakegpu-emu.c).
# It defines libdrm's calls itself, so it takes only libdrm's headers.
DRM_CFLAGS ?= $(shell pkg-config --cflags libdrm 2>/dev/null || echo -I/usr/include/libdrm)
UAPI_DIR   ?= ../../drm/powervr_sgx/include/uapi/drm

fakegpu: $(O)/libfakegpu-emu.so

$(O)/libfakegpu-emu.so: fakegpu/fakegpu-emu.c $(O)/libsgxemu.a
	$(CC) $(CFLAGS) -shared -o $@ $< $(DRM_CFLAGS) -I$(UAPI_DIR) $(O)/libsgxemu.a $(LDLIBS)

float-test: $(O)/sgxemu-float-test
	$(O)/sgxemu-float-test

lowp-test: $(O)/sgxemu-lowp-test
	$(O)/sgxemu-lowp-test

test: $(O)/sgxemu-test $(O)/sgxemu-float-test $(O)/sgxemu-lowp-test $(O)/sgxemu-jit-test \
      $(O)/sgxemu-usse1-test $(O)/sgxemu-usse1-float-test $(O)/sgxemu-sgx545-ta-test \
      $(O)/sgxemu-sgx545-3d-test $(O)/sgxemu-usse1-jit-test $(O)/sgxemu-edm
	$(O)/sgxemu-test
	$(O)/sgxemu-float-test
	$(O)/sgxemu-lowp-test
	$(O)/sgxemu-jit-test
	$(O)/sgxemu-usse1-test
	$(O)/sgxemu-usse1-float-test
	$(O)/sgxemu-sgx545-ta-test
	$(O)/sgxemu-sgx545-3d-test
	$(O)/sgxemu-usse1-jit-test
	$(O)/sgxemu-edm tests/edm-round4.lines | diff -u tests/edm-round4.expect - && \
		echo "edm-round4: as expected"
	$(O)/sgxemu-edm tests/edm-round5.lines | diff -u tests/edm-round5.expect - && \
		echo "edm-round5: as expected"

# The decoder against sgx2-disasm's text of the same program.
check-dis: $(O)/sgxemu-dis
	@test -n "$(UK_RAW)" -a -n "$(UK_DIS)" || { echo "set UK_RAW and UK_DIS"; exit 2; }
	$(O)/sgxemu-dis $(UK_RAW) > $(O)/uk.ours.dis
	diff -u $(UK_DIS) $(O)/uk.ours.dis && echo "check-dis: identical"

# The USSE1 decoder against sgx-disasm's text of the same words (DIS1_HEX: "lo hi" lines;
# DIS1_FC: the format control both start with, sgx-disasm -F's).
check-dis1: $(O)/sgxemu-dis1
	@test -n "$(SGX_DISASM)" -a -n "$(DIS1_HEX)" || { echo "set SGX_DISASM and DIS1_HEX"; exit 2; }
	$(SGX_DISASM) -x $(DIS1_HEX) > $(O)/dis1.theirs
	$(O)/sgxemu-dis1 -x $(DIS1_HEX) > $(O)/dis1.ours
	diff -u $(O)/dis1.theirs $(O)/dis1.ours && echo "check-dis1: identical"

clean:
	rm -rf $(O)

.PHONY: all fakegpu test float-test lowp-test check-dis check-dis1 clean
