# Copyright © 2026 Joseph Telaak
# SPDX-License-Identifier: MIT

# SGX shader compiler: NIR -> USSE (SGX530/545) or USSE2 (SGX544,
# sgx2_compile.c), encoded through the isaspec encoders in ../isa.

libsgx_compiler = static_library(
  'sgx_compiler',
  files('sgx_forms.c', 'sgx_nir.c', 'sgx_compile.c', 'sgx_program.c',
        'sgx_fixed.c', 'sgx2_compile.c', 'sgx2_hoist.c', 'sgx_vary_sum.c',
        'sgx_nir_gs.c'),
  include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux],
  c_args : [no_override_init_args],
  dependencies : [idep_nir, idep_mesautil, idep_sgx_isa, idep_sgx2_isa, idep_sgx_core],
  gnu_symbol_visibility : 'hidden',
  build_by_default : false,
)

idep_sgx_compiler = declare_dependency(
  link_with : [libsgx_compiler, libsgx_isa, libsgx2_isa],
  dependencies : [idep_sgx_core],
  include_directories : include_directories('.'),
)

if with_tests
  test(
    'sgx_compiler',
    executable(
      'sgx_compiler_test',
      files('tests/sgx_compile_test.cpp'),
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
      files('tests/sgx2_compile_test.cpp'),
      cpp_args : [cpp_msvc_compat_args],
      include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux],
      dependencies : [idep_gtest, idep_nir, idep_mesautil, idep_sgx2_isa, idep_sgx_compiler],
    ),
    suite : ['sgx'],
    protocol : 'gtest',
  )
  test(
    'sgx2_operator',
    executable(
      'sgx2_operator_test',
      files('tests/sgx2_operator_test.cpp'),
      cpp_args : [cpp_msvc_compat_args],
      include_directories : [inc_include, inc_src, inc_mesa, inc_gallium, inc_gallium_aux],
      dependencies : [idep_gtest, idep_nir, idep_mesautil, idep_sgx2_isa, idep_sgx_compiler],
    ),
    suite : ['sgx'],
    protocol : 'gtest',
  )
endif
