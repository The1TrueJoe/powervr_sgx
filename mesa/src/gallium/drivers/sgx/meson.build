# Copyright © 2026 Joseph Telaak
# SPDX-License-Identifier: MIT

files_sgx = files(
  'driinfo_sgx.h',
  'sgx_context.c',
  'sgx_context.h',
  'sgx_draw.c',
  'sgx_draw530.c',
  'sgx_program.c',
  'sgx_program.h',
  'sgx_public.h',
  'sgx_resource.c',
  'sgx_resource.h',
  'sgx_scanout.h',
  'sgx_screen.c',
  'sgx_screen.h',
  'sgx_state.c',
  'sgx_texture.c',
  'sgx_texture.h',
)

libsgx = static_library(
  'sgx',
  files_sgx,
  include_directories : [
    inc_src, inc_include, inc_gallium, inc_gallium_aux, inc_gallium_drivers,
  ],
  c_args : [sgx_frame_args],
  dependencies : [idep_nir, idep_mesautil, idep_xmlconfig, idep_sgx_ws,
                  idep_sgx_compiler, idep_sgx_core,
                  # gallivm's headers for the draw module's JIT (sgx_draw530.c)
                  dep_llvm.partial_dependency(compile_args : true, includes : true)],
)

driver_sgx = declare_dependency(
  compile_args : '-DGALLIUM_SGX',
  link_with : [libsgx, libsgxwinsys, libsgx_compiler, libsgx_core],
  dependencies : idep_nir,
)

if with_tests
  test(
    'sgx_cube_atlas',
    executable(
      'sgx_cube_atlas',
      files('tests/sgx_cube_atlas.c'),
      include_directories : [
        inc_src, inc_include, inc_gallium, inc_gallium_aux, inc_gallium_drivers,
        include_directories('../../winsys/sgx/drm', '../../../sgx/pds',
                            '../../../sgx', '../../../sgx/common',
                            '../../../sgx/compiler', '../../../sgx/csbgen'),
      ],
      dependencies : [driver_sgx, idep_mesautil, idep_sgx_core,
                      idep_sgx_compiler, idep_sgx_isa],
      link_with : [libgallium],
    ),
    suite : ['sgx'],
  )
  test(
    'sgx_tex_encode',
    executable(
      'sgx_tex_encode',
      files('tests/sgx_tex_encode.c'),
      include_directories : [
        inc_src, inc_include, inc_gallium, inc_gallium_aux, inc_gallium_drivers,
        include_directories('../../winsys/sgx/drm', '../../../sgx/pds',
                            '../../../sgx', '../../../sgx/common',
                            '../../../sgx/compiler', '../../../sgx/csbgen'),
      ],
      dependencies : [driver_sgx, idep_mesautil, idep_sgx_core,
                      idep_sgx_compiler, idep_sgx_isa],
      link_with : [libgallium],
    ),
    suite : ['sgx'],
  )
endif

# the rows of a scanout buffer (sgx_scanout.h)
if with_tests
  test(
    'sgx_scanout',
    executable('sgx_scanout_test', files('sgx_scanout_test.c')),
    suite : ['sgx'],
  )
endif
