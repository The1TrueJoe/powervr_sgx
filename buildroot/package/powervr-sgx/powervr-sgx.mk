################################################################################
#
# powervr-sgx
#
################################################################################

# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak

POWERVR_SGX_TOP = $(realpath $(BR2_EXTERNAL_POWERVR_SGX_PATH)/..)

ifeq ($(BR2_PACKAGE_POWERVR_SGX_SOURCE_RELEASE),y)
POWERVR_SGX_VERSION = $(call qstrip,$(BR2_PACKAGE_POWERVR_SGX_VERSION))
POWERVR_SGX_SITE = $(call github,The1TrueJoe,powervr_sgx,$(POWERVR_SGX_VERSION))
# The hash comes from the image's BR2_GLOBAL_PATCH_DIR, as for any custom version.
ifeq ($(BR2_PACKAGE_POWERVR_SGX_VERSION_DEV),y)
BR_NO_CHECK_HASH_FOR += $(POWERVR_SGX_SOURCE)
endif
else
# The checkout's commit names the build directory, so a new commit builds afresh.
POWERVR_SGX_VERSION = $(or $(shell git -C $(POWERVR_SGX_TOP) rev-parse --short=12 HEAD 2>/dev/null),tree)
POWERVR_SGX_SITE = $(POWERVR_SGX_TOP)
POWERVR_SGX_SITE_METHOD = local
# only what the image is built from
POWERVR_SGX_OVERRIDE_SRCDIR_RSYNC_EXCLUSIONS = \
	--include=/LICENSE --include=/LICENSES/*** --include=/drm/*** \
	--include=/docs/ --include=/docs/uapi/*** --include=/ukernel/*** \
	--include=/tools/ --include=/tools/usse/*** --include=/mesa/*** \
	--exclude=*
endif

POWERVR_SGX_LICENSE = GPL-2.0-only (kernel driver), MIT (microkernel, Mesa driver)
POWERVR_SGX_LICENSE_FILES = LICENSE LICENSES/GPL-2.0 LICENSES/MIT

# The cores, by the names the firmware, Mesa and the kernel options use.
POWERVR_SGX_CORES = \
	$(if $(BR2_PACKAGE_POWERVR_SGX_SGX545),sgx545) \
	$(if $(BR2_PACKAGE_POWERVR_SGX_SGX535),sgx535) \
	$(if $(BR2_PACKAGE_POWERVR_SGX_SGX530),sgx530) \
	$(if $(BR2_PACKAGE_POWERVR_SGX_SGX544),sgx544)
POWERVR_SGX_CORES := $(strip $(POWERVR_SGX_CORES))
# Mesa's core table (-Dsgx-cores) has no SGX535.
POWERVR_SGX_MESA_CORES = $(filter-out sgx535,$(POWERVR_SGX_CORES))

ifeq ($(BR2_PACKAGE_POWERVR_SGX),y)
ifeq ($(POWERVR_SGX_CORES),)
$(error powervr_sgx: choose at least one SGX core)
endif
ifeq ($(BR2_PACKAGE_POWERVR_SGX_SOURCE_RELEASE),y)
ifeq ($(POWERVR_SGX_VERSION),)
$(error powervr_sgx: set BR2_PACKAGE_POWERVR_SGX_VERSION to a release tag or commit)
endif
endif
ifeq ($(BR2_PACKAGE_MESA3D_GALLIUM_DRIVER_SGX),y)
ifeq ($(POWERVR_SGX_MESA_CORES),)
$(error powervr_sgx: Mesa's sgx driver needs a core it supports: SGX545, SGX530 or SGX544)
endif
endif
endif

# mesa3d's release must be in mesa/VERSION's series (26.2.x): the patches are
# made on it, and the firmware's assembler is generated from its isaspec.
define POWERVR_SGX_CHECK_MESA_SERIES
	series=$$(sed -n 's/^MESA_VERSION=\([0-9]*\.[0-9]*\)\..*/\1/p' $(POWERVR_SGX_DIR)/mesa/VERSION); \
	case "$(MESA3D_VERSION)" in \
	"$$series".*) ;; \
	*) echo "powervr_sgx: mesa3d $(MESA3D_VERSION) is not Mesa $$series.x (mesa/VERSION)" >&2; exit 1 ;; \
	esac
endef

################################################################################
# Firmware: the open microkernel, one image per core (none for the SGX535 yet)

POWERVR_SGX_FW_CORES = $(filter-out sgx535,$(POWERVR_SGX_CORES))
POWERVR_SGX_FW = $(@D)/fw-build

ifeq ($(BR2_PACKAGE_POWERVR_SGX_FIRMWARE),y)
POWERVR_SGX_DEPENDENCIES += host-python3 host-python-mako

# sgx-asm and sgx2-asm from mesa/src/sgx/isa, against mesa3d's release archive
# (downloaded and checked by mesa3d-source), then each core's image. A .usse
# file is what the driver loads.
define POWERVR_SGX_BUILD_CMDS
	$(POWERVR_SGX_CHECK_MESA_SERIES)
	rm -rf $(POWERVR_SGX_FW)
	mkdir -p $(POWERVR_SGX_FW)
	$(call suitable-extractor,$(MESA3D_SOURCE)) $(MESA3D_DL_DIR)/$(MESA3D_SOURCE) | \
		$(TAR) -C $(POWERVR_SGX_FW) $(TAR_OPTIONS) -
	CC="$(HOSTCC)" PYTHON=$(HOST_DIR)/bin/python3 \
		bash $(@D)/mesa/tests/isa-standalone/standalone.sh \
		$(POWERVR_SGX_FW)/mesa-$(MESA3D_VERSION) $(POWERVR_SGX_FW)/isa
	for c in $(POWERVR_SGX_FW_CORES); do \
		SGX_ASM=$(POWERVR_SGX_FW)/isa/sgx-asm SGX2_ASM=$(POWERVR_SGX_FW)/isa/sgx2-asm \
		UK_BUILD_ID=ukernel-$(POWERVR_SGX_VERSION) \
			$(HOST_DIR)/bin/python3 $(@D)/ukernel/build.py $$c \
			$(POWERVR_SGX_FW)/$$c.img $(POWERVR_SGX_FW)/$$c.json || exit 1; \
	done
endef

# The SGX544's bring-up image keeps its old name, as the driver asks for it.
define POWERVR_SGX_INSTALL_TARGET_CMDS
	for c in $(POWERVR_SGX_FW_CORES); do \
		n=$$c.usse; [ $$c = sgx544 ] && n=sgx544_ukernel.bin; \
		$(INSTALL) -D -m 0644 $(POWERVR_SGX_FW)/$$c.usse \
			$(TARGET_DIR)/lib/firmware/powervr_sgx/$$n || exit 1; \
	done
endef
endif

################################################################################
# Kernel: BR2_LINUX_KERNEL_EXT_POWERVR_SGX (linux/linux-ext-powervr-sgx.mk)
# copies the driver in. These set its options in the kernel's .config.

ifeq ($(BR2_LINUX_KERNEL_EXT_POWERVR_SGX),y)
POWERVR_SGX_KCONFIG_OF = $(filter sgx530 sgx544,$(POWERVR_SGX_CORES))

# The driver as a module unless the config already chose; built in without modules.
define POWERVR_SGX_LINUX_CONFIG_FIXUPS
	$(Q)v=m; grep -q '^CONFIG_MODULES=y' $(LINUX_DIR)/.config || v=y; \
	for o in CONFIG_DRM CONFIG_DRM_POWERVR_SGX; do \
		grep -q "^$$o=[my]" $(LINUX_DIR)/.config && continue; \
		$(SED) "/^\(# \)\?$$o[= ]/d" $(LINUX_DIR)/.config; \
		echo "$$o=$$v" >> $(LINUX_DIR)/.config; \
	done
	$(if $(POWERVR_SGX_KCONFIG_OF),
		$(call KCONFIG_ENABLE_OPT,CONFIG_DRM_POWERVR_SGX_OF))
endef
endif

################################################################################
# Mesa: the sgx Gallium driver on Buildroot's mesa3d. mesa/build.sh's steps:
# the patch series, the source overlay, the uAPI header.

ifeq ($(BR2_PACKAGE_MESA3D_GALLIUM_DRIVER_SGX),y)
MESA3D_GALLIUM_DRIVERS-y += sgx

define MESA3D_POWERVR_SGX_OVERLAY
	$(POWERVR_SGX_CHECK_MESA_SERIES)
	for p in $(POWERVR_SGX_DIR)/mesa/patches/*.patch $(POWERVR_SGX_DIR)/mesa/patches/local/*.patch; do \
		echo "powervr_sgx: mesa3d: $${p##*/mesa/}"; \
		patch -d $(@D) -p1 --batch --forward < $$p || exit 1; \
	done
	cp -R $(POWERVR_SGX_DIR)/mesa/src/. $(@D)/src/
	cp $(POWERVR_SGX_DIR)/drm/powervr_sgx/include/uapi/drm/powervr_sgx_drm.h \
		$(@D)/include/drm-uapi/
endef
MESA3D_POST_PATCH_HOOKS += MESA3D_POWERVR_SGX_OVERLAY

# Per-core builds: only the chosen cores' code, where the Mesa sources have
# the option (read when configure runs, after the overlay).
MESA3D_CONF_OPTS += $(shell grep -qs "'sgx-cores'" $(MESA3D_DIR)/meson.options && \
	echo -Dsgx-cores=$(subst $(space),$(comma),$(POWERVR_SGX_MESA_CORES)))
endif

$(eval $(generic-package))

ifeq ($(BR2_PACKAGE_POWERVR_SGX_FIRMWARE),y)
$(POWERVR_SGX_TARGET_BUILD): | mesa3d-source
endif

# mesa3d's overlay reads this package's sources. mesa3d.mk is evaluated before
# external trees, so MESA3D_PATCH_DEPENDENCIES would come too late: order its
# patch step directly.
ifeq ($(BR2_PACKAGE_MESA3D_GALLIUM_DRIVER_SGX),y)
$(MESA3D_TARGET_PATCH): | powervr-sgx-patch
endif
