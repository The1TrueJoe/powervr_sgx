################################################################################
#
# Linux extension: the powervr_sgx DRM driver
#
################################################################################

# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak

LINUX_EXTENSIONS += powervr-sgx

# Copied (the command checker's sources are symlinks into docs/uapi, so
# dereferenced), registered, then adapted to an older kernel by compat.sh.
define POWERVR_SGX_PREPARE_KERNEL
	mkdir -p $(LINUX_DIR)/drivers/gpu/drm/powervr_sgx
	cp -RLf $(POWERVR_SGX_DIR)/drm/powervr_sgx/. $(LINUX_DIR)/drivers/gpu/drm/powervr_sgx/
	grep -q 'powervr_sgx/Kconfig' $(LINUX_DIR)/drivers/gpu/drm/Kconfig || \
		printf '\nsource "drivers/gpu/drm/powervr_sgx/Kconfig"\n' \
			>> $(LINUX_DIR)/drivers/gpu/drm/Kconfig
	grep -q 'powervr_sgx/' $(LINUX_DIR)/drivers/gpu/drm/Makefile || \
		printf '\nobj-$$(CONFIG_DRM_POWERVR_SGX) += powervr_sgx/\n' \
			>> $(LINUX_DIR)/drivers/gpu/drm/Makefile
	sh $(POWERVR_SGX_DIR)/drm/ci/compat.sh $(LINUX_DIR) \
		$(LINUX_DIR)/drivers/gpu/drm/powervr_sgx
endef
