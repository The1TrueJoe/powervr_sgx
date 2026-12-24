# Copyright © 2026 Joseph Telaak
# SPDX-License-Identifier: MIT

# powervr_sgx from plain memory, for CI (-Dtools=drm-shim): LD_PRELOAD it
# and the gallium driver runs with no GPU. README.md says how.
libpowervr_sgx_noop_drm_shim = shared_library(
  'powervr_sgx_noop_drm_shim',
  files('sgx_noop.c'),
  include_directories : [inc_include, inc_src],
  dependencies : [dep_drm_shim, idep_mesautil],
  gnu_symbol_visibility : 'hidden',
  install : true,
)
