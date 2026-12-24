# Copyright © 2026 Joseph Telaak
# SPDX-License-Identifier: MIT

# Text -> instruction -> words -> text over each list; a line that gives
# words must encode to them.
test(
  'sgx_isa',
  executable(
    'sgx_isa_test',
    'sgx_isa_test.c',
    include_directories : [inc_include, inc_src],
    dependencies : [idep_sgx_isa, idep_mesautil, dep_thread],
  ),
  args : files('gles2.txt', 'int.txt', 'coissue.txt'),
  suite : ['sgx'],
)

# sgx-asm and sgx-disasm over the same lists, in batch, hex and binary.
test(
  'sgx_isa_tools',
  prog_python,
  args : [files('tools_test.py'), sgx_asm, sgx_disasm,
          files('gles2.txt', 'int.txt', 'coissue.txt')],
  suite : ['sgx'],
)

# USSE2 (sgx2.xml): the same round trip, and sgx2-asm / sgx2-disasm, over
# the USSE2 list (with the words usse2-isa.md quotes).
test(
  'sgx2_isa',
  executable(
    'sgx2_isa_test',
    'sgx2_isa_test.c',
    include_directories : [inc_include, inc_src],
    dependencies : [idep_sgx2_isa, idep_mesautil],
  ),
  args : [files('sgx2/usse2.txt'), '-f', '100000'],
  suite : ['sgx'],
)

test(
  'sgx2_isa_tools',
  prog_python,
  args : [files('sgx2_tools_test.py'), sgx2_asm, sgx2_disasm,
          files('sgx2/usse2.txt')],
  suite : ['sgx'],
)
