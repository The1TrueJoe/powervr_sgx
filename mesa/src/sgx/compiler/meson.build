# Copyright © 2026 Joseph Telaak
# SPDX-License-Identifier: MIT

# The shader compiler: NIR -> USSE. The front end and the API here, a
# backend per instruction set below (docs/MESA-LAYOUT.md), each encoding
# through its isaspec encoder in ../isa.

inc_sgx_compiler = include_directories('.', 'usse1', 'usse2')

# (apps compile on threads with small stacks, and a frame past the guard page writes into whatever
# is mapped below it: a program copy by value is 56 KB)
sgx_frame_args = cc.get_supported_arguments('-Wframe-larger-than=65536')

subdir('usse1')
subdir('usse2')

libsgx_compiler = static_library(
  'sgx_compiler',
  [files('sgx_backend.h', 'sgx_compiler.c', 'sgx_compiler.h', 'sgx_nir.c',
         'sgx_nir_gs.c', 'sgx_priv.h', 'sgx_vary_sum.c'),
   files_sgx_usse1, files_sgx_usse2],
  include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux,
                         inc_sgx_compiler],
  c_args : [no_override_init_args, sgx_frame_args],
  dependencies : [idep_nir, idep_mesautil, idep_sgx_isa, idep_sgx2_isa, idep_sgx_core],
  gnu_symbol_visibility : 'hidden',
  build_by_default : false,
)

idep_sgx_compiler = declare_dependency(
  link_with : [libsgx_compiler, libsgx_isa, libsgx2_isa],
  dependencies : [idep_sgx_core],
  include_directories : inc_sgx_compiler,
)

if with_tests
  test(
    'sgx_compiler',
    executable(
      'sgx_compiler_test',
      files('usse1/tests/sgx_compile_test.cpp'),
      cpp_args : [cpp_msvc_compat_args],
      include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux],
      dependencies : [idep_gtest, idep_nir, idep_mesautil, idep_sgx_isa, idep_sgx_compiler],
    ),
    suite : ['sgx'],
    protocol : 'gtest',
  )
  test(
    'sgx2_compiler',
    executable(
      'sgx2_compiler_test',
      files('usse2/tests/sgx2_compile_test.cpp'),
      cpp_args : [cpp_msvc_compat_args],
      include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux],
      dependencies : [idep_gtest, idep_nir, idep_mesautil, idep_sgx2_isa, idep_sgx_compiler],
    ),
    suite : ['sgx'],
    protocol : 'gtest',
    # (the NPOT wrap's band folds many 2 x 2s through the model sampler: about 30 s in a debug build)
    timeout : 120,
  )
  test(
    'sgx2_operator',
    executable(
      'sgx2_operator_test',
      files('usse2/tests/sgx2_operator_test.cpp'),
      cpp_args : [cpp_msvc_compat_args],
      include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux],
      dependencies : [idep_gtest, idep_nir, idep_mesautil, idep_sgx2_isa, idep_sgx_compiler],
    ),
    suite : ['sgx'],
    protocol : 'gtest',
  )
endif
