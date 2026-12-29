/*
 * Host macOS smoke tool: compiles real Apple AIR (.bc from Metal shaders)
 * through HakiOS's libair.a (air_to_nir) -> Mali-G720 FAU buffer lowering ->
 * Mesa 26.2.5 PAN_ARCH=12 (pan_shader_compile) -> Valhall/5th-Gen machine code!
 */
#define PAN_ARCH 12

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/air/nir_air.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/lib/pan_encoder.h"
#include "panfrost/lib/pan_desc.h"
#include "panfrost/lib/pan_shader.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

#define GPU_ID 0xc8700010ULL

extern void disassemble_valhall(FILE *fp, const void *code, size_t sz, bool verbose);

struct mali_buf_lower_ctx {
   uint32_t ssbo_fau_off[32];
   uint32_t ubo_fau_off[32];
   uint32_t next_fau_off;
};

static uint32_t
get_buf_fau_off(struct mali_buf_lower_ctx *ctx, bool is_ubo, uint32_t slot)
{
   uint32_t *tab = is_ubo ? ctx->ubo_fau_off : ctx->ssbo_fau_off;
   if (slot >= 32)
      return 0;
   if (tab[slot] == 0xffffffffu) {
      tab[slot] = ctx->next_fau_off;
      ctx->next_fau_off += 8u;
   }
   return tab[slot];
}

static bool
lower_air_buffers(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct mali_buf_lower_ctx *ctx = data;
   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_load_ubo: {
      if (!nir_src_is_const(intr->src[0]))
         return false;
      bool is_ubo = (intr->intrinsic == nir_intrinsic_load_ubo);
      uint32_t slot = nir_src_comp_as_uint(intr->src[0], 0);
      uint32_t foff = get_buf_fau_off(ctx, is_ubo, slot);
      nir_def *base = nir_load_push_constant(b, 1, 64, nir_imm_int(b, foff),
                                             .base = 0, .range = 0);
      nir_def *off = nir_u2u64(b, intr->src[1].ssa);
      nir_def *addr = nir_iadd(b, base, off);
      unsigned align_mul = nir_intrinsic_align_mul(intr);
      unsigned align_off = nir_intrinsic_align_offset(intr);
      if (!align_mul)
         align_mul = intr->def.bit_size / 8u;
      nir_def *val = is_ubo
         ? nir_load_global_constant(b, intr->def.num_components, intr->def.bit_size,
                                    addr, .align_mul = align_mul, .align_offset = align_off)
         : nir_load_global(b, intr->def.num_components, intr->def.bit_size,
                           addr, .align_mul = align_mul, .align_offset = align_off);
      nir_def_rewrite_uses(&intr->def, val);
      nir_instr_remove(&intr->instr);
      return true;
   }
   case nir_intrinsic_store_ssbo: {
      if (!nir_src_is_const(intr->src[1]))
         return false;
      uint32_t slot = nir_src_comp_as_uint(intr->src[1], 0);
      uint32_t foff = get_buf_fau_off(ctx, false, slot);
      nir_def *base = nir_load_push_constant(b, 1, 64, nir_imm_int(b, foff),
                                             .base = 0, .range = 0);
      nir_def *off = nir_u2u64(b, intr->src[2].ssa);
      nir_def *addr = nir_iadd(b, base, off);
      unsigned align_mul = nir_intrinsic_align_mul(intr);
      unsigned align_off = nir_intrinsic_align_offset(intr);
      if (!align_mul)
         align_mul = intr->src[0].ssa->bit_size / 8u;
      nir_store_global(b, intr->src[0].ssa, addr,
                       .write_mask = nir_intrinsic_write_mask(intr),
                       .align_mul = align_mul, .align_offset = align_off);
      nir_instr_remove(&intr->instr);
      return true;
   }
   default:
      return false;
   }
}

static bool
lower_vs_sysvals(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *val = NULL;
   switch (intr->intrinsic) {
   case nir_intrinsic_load_viewport_scale:
      val = nir_load_push_constant(b, 3, 32, nir_imm_int(b, 0), .base = 0, .range = 0);
      break;
   case nir_intrinsic_load_viewport_offset:
      val = nir_load_push_constant(b, 3, 32, nir_imm_int(b, 16), .base = 0, .range = 0);
      break;
   case nir_intrinsic_load_num_workgroups:
      val = nir_load_push_constant(b, intr->def.num_components, intr->def.bit_size,
                                   nir_imm_int(b, 0), .base = 0, .range = 0);
      break;
   case nir_intrinsic_load_workgroup_size:
      val = nir_imm_ivec3(b, 64, 1, 1);
      break;
   case nir_intrinsic_load_first_vertex:
   case nir_intrinsic_load_base_instance:
   case nir_intrinsic_load_noperspective_varyings_pan:
      val = nir_imm_zero(b, intr->def.num_components, intr->def.bit_size);
      break;
   case nir_intrinsic_load_rt_conversion_pan:
      val = nir_imm_int(b, 0);
      break;
   case nir_intrinsic_load_constant:
      val = nir_load_push_constant(b, intr->def.num_components, intr->def.bit_size,
                                   intr->src[0].ssa, .base = nir_intrinsic_base(intr),
                                   .range = nir_intrinsic_range(intr));
      break;
   default:
      return false;
   }
   nir_def_rewrite_uses(&intr->def, val);
   nir_instr_remove(&intr->instr);
   return true;
}

static unsigned
mali_type_size_vec4(const struct glsl_type *type, bool bindless)
{
   return glsl_count_attribute_slots(type, false);
}

static uint8_t *
read_file(const char *path, size_t *out_sz)
{
   FILE *fp = fopen(path, "rb");
   if (!fp) {
      perror(path);
      return NULL;
   }
   fseek(fp, 0, SEEK_END);
   long sz = ftell(fp);
   fseek(fp, 0, SEEK_SET);
   uint8_t *buf = malloc((size_t)sz);
   if (fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
      fclose(fp);
      free(buf);
      return NULL;
   }
   fclose(fp);
   *out_sz = (size_t)sz;
   return buf;
}

int
main(int argc, char **argv)
{
   if (argc < 2) {
      fprintf(stderr, "usage: %s <file.bc> [...]\n", argv[0]);
      return 1;
   }
   glsl_type_singleton_init_or_ref();
   int rc = 0;

   for (int a = 1; a < argc; a++) {
      const char *path = argv[a];
      size_t sz = 0;
      uint8_t *bc = read_file(path, &sz);
      if (!bc) {
         rc = 1;
         continue;
      }

      void *mem = ralloc_context(NULL);
      const char *err = NULL;
      struct air_shader_info ainfo = { 0 };
      const char *calls = NULL;
      int st = air_module_stage(mem, bc, sz, &calls, &err);
      if (st < 0) {
         fprintf(stderr, "NOTE %s: air_module_stage=%d (%s); calling air_to_nir directly\n",
                 path, st, err ? err : "none");
         st = MESA_SHADER_COMPUTE;
      }

      const nir_shader_compiler_options *opts =
         pan_get_nir_shader_compiler_options(PAN_ARCH, (mesa_shader_stage)st, false);
      struct air_to_nir_options aopts = { 0 };
      nir_shader *nir = air_to_nir(mem, bc, sz, NULL, &aopts, opts, &ainfo, &err);
      if (!nir) {
         fprintf(stderr, "FAIL %s: air_to_nir: %s\n", path, err ? err : "?");
         ralloc_free(mem);
         free(bc);
         rc = 1;
         continue;
      }

      printf("==========================================================\n");
      printf("AIR: %s  stage=%s  entry=%s  res=%u\n",
             path, _mesa_shader_stage_to_string(nir->info.stage),
             nir->info.name ? nir->info.name : "?", ainfo.num_resources);

      struct mali_buf_lower_ctx lctx;
      memset(&lctx, 0xff, sizeof(lctx));
      lctx.next_fau_off = 0;

      if (nir->info.stage == MESA_SHADER_COMPUTE &&
          nir->info.workgroup_size[0] == 0) {
         nir->info.workgroup_size[0] = 64;
         nir->info.workgroup_size[1] = 1;
         nir->info.workgroup_size[2] = 1;
      }

      NIR_PASS(_, nir, nir_lower_system_values);
      fprintf(stderr, "chk 1\n");
      NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries, nir_shader_get_entrypoint(nir), nir_var_shader_out);
      fprintf(stderr, "chk 2\n");
      NIR_PASS(_, nir, nir_lower_global_vars_to_local);
      NIR_PASS(_, nir, nir_lower_vars_to_ssa);
      NIR_PASS(_, nir, nir_opt_dce);
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_air_buffers,
               nir_metadata_control_flow, &lctx);
      fprintf(stderr, "chk 3\n");
      /* Preserve air_to_nir's gl_varying_slot / frag_result locations; set driver_location only */
      unsigned in_loc = 0, out_loc = 0;
      nir_foreach_shader_in_variable(v, nir) {
         v->data.driver_location = in_loc;
         in_loc += glsl_count_attribute_slots(v->type, false);
      }
      nir_foreach_shader_out_variable(v, nir) {
         v->data.driver_location = out_loc;
         out_loc += glsl_count_attribute_slots(v->type, false);
      }
      nir->num_inputs = in_loc;
      nir->num_outputs = out_loc;
      NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out,
               mali_type_size_vec4, nir_lower_io_lower_64bit_to_32);
      fprintf(stderr, "chk 4 (in=%u out=%u)\n", in_loc, out_loc);
      nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

      struct pan_compile_inputs inputs = {
         .gpu_id = GPU_ID,
         .gpu_variant = 0,
         .fau = {
            .reserved = lctx.next_fau_off / 4u,
         },
      };
      struct pan_varying_layout vlayout = { 0 };
      if (nir->info.stage == MESA_SHADER_VERTEX) {
         pan_varying_collect_formats(&vlayout, nir, GPU_ID, false, false);
         pan_build_varying_layout_compact(&vlayout, nir, GPU_ID);
         inputs.varying_layout = &vlayout;
         inputs.no_idvs = true;
         if (inputs.fau.reserved < 8)
            inputs.fau.reserved = 8;
      }
      struct pan_shader_info info = { 0 };
      struct util_dynarray binary;
      util_dynarray_init(&binary, NULL);

      pan_preprocess_nir(nir, GPU_ID);
      fprintf(stderr, "chk 5\n");
      pan_postprocess_nir(nir, &inputs, &info);
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_vs_sysvals,
               nir_metadata_control_flow, NULL);
      fprintf(stderr, "chk 6\n");
      pan_shader_compile(nir, &inputs, &binary, &info);
      fprintf(stderr, "chk 7\n");

      printf("G720: bin=%uB work_regs=%u tls=%u wls=%u fau_res=%u fau_cnt=%u preload=%#llx\n",
             (unsigned)binary.size, info.work_reg_count, info.tls_size, info.wls_size,
             inputs.fau.reserved, info.fau.count, (unsigned long long)info.preload);
      if (binary.size == 0) {
         fprintf(stderr, "FAIL %s: empty binary!\n", path);
         rc = 1;
      } else {
         disassemble_valhall(stdout, binary.data, binary.size, false);
      }

      util_dynarray_fini(&binary);
      ralloc_free(mem);
      free(bc);
   }

   glsl_type_singleton_decref();
   return rc;
}
