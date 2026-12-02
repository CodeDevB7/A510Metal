/* SPDX-License-Identifier: MIT */
/* Host-side Adreno 510 SPIR-V -> NIR -> Mesa ir3 gen5 disassembler & metadata inspector.
 * Mirrors a510_pipeline.c lowering verbatim so every compute/graphics shader can be
 * verified bit-for-bit on CI before booting physical Kenzo hardware. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/ralloc.h"
#include "util/u_math.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/spirv/nir_spirv.h"
#include "common/freedreno_dev_info.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_nir.h"
#include "ir3/ir3_shader.h"

static bool
lower_vk_cb(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   b->cursor = nir_before_instr(&intr->instr);
   switch (intr->intrinsic) {
   case nir_intrinsic_vulkan_resource_index: {
      uint32_t binding = nir_intrinsic_binding(intr);
      nir_def *idx = nir_iadd_imm(b, intr->src[0].ssa, binding);
      if (intr->def.num_components == 1) {
         nir_def_replace(&intr->def, idx);
      } else {
         nir_def *comps[4] = { idx, nir_imm_int(b, 0), nir_imm_int(b, 0), nir_imm_int(b, 0) };
         nir_def_replace(&intr->def, nir_vec(b, comps, intr->def.num_components));
      }
      return true;
   }
   case nir_intrinsic_load_vulkan_descriptor: {
      nir_def *src = intr->src[0].ssa;
      if (src->num_components == intr->def.num_components) {
         nir_def_replace(&intr->def, src);
      } else {
         nir_def *c0 = nir_channel(b, src, 0);
         nir_def *comps[4] = { c0, nir_imm_int(b, 0), nir_imm_int(b, 0), nir_imm_int(b, 0) };
         nir_def_replace(&intr->def, nir_vec(b, comps, intr->def.num_components));
      }
      return true;
   }
   case nir_intrinsic_load_push_constant: {
      uint32_t base_dwords = nir_intrinsic_base(intr) / 4u;
      nir_def *off_dwords = nir_ushr_imm(b, intr->src[0].ssa, 2);
      nir_def *load = nir_load_const_ir3(b, intr->def.num_components, intr->def.bit_size,
                                         off_dwords, .base = base_dwords);
      nir_def_replace(&intr->def, load);
      return true;
   }
   case nir_intrinsic_store_ssbo:
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap: {
      unsigned shift = nir_intrinsic_offset_shift(intr);
      if (shift > 0u) {
         unsigned off_idx = (intr->intrinsic == nir_intrinsic_store_ssbo) ? 2u : 1u;
         nir_def *byte_off = nir_ishl_imm(b, intr->src[off_idx].ssa, shift);
         nir_src_rewrite(&intr->src[off_idx], byte_off);
         nir_intrinsic_set_offset_shift(intr, 0u);
         return true;
      }
      return false;
   }
   default:
      return false;
   }
}

static int
inspect_spv(struct ir3_compiler *compiler, const char *arg)
{
   char path[512];
   const char *entry = "main";
   const char *colon = strchr(arg, ':');
   if (colon && (size_t)(colon - arg) < sizeof(path)) {
      memcpy(path, arg, (size_t)(colon - arg));
      path[colon - arg] = '\0';
      entry = colon + 1;
   } else {
      snprintf(path, sizeof(path), "%s", arg);
   }
   FILE *f = fopen(path, "rb");
   if (!f) {
      fprintf(stderr, "ERROR: cannot open %s\n", path);
      return 1;
   }
   fseek(f, 0, SEEK_END);
   long sz = ftell(f);
   fseek(f, 0, SEEK_SET);
   uint32_t *words = (uint32_t *)malloc((size_t)sz);
   if (!words || fread(words, 1, (size_t)sz, f) != (size_t)sz) {
      fclose(f);
      free(words);
      return 1;
   }
   fclose(f);

   const struct spirv_to_nir_options spirv_opts = {
      .environment = NIR_SPIRV_VULKAN,
      .ubo_addr_format = nir_address_format_32bit_index_offset,
      .ssbo_addr_format = nir_address_format_32bit_index_offset,
      .phys_ssbo_addr_format = nir_address_format_64bit_global,
      .push_const_addr_format = nir_address_format_logical,
      .shared_addr_format = nir_address_format_32bit_offset,
   };

   mesa_shader_stage stage = MESA_SHADER_COMPUTE;
   if (strstr(path, ".vert.") != NULL || strstr(path, "_vert.") != NULL)
      stage = MESA_SHADER_VERTEX;
   else if (strstr(path, ".frag.") != NULL || strstr(path, "_frag.") != NULL)
      stage = MESA_SHADER_FRAGMENT;

   nir_shader *nir = spirv_to_nir(words, (size_t)sz / 4u, NULL,
                                  stage, entry,
                                  &spirv_opts, ir3_get_compiler_options(compiler));
   free(words);
   if (!nir) {
      fprintf(stderr, "ERROR: spirv_to_nir failed for %s\n", path);
      return 1;
   }

   printf("\n============================================================\n");
   printf("SHADER: %s  stage=%d local_size=(%u,%u,%u) var=%d\n", path, (int)stage,
          nir->info.workgroup_size[0], nir->info.workgroup_size[1], nir->info.workgroup_size[2],
          nir->info.workgroup_size_variable);
   printf("============================================================\n");

   if (strstr(path, "m2v_") != NULL) {
      nir->info.num_ssbos = 8u;
      nir->info.num_ubos = 4u;
   } else if (stage == MESA_SHADER_COMPUTE) {
      nir->info.num_ssbos = 1u;
   }
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   NIR_PASS(_, nir, nir_split_var_copies);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   NIR_PASS(_, nir, nir_lower_system_values);
   if (stage == MESA_SHADER_COMPUTE) {
      nir_lower_compute_system_values_options csv_opts = { 0 };
      NIR_PASS(_, nir, nir_lower_compute_system_values, &csv_opts);
   } else {
      ir3_nir_lower_io_vars_to_temporaries(nir);
      nir_assign_io_var_locations(nir, nir_var_shader_in);
      nir_assign_io_var_locations(nir, nir_var_shader_out);
      ir3_nir_lower_io(nir);
   }
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const, nir_address_format_32bit_offset);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ubo | nir_var_mem_ssbo, nir_address_format_32bit_index_offset);
   if (stage == MESA_SHADER_COMPUTE)
      NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared, nir_address_format_32bit_offset);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_vk_cb, nir_metadata_control_flow, NULL);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

   struct ir3_shader_nir_options nir_opts = { 0 };
   ir3_finalize_nir(compiler, &nir_opts, nir);
   printf("--- NIR after ir3_finalize_nir ---\n");
   nir_print_shader(nir, stdout);

   bool has_pc = (strstr(path, "pc") != NULL || strstr(path, "fill") != NULL || strstr(path, "m2v_") != NULL);
   uint32_t push_vec4s = has_pc ? (strstr(path, "m2v_") != NULL ? 8u : compiler->const_upload_unit) : 0u;
   struct ir3_shader_options sopts = {
      .api_wavesize = IR3_SINGLE_OR_DOUBLE,
      .real_wavesize = IR3_SINGLE_OR_DOUBLE,
      .push_consts_type = push_vec4s ? IR3_PUSH_CONSTS_PER_STAGE : IR3_PUSH_CONSTS_NONE,
      .push_consts_base = 0u,
      .push_consts_dwords = push_vec4s * 4u,
      .nir_options = nir_opts,
   };
   if (push_vec4s) {
      sopts.const_allocs.consts[IR3_CONST_ALLOC_PUSH_CONSTS].offset_vec4 = 0u;
      sopts.const_allocs.consts[IR3_CONST_ALLOC_PUSH_CONSTS].size_vec4 = push_vec4s;
      sopts.const_allocs.max_const_offset_vec4 = push_vec4s;
   }

   struct ir3_shader *sh = ir3_shader_from_nir(compiler, nir, &sopts);
   struct ir3_shader_key key = { 0 };
   struct ir3_shader_variant *v = ir3_shader_create_variant(sh, &key, false);
   if (!v || !v->bin) {
      fprintf(stderr, "ERROR: ir3_shader_create_variant failed for %s\n", path);
      return 1;
   }

   uint32_t lid = ir3_find_sysval_regid(v, SYSTEM_VALUE_LOCAL_INVOCATION_ID);
   uint32_t wgid = ir3_find_sysval_regid(v, SYSTEM_VALUE_WORKGROUP_ID);
   const struct ir3_const_state *cs = ir3_const_state(v);
   printf("--- IR3 GEN5 METADATA ---\n");
   printf("instrlen=%u size=%uB constlen=%u max_reg=%d max_half_reg=%d dbl=%d has_ssbo=%d branchstack=%u\n",
          v->instrlen, v->info.size, v->constlen, v->info.max_reg, v->info.max_half_reg,
          v->info.double_threadsize, v->has_ssbo, ir3_shader_branchstack_hw(v));
   printf("local_id_regid=0x%x wgid_regid=0x%x imm_count=%u max_const_off=%u dp_off=%u dp_sz=%u ubo_ptrs_off=%u ubo_ranges=%u\n",
          lid, wgid, v->imm_state.count, cs->allocs.max_const_offset_vec4,
          cs->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4,
          cs->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].size_vec4,
          cs->allocs.consts[IR3_CONST_ALLOC_UBO_PTRS].offset_vec4,
          cs->ubo_state.num_enabled);
   for (unsigned r = 0; r < cs->ubo_state.num_enabled; ++r) {
      const struct ir3_ubo_range *ur = &cs->ubo_state.range[r];
      printf("  ubo_range[%u]: blk=%u off=%uB (c%u.x) [%u..%u)\n",
             r, ur->ubo.block, ur->offset, ur->offset / 16u, ur->start, ur->end);
   }
   if (stage == MESA_SHADER_VERTEX) {
      printf("VS pos_regid=0x%x vtxid0_regid=0x%x vtxid_regid=0x%x inst_regid=0x%x consts_ubo=%d cdata_sz=%u\n",
             ir3_find_output_regid(v, VARYING_SLOT_POS),
             ir3_find_sysval_regid(v, SYSTEM_VALUE_VERTEX_ID_ZERO_BASE),
             ir3_find_sysval_regid(v, SYSTEM_VALUE_VERTEX_ID),
             ir3_find_sysval_regid(v, SYSTEM_VALUE_INSTANCE_ID),
             cs->consts_ubo.idx, v->constant_data_size);
   } else if (stage == MESA_SHADER_FRAGMENT) {
      printf("FS color0_regid=0x%x color_mrt=%d total_in=%u\n",
             ir3_find_output_regid(v, FRAG_RESULT_DATA0), v->color0_mrt, v->total_in);
   }
   for (unsigned i = 0; i < v->imm_state.count; ++i)
      printf("  imm[%u] = 0x%08x\n", i, v->imm_state.values[i]);
   fflush(stdout);

   ralloc_free(v);
   ir3_shader_destroy(sh);
   return 0;
}

int
main(int argc, char **argv)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   setvbuf(stderr, NULL, _IONBF, 0);
   setenv("IR3_SHADER_DEBUG", "disasm", 1);
   glsl_type_singleton_init_or_ref();
   struct fd_dev_id dev_id = { .gpu_id = 510, .chip_id = 0x05010000u };
   const struct fd_dev_info *info = fd_dev_info_raw(&dev_id);
   if (!info) {
      fprintf(stderr, "ERROR: fd_dev_info_raw(510) returned NULL\n");
      return 1;
   }
   struct ir3_compiler_options copts = {
      .disable_cache = true,
      .bindless_fb_read_descriptor = -1,
      .bindless_fb_read_slot = -1,
   };
   struct ir3_compiler *compiler = ir3_compiler_create(NULL, &dev_id, info, &copts);
   if (!compiler) {
      fprintf(stderr, "ERROR: ir3_compiler_create failed\n");
      return 1;
   }
   compiler->nir_options.max_offset_shift = NULL;
   int rc = 0;
   for (int i = 1; i < argc; ++i) {
      if (inspect_spv(compiler, argv[i]) != 0)
         rc = 1;
   }
   ir3_compiler_destroy(compiler);
   glsl_type_singleton_decref();
   return rc;
}
