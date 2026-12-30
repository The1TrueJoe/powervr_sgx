# Copyright © 2026 Andrew Haines
# SPDX-License-Identifier: MIT

# sgxv, the Vulkan driver for the SGX cores (-Dvulkan-drivers=sgx). It records
# through the gallium sgx driver's winsys and compiles with the sgx compiler,
# so it needs -Dgallium-drivers=sgx too.
if not with_gallium_sgx
  error('-Dvulkan-drivers=sgx needs -Dgallium-drivers=sgx (its winsys and compiler)')
endif

sgxv_entrypoints = custom_target(
  'sgxv_entrypoints',
  input : [vk_entrypoints_gen, vk_api_xml],
  output : ['sgxv_entrypoints.h', 'sgxv_entrypoints.c'],
  command : [
    prog_python, '@INPUT0@', '--xml', '@INPUT1@', '--proto', '--weak',
    '--out-h', '@OUTPUT0@', '--out-c', '@OUTPUT1@', '--prefix', 'sgxv',
    '--beta', with_vulkan_beta.to_string(),
  ],
  depend_files : vk_entrypoints_gen_depend_files,
)

libsgxv_files = files(
  'sgxv_cmd.c',
  'sgxv_compute.c',
  'sgxv_descriptor.c',
  'sgxv_device.c',
  'sgxv_draw.c',
  'sgxv_flow.c',
  'sgxv_formats.c',
  'sgxv_image.c',
  'sgxv_meta.c',
  'sgxv_narrow.c',
  'sgxv_nir.c',
  'sgxv_path.c',
  'sgxv_pipeline.c',
  'sgxv_private.h',
  'sgxv_props.c',
  'sgxv_query.c',
  'sgxv_tex.c',
  'sgxv_transfer.c',
  'sgxv_wsi.c',
  # the SGX544's texture words (a render's background load), the gallium driver's
  '../../gallium/drivers/sgx/sgx_tex544.c',
)

sgxv_inc = [
  inc_include, inc_src, inc_gallium, inc_gallium_aux,
  include_directories('../../gallium/winsys/sgx/drm', '../../gallium/drivers/sgx', '..'),
]

sgxv_deps = [
  dep_dl,
  dep_libdrm,
  idep_nir,
  idep_vulkan_util,
  idep_vulkan_runtime,
  idep_vulkan_wsi,
  idep_mesautil,
  idep_sgx_core,
  idep_sgx_compiler,
  idep_sgx2_isa,
  idep_sgx_pds,
  idep_sgx_csb,
]

libvulkan_sgx = shared_library(
  'vulkan_sgx',
  [libsgxv_files, sgxv_entrypoints],
  include_directories : sgxv_inc,
  link_with : [libsgxwinsys],
  dependencies : sgxv_deps,
  link_args : [vulkan_icd_link_args, ld_args_build_id, ld_args_bsymbolic, ld_args_gc_sections],
  link_depends : vulkan_icd_link_depends,
  gnu_symbol_visibility : 'hidden',
  install : true,
)

icd_file_name = libname_prefix + 'vulkan_sgx.' + libname_suffix

sgx_icd = custom_target(
  'sgx_icd',
  input : [vk_icd_gen, vk_api_xml],
  output : 'sgx_icd.' + vulkan_manifest_suffix,
  command : [
    prog_python, '@INPUT0@',
    '--api-version', '1.0', '--xml', '@INPUT1@',
    '--sizeof-pointer', sizeof_pointer,
    '--icd-lib-path', vulkan_icd_lib_path,
    '--icd-filename', icd_file_name,
    '--out', '@OUTPUT@',
  ],
  build_by_default : true,
  install_dir : with_vulkan_icd_dir,
  install_tag : 'runtime',
  install : true,
)

_dev_icd = custom_target(
  'sgx_devenv_icd',
  input : [vk_icd_gen, vk_api_xml],
  output : 'sgx_devenv_icd.@0@.json'.format(host_machine.cpu()),
  command : [
    prog_python, '@INPUT0@',
    '--api-version', '1.0', '--xml', '@INPUT1@',
    '--sizeof-pointer', sizeof_pointer,
    '--icd-lib-path', meson.current_build_dir(),
    '--icd-filename', icd_file_name,
    '--out', '@OUTPUT@',
  ],
  build_by_default : true,
)

devenv.append('VK_DRIVER_FILES', _dev_icd.full_path())

# the physical device's properties from each core's description, on the CPU alone
if with_tests
  test(
    'sgxv_props',
    executable(
      'sgxv_props_test',
      files('tests/sgxv_props_test.c', 'sgxv_props.c', 'sgxv_path.c',
            '../../gallium/drivers/sgx/sgx_tex544.c'),
      include_directories : [sgxv_inc, include_directories('.')],
      dependencies : sgxv_deps,
      link_with : [libsgxwinsys],
      sources : [sgxv_entrypoints[0]],
    ),
    suite : ['sgx'],
  )
endif
