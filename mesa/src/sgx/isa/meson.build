# Copyright © 2026 Joseph Telaak
# SPDX-License-Identifier: MIT

# SGX545 USSE instruction set: sgx.xml through
# isaspec into an encoder, a disassembler and a text assembler.

sgx_isa_depend_files = [files('sgx.xml'), isaspec_py_deps]

sgx_isa_decode = custom_target(
  'sgx-isa',
  input : 'sgx.xml',
  output : ['sgx-isa.c', 'sgx-isa.h'],
  command : [prog_isaspec_decode, '--xml', '@INPUT@',
             '--out-c', '@OUTPUT0@', '--out-h', '@OUTPUT1@'],
  depend_files : sgx_isa_depend_files,
)

sgx_isa_encode_h = custom_target(
  'sgx-isa-encode.h',
  input : 'sgx.xml',
  output : 'sgx-isa-encode.h',
  command : [prog_isaspec_encode, '--xml', '@INPUT@', '--out-h', '@OUTPUT@'],
  depend_files : sgx_isa_depend_files,
)

sgx_isa_enums_h = custom_target(
  'sgx-isa-enums.h',
  input : 'sgx.xml',
  output : 'sgx-isa-enums.h',
  command : [prog_python, files('sgx_isa_enums.py'), '--xml', '@INPUT@',
             '--out-h', '@OUTPUT@'],
  depend_files : [sgx_isa_depend_files, files('sgx_isa_enums.py')],
)

libsgx_isa = static_library(
  'sgx_isa',
  [sgx_isa_decode, sgx_isa_encode_h, sgx_isa_enums_h,
   'sgx_isa_encode.c', 'sgx_isa_disasm.c', 'sgx_isa_asm.c',
   'sgx_isa_asm_int.c', 'sgx_isa_coissue.c'],
  include_directories : [inc_include, inc_src, include_directories('.')],
  dependencies : [idep_mesautil, idep_isaspec_decode],
  link_with : [libisaspec],
  gnu_symbol_visibility : 'hidden',
  build_by_default : false,
)

idep_sgx_isa = declare_dependency(
  include_directories : include_directories('.'),
  link_with : libsgx_isa,
  sources : [sgx_isa_enums_h],
)

sgx_asm = executable(
  'sgx-asm',
  'assembler.c',
  include_directories : [inc_include, inc_src],
  dependencies : [idep_sgx_isa, idep_mesautil],
  build_by_default : with_tools.contains('sgx'),
  install : false,
)

sgx_disasm = executable(
  'sgx-disasm',
  'disasm.c',
  include_directories : [inc_include, inc_src],
  dependencies : [idep_sgx_isa, idep_mesautil],
  build_by_default : with_tools.contains('sgx'),
  install : false,
)

# USSE2 (SGX544): sgx2.xml through the same generators, with its own glue
# and tools. It shares no bitsets with sgx.xml.
sgx2_isa_depend_files = [files('sgx2.xml'), isaspec_py_deps]

sgx2_isa_decode = custom_target(
  'sgx2-isa',
  input : 'sgx2.xml',
  output : ['sgx2-isa.c', 'sgx2-isa.h'],
  command : [prog_isaspec_decode, '--xml', '@INPUT@',
             '--out-c', '@OUTPUT0@', '--out-h', '@OUTPUT1@'],
  depend_files : sgx2_isa_depend_files,
)

sgx2_isa_encode_h = custom_target(
  'sgx2-isa-encode.h',
  input : 'sgx2.xml',
  output : 'sgx2-isa-encode.h',
  command : [prog_isaspec_encode, '--xml', '@INPUT@', '--out-h', '@OUTPUT@'],
  depend_files : sgx2_isa_depend_files,
)

sgx2_isa_enums_h = custom_target(
  'sgx2-isa-enums.h',
  input : 'sgx2.xml',
  output : 'sgx2-isa-enums.h',
  command : [prog_python, files('sgx_isa_enums.py'), '--xml', '@INPUT@',
             '--out-h', '@OUTPUT@', '--prefix', 'sgx2_isa', '--values',
             '#pred3,#pred2,#test-alu,#test-cond,#testmask-type,#ld-am,#ld-size'],
  depend_files : [sgx2_isa_depend_files, files('sgx_isa_enums.py')],
)

libsgx2_isa = static_library(
  'sgx2_isa',
  [sgx2_isa_decode, sgx2_isa_encode_h, sgx2_isa_enums_h,
   'sgx2_isa_encode.c', 'sgx2_isa_disasm.c', 'sgx2_isa_asm.c'],
  include_directories : [inc_include, inc_src, include_directories('.')],
  dependencies : [idep_mesautil, idep_isaspec_decode],
  link_with : [libisaspec],
  gnu_symbol_visibility : 'hidden',
  build_by_default : false,
)

idep_sgx2_isa = declare_dependency(
  include_directories : include_directories('.'),
  link_with : libsgx2_isa,
  sources : [sgx2_isa_enums_h],
)

sgx2_asm = executable(
  'sgx2-asm',
  'sgx2_assembler.c',
  include_directories : [inc_include, inc_src],
  dependencies : [idep_sgx2_isa, idep_mesautil],
  build_by_default : with_tools.contains('sgx'),
  install : false,
)

sgx2_disasm = executable(
  'sgx2-disasm',
  'sgx2_disassembler.c',
  include_directories : [inc_include, inc_src],
  dependencies : [idep_sgx2_isa, idep_mesautil],
  build_by_default : with_tools.contains('sgx'),
  install : false,
)

if with_tests
  subdir('tests')
endif
