# Copyright © 2026 Joseph Telaak
# SPDX-License-Identifier: MIT

# The driver's view of the winsys: sgxws.h alone.  No services or kernel
# headers on its include path, so nothing from kernel/src can reach the
# gallium driver.
idep_sgx_ws = declare_dependency(
  include_directories : include_directories('.'),
  dependencies : [idep_sgx_pds, idep_sgx_csb, idep_sgx_core],
)

# The powervr_sgx backend: the uAPI header (include/drm-uapi), its command
# structs included.
sgx_ws_files = files('sgx_frame.c', 'sgx_frame530.c', 'sgx_frame544.c', 'sgx_frame544_rec.c',
                     'sgx_fprint.c', 'sgx_powervr_sgx.c', 'sgx_tskip.c')
sgx_ws_args = []
sgx_ws_inc = [include_directories('.')]

libsgxwinsys = static_library(
  'sgxwinsys',
  sgx_ws_files, 'sgx_drm_winsys.c',
  include_directories : [
    sgx_ws_inc, inc_src, inc_include,
    inc_gallium, inc_gallium_aux, inc_gallium_drivers,
  ],
  c_args : sgx_ws_args,
  dependencies : [idep_mesautil, dep_libdrm, idep_sgx_pds, idep_sgx_csb,
                  idep_sgx_core, idep_sgx_compiler, idep_sgx2_isa],
  gnu_symbol_visibility : 'hidden',
)

# The winsys on its own, without the gallium driver: a hardware check of the
# kernel interface, built only when asked for (ninja sgx_frame_test).
sgx_frame_test = executable(
  'sgx_frame_test',
  files('sgx_frame_test.c'), sgx_ws_files,
  include_directories : [sgx_ws_inc, inc_src, inc_include],
  c_args : sgx_ws_args,
  dependencies : [idep_mesautil, dep_libdrm, dep_m, idep_sgx_pds, idep_sgx_csb,
                  idep_sgx_core, idep_sgx_compiler, idep_sgx2_isa],
  build_by_default : false,
  install : false,
)

# Hand-written fragment programs through the winsys, their result read back:
# the hardware checks on the open stack (ninja sgx_hwt; tools/isa/hwt_open.py).
sgx_hwt = executable(
  'sgx_hwt',
  files('sgx_hwt.c'), sgx_ws_files,
  include_directories : [sgx_ws_inc, inc_src, inc_include],
  c_args : sgx_ws_args,
  dependencies : [idep_mesautil, dep_libdrm, dep_m, idep_sgx_pds, idep_sgx_csb,
                  idep_sgx_isa, idep_sgx_core,
                  idep_sgx_compiler, idep_sgx2_isa],
  build_by_default : false,
  install : false,
)

# The SGX544 frame's words against the reference client's, word for word
# (sgx_frame544_test.c: a 64x64 clear).
if with_tests
  test(
    'sgx_frame544',
    executable(
      'sgx_frame544_test',
      files('sgx_frame544_test.c', 'sgx_frame544.c'),
      include_directories : [sgx_ws_inc, inc_src, inc_include],
      dependencies : [idep_mesautil, idep_sgx_core, idep_sgx2_isa],
    ),
    suite : ['sgx'],
  )

  # SGX_DEBUG=fprint and SGX_DEBUG=nosubmit on the SGX544 recorder, through
  # a fake backend with no GPU (sgx_fprint_test.c).
  test(
    'sgx_fprint',
    executable(
      'sgx_fprint_test',
      files('sgx_fprint_test.c', 'sgx_fprint.c', 'sgx_frame.c', 'sgx_frame530.c',
            'sgx_frame544.c', 'sgx_frame544_rec.c', 'sgx_tskip.c',
            '../../../drivers/sgx/sgx_tex544.c'),
      include_directories : [sgx_ws_inc, inc_src, inc_include, inc_gallium,
                             inc_gallium_aux, include_directories('../../../drivers/sgx')],
      dependencies : [idep_mesautil, dep_libdrm, dep_m, idep_sgx_pds, idep_sgx_csb,
                      idep_sgx_core, idep_sgx_compiler, idep_sgx2_isa],
    ),
    suite : ['sgx'],
  )

  # SGX_TSKIP's per-draw change tracking on replayed draw sequences (sgx_tskip_test.c).
  test(
    'sgx_tskip',
    executable(
      'sgx_tskip_test',
      files('sgx_tskip_test.c', 'sgx_tskip.c'),
      include_directories : [sgx_ws_inc],
    ),
    suite : ['sgx'],
  )
endif
