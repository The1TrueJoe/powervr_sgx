# Copyright © 2026 Joseph Telaak
# SPDX-License-Identifier: MIT

files_sgx = files(
  'driinfo_sgx.h',
  'sgx_context.c',
  'sgx_context.h',
  'sgx_damage.h',
  'sgx_disk_cache.c',
  'sgx_disk_cache.h',
  'sgx_draw.c',
  'sgx_draw530.c',
  'sgx_draw544.c',
  'sgx_prim.c',
  'sgx_prim.h',
  'sgx_program.c',
  'sgx_program.h',
  'sgx_program_usse2.c',
  'sgx_program_usse2.h',
  'sgx_public.h',
  'sgx_resource.c',
  'sgx_resource.h',
  'sgx_scanout.h',
  'sgx_screen.c',
  'sgx_screen.h',
  'sgx_spec_patch.c',
  'sgx_spec_patch.h',
  'sgx_umem.c',
  'sgx_umem.h',
  'sgx_vary_mem544.c',
  'sgx_vary_mem544.h',
  'sgx_state.c',
  'sgx_tex544.c',
  'sgx_tex544.h',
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
                  idep_sgx_compiler, idep_sgx_core, idep_sgx2_isa, dep_libdrm,
                  # gallivm's headers for the draw module's JIT (sgx_draw530.c)
                  dep_llvm.partial_dependency(compile_args : true, includes : true)],
)

driver_sgx = declare_dependency(
  compile_args : '-DGALLIUM_SGX',
  link_with : [libsgx, libsgxwinsys, libsgx_compiler, libsgx_core],
  dependencies : idep_nir,
)

# A triangle strip's or fan's draw as a triangle list's indices, on the CPU
# alone (sgx_prim_test.c)
if with_tests
  test(
    'sgx_prim',
    executable(
      'sgx_prim_test',
      files('sgx_prim_test.c', 'sgx_prim.c'),
      include_directories : [inc_src, inc_include, inc_gallium, inc_gallium_aux],
      dependencies : [idep_mesautil],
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

# the SGX544's texture layout and texture words (sgx_tex544.h), on the CPU alone
if with_tests
  test(
    'sgx_tex544',
    executable(
      'sgx_tex544_test',
      files('sgx_tex544_test.c', 'sgx_tex544.c'),
      include_directories : [inc_src, inc_include, inc_gallium, inc_gallium_aux],
      dependencies : [idep_mesautil, idep_sgx2_isa],
    ),
    suite : ['sgx'],
  )
endif

# EGL_KHR_partial_update's damage as render tiles (sgx_damage.h), on the CPU alone
if with_tests
  test(
    'sgx_damage',
    executable(
      'sgx_damage_test',
      files('sgx_damage_test.c'),
      include_directories : [inc_src, inc_include, inc_gallium, inc_gallium_aux],
      dependencies : [idep_mesautil, idep_sgx_ws],
    ),
    suite : ['sgx'],
  )
endif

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

if with_tests
  test(
    'sgx_native_loops',
    executable(
      'sgx_native_loops',
      files('tests/sgx_native_loops.c'),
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

# the program cache's key and a cache on disk (tests/sgx_disk_cache_test.c), on the CPU alone
if with_tests
  test(
    'sgx_disk_cache',
    executable(
      'sgx_disk_cache_test',
      files('tests/sgx_disk_cache_test.c'),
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

# The CPU a draw costs, over a fake SGX544 device: the real screen and context,
# glmark2's CPU-bound draw shapes (tests/sgx_drawbench.c).  The test runs a
# few frames of each and checks every draw was recorded; run it by hand for
# the timings, or under callgrind for where they go.
if with_tests
  sgx_drawbench = executable(
    'sgx_drawbench',
    files('tests/sgx_drawbench.c',
          '../../winsys/sgx/drm/sgx_frame.c', '../../winsys/sgx/drm/sgx_frame530.c',
          '../../winsys/sgx/drm/sgx_frame544.c', '../../winsys/sgx/drm/sgx_frame544_rec.c',
          '../../winsys/sgx/drm/sgx_fprint.c', '../../winsys/sgx/drm/sgx_tskip.c'),
    include_directories : [
      inc_src, inc_include, inc_gallium, inc_gallium_aux, inc_gallium_drivers,
      include_directories('../../winsys/sgx/drm', '../../../sgx/pds',
                          '../../../sgx', '../../../sgx/common',
                          '../../../sgx/compiler', '../../../sgx/csbgen'),
    ],
    dependencies : [idep_nir, idep_mesautil, dep_libdrm, dep_m, idep_sgx_pds, idep_sgx_csb,
                    idep_sgx_core, idep_sgx_compiler, idep_sgx_isa, idep_sgx2_isa],
    link_with : [libsgx, libsgx_compiler, libsgx_core, libgallium],
    # PIE: the position-dependent armhf (zig cc, musl) build put getopt's
    # optarg, optind, opterr and optopt at one address with one copy
    # relocation, so -s read the program's name; a PIE reaches them through
    # the GOT (and musl's loader can start it directly)
    pie : true,
  )
  test('sgx_drawbench', sgx_drawbench, args : ['-q'], suite : ['sgx'])
endif
