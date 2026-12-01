# SPDX-License-Identifier: GPL-2.0-only
#
# Out-of-tree build of msvdx.ko. KDIR points at a configured kernel tree or at
# the installed headers:
#
#   make                      against the running kernel's headers
#   make KDIR=/path/to/linux  against a specific tree
#   make clean

KDIR ?= /lib/modules/$(shell uname -r)/build

obj-m := msvdx.o
msvdx-y := msvdx_drv.o
ccflags-y := -I$(srctree)/include/uapi/drm

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

.PHONY: all clean
