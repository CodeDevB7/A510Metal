# SPDX-License-Identifier: MIT

a510_entrypoints = custom_target(
  'a510_entrypoints',
  input : [vk_entrypoints_gen, vk_api_xml],
  output : ['a510_entrypoints.h', 'a510_entrypoints.c'],
  command : [
    prog_python, '@INPUT0@', '--xml', '@INPUT1@', '--proto', '--weak',
    '--out-h', '@OUTPUT0@', '--out-c', '@OUTPUT1@', '--prefix', 'a510',
    '--beta', with_vulkan_beta.to_string(),
  ],
  depend_files : vk_entrypoints_gen_depend_files,
)

liba510_files = files(
  'a510_device.c',
  'a510_descriptor.c',
  'a510_image.c',
  'a510_graphics.c',
  'a510_pipeline.c',
  'a510_cmd_buffer.c',
  '../a510_knl.c',
  '../a510_knl_darwin.c',
  '../a510_compute_pm4.c',
)

a510_link_args = []
if host_machine.system() == 'darwin'
  a510_link_args += ['-Wl,-undefined,dynamic_lookup']
endif

libvulkan_a510 = shared_library(
  'vulkan_a510',
  [liba510_files, a510_entrypoints, freedreno_xml_header_files, sha1_h],
  include_directories : [
    inc_include,
    inc_src,
    inc_freedreno,
    inc_compiler,
    inc_gallium,
    inc_gallium_aux,
  ],
  link_with : [
    libfreedreno_ir3,
    libfreedreno_layout,
  ],
  dependencies : [
    idep_libfreedreno_common,
    dep_dl,
    dep_m,
    dep_thread,
    idep_nir,
    idep_vulkan_util,
    idep_vulkan_runtime,
    idep_mesautil,
  ],
  c_args : [no_override_init_args, '-Wno-unused-parameter', '-Wno-unused-function'],
  gnu_symbol_visibility : 'hidden',
  link_args : [vulkan_icd_link_args, ld_args_bsymbolic, ld_args_gc_sections, a510_link_args],
  link_depends : vulkan_icd_link_depends,
  install : true,
)

if host_machine.system() == 'linux'
  executable(
    'a510_ir3_inspect',
    ['a510_ir3_inspect.c', freedreno_xml_header_files, sha1_h],
    include_directories : [
      inc_include,
      inc_src,
      inc_freedreno,
      inc_compiler,
      inc_gallium,
      inc_gallium_aux,
    ],
    link_with : [libfreedreno_ir3],
    dependencies : [
      idep_libfreedreno_common,
      dep_m,
      dep_thread,
      idep_nir,
      idep_vtn,
      idep_mesautil,
    ],
    c_args : [no_override_init_args, '-Wno-unused-parameter', '-Wno-unused-function'],
  )
endif
