# Copyright © 2026 Joseph Telaak
# SPDX-License-Identifier: MIT

# The cores this build drives (-Dsgx-cores): SGX_WITH_<CORE> 0 or 1 for
# everything that includes sgx_core.h.  One core builds the others' paths out.
sgx_cores_built = get_option('sgx-cores')
if sgx_cores_built.length() == 0
  error('-Dsgx-cores: name at least one core')
endif
sgx_core_args = []
foreach c : ['sgx530', 'sgx544', 'sgx545']
  sgx_core_args += '-DSGX_WITH_@0@=@1@'.format(c.to_upper(), sgx_cores_built.contains(c) ? 1 : 0)
endforeach

# The per-core descriptions (sgx_core.h): one entry per SGX core.
libsgx_core = static_library(
  'sgx_core',
  files('sgx_core.c', 'cores/sgx530.h', 'cores/sgx544.h', 'cores/sgx545.h'),
  c_args : sgx_core_args,
  gnu_symbol_visibility : 'hidden',
  build_by_default : false,
)

idep_sgx_core = declare_dependency(
  include_directories : include_directories('.'),
  compile_args : sgx_core_args,
  link_with : libsgx_core,
)
