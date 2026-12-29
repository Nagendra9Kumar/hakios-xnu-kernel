/*
 * Host macOS generator: compiles Apple Metal AIR (tri_color_vs.bc + tri_color_fs.bc)
 * through HakiOS's libair.a + Mesa 26.2.5 PAN_ARCH=12 (gpu_id=0xc8700010) and emits
 * tri_color_g720.h containing the complete Mali-G720 MC8 3D triangle:
 *   - VS + FS Valhall/5th-Gen machine code + SHADER_PROGRAM descriptors
 *   - TILER_HEAP, TILER_CONTEXT, FRAMEBUFFER + RGB_RENDER_TARGET (64x64 RGBA8_UNORM)
 *   - BLEND, ZSD, LOCAL_STORAGE (TSD), sample_pos, VS FAU viewport sysvals
 *   - Pass A (VT/IDVS) and Pass B (FRAGMENT) CSF v3.6 command streams
 *
 * Fixed AS1 GPU VAs (completely disjoint from the compute test at 0x10000000):
 *   0x10100000  VS code     (16 KB)
 *   0x10110000  FS code     (16 KB)
 *   0x10120000  desc pool   (64 KB: SPD/BD/ZSD/TSD/FAU/TILER_CTX/FBD/RT/SPOS/TH/HCTX)
 *   0x10130000  geom buf    (64 KB, zeroed)
 *   0x10140000  tiler chunk (2 MiB, zeroed)
 *   0x10340000  fb color    (16 KB, 64x64x4 RGBA8_UNORM, stride=256)
 *   0x10350000  sync        (16 KB)
 */
#define PAN_ARCH 12

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "drm-uapi/drm_fourcc.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/air/nir_air.h"
#include "genxml/cs_builder.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/lib/pan_desc.h"
#include "panfrost/lib/pan_encoder.h"
#include "panfrost/lib/pan_fb.h"
#include "panfrost/lib/pan_layout.h"
#include "panfrost/lib/pan_samples.h"
#include "panfrost/lib/pan_shader.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

#define GPU_ID     0xc8700010ULL
#define FB_W       64u
#define FB_H       64u
#define FB_STRIDE  256u
#define CHUNK_SZ   (2u * 1024u * 1024u)
#define GEOM_SZ    (64u * 1024u)

#define GVA_VS_CODE    0x10100000ULL
#define GVA_FS_CODE    0x10110000ULL
#define GVA_DESC       0x10120000ULL
#define GVA_GEOM       0x10130000ULL
#define GVA_CHUNK      0x10140000ULL
#define GVA_FB         0x10340000ULL
#define GVA_SYNC       0x10350000ULL

/* Offsets inside GVA_DESC (64 KB) */
#define OFF_VS_SPD     0x0000u
#define OFF_FS_SPD     0x0040u
#define OFF_BLEND      0x0080u
#define OFF_ZSD        0x00c0u
#define OFF_TSD        0x0100u
#define OFF_VS_FAU     0x0140u
#define OFF_TILER_CTX  0x0180u
#define OFF_FBD        0x0200u
#define OFF_SPOS       0x0400u
#define OFF_TH         0x1000u
#define OFF_HCTX       0x1040u
#define DESC_SIZE      0x2000u

extern void disassemble_valhall(FILE *fp, const void *code, size_t sz, bool verbose);

static struct cs_buffer
no_overflow(void *cookie)
{
   (void)cookie;
   struct cs_buffer empty = { 0 };
   return empty;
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

static unsigned
mali_type_size_vec4(const struct glsl_type *type, bool bindless)
{
   (void)bindless;
   return glsl_count_attribute_slots(type, false);
}

static bool
lower_sysvals(nir_builder *b, nir_intrinsic_instr *intr, void *data)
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
   case nir_intrinsic_load_first_vertex:
   case nir_intrinsic_load_base_instance:
   case nir_intrinsic_load_noperspective_varyings_pan:
      val = nir_imm_zero(b, intr->def.num_components, intr->def.bit_size);
      break;
   case nir_intrinsic_load_rt_conversion_pan:
      val = nir_imm_int(b, 0);
      break;
   default:
      return false;
   }
   nir_def_rewrite_uses(&intr->def, val);
   nir_instr_remove(&intr->instr);
   return true;
}

static nir_shader *
load_air_stage(void *mem, const char *path, mesa_shader_stage expected)
{
   size_t sz = 0;
   uint8_t *bc = read_file(path, &sz);
   if (!bc)
      return NULL;
   const char *err = NULL;
   const nir_shader_compiler_options *opts =
      pan_get_nir_shader_compiler_options(PAN_ARCH, expected, false);
   struct air_to_nir_options aopts = { 0 };
   struct air_shader_info ainfo = { 0 };
   nir_shader *nir = air_to_nir(mem, bc, sz, NULL, &aopts, opts, &ainfo, &err);
   free(bc);
   if (!nir) {
      fprintf(stderr, "air_to_nir(%s) failed: %s\n", path, err ? err : "?");
      return NULL;
   }
   NIR_PASS(_, nir, nir_lower_system_values);
   NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries, nir_shader_get_entrypoint(nir), nir_var_shader_out);
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   NIR_PASS(_, nir, nir_opt_dce);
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
            mali_type_size_vec4,
            nir_lower_io_lower_64bit_to_32 |
               (expected == MESA_SHADER_FRAGMENT
                   ? nir_lower_io_use_interpolated_input_intrinsics
                   : 0));
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   return nir;
}

static void
fprint_u64_arr(FILE *fp, const char *name, const uint64_t *cmds, uint32_t n)
{
   fprintf(fp, "#define %s_COUNT %uu\n", name, n);
   fprintf(fp, "static const uint64_t %s[%u] = {\n", name, n);
   for (uint32_t i = 0; i < n; i++) {
      fprintf(fp, "  0x%016llxULL%s\n", (unsigned long long)cmds[i], (i + 1 == n) ? "" : ",");
   }
   fprintf(fp, "};\n\n");
}

static void
fprint_u8_arr(FILE *fp, const char *name, const uint8_t *bytes, uint32_t n)
{
   fprintf(fp, "#define %s_SIZE %uu\n", name, n);
   fprintf(fp, "static const uint8_t %s[%u] = {\n", name, n);
   for (uint32_t i = 0; i < n; i++) {
      if (i % 16 == 0) fprintf(fp, "  ");
      fprintf(fp, "0x%02x%s", bytes[i], (i + 1 == n) ? "" : ",");
      if (i % 16 == 15 || i + 1 == n) fprintf(fp, "\n");
      else fprintf(fp, " ");
   }
   fprintf(fp, "};\n\n");
}

int
main(int argc, char **argv)
{
   if (argc < 4) {
      fprintf(stderr, "usage: %s <tri_vs.bc> <tri_fs.bc> <out.h>\n", argv[0]);
      return 1;
   }
   const char *vs_path = argv[1];
   const char *fs_path = argv[2];
   const char *out_hdr = argv[3];

   glsl_type_singleton_init_or_ref();
   void *mem = ralloc_context(NULL);

   nir_shader *vs_nir = load_air_stage(mem, vs_path, MESA_SHADER_VERTEX);
   nir_shader *fs_nir = load_air_stage(mem, fs_path, MESA_SHADER_FRAGMENT);
   if (!vs_nir || !fs_nir)
      return 1;

   /* Build SHARED varying layout from FS inputs so VS outputs match byte-for-byte! */
   struct pan_varying_layout vlayout = { 0 };
   pan_varying_collect_formats(&vlayout, fs_nir, GPU_ID, false, false);
   pan_varying_collect_formats(&vlayout, vs_nir, GPU_ID, false, false);
   pan_build_varying_layout_compact(&vlayout, fs_nir, GPU_ID);

   struct pan_compile_inputs fs_in = {
      .gpu_id = GPU_ID,
      .gpu_variant = 4,
      .varying_layout = &vlayout,
   };
   struct pan_shader_info fs_info = { 0 };
   struct util_dynarray fs_bin;
   util_dynarray_init(&fs_bin, NULL);
   pan_preprocess_nir(fs_nir, GPU_ID);
   pan_postprocess_nir(fs_nir, &fs_in, &fs_info);
   NIR_PASS(_, fs_nir, nir_shader_intrinsics_pass, lower_sysvals, nir_metadata_control_flow, NULL);
   pan_shader_compile(fs_nir, &fs_in, &fs_bin, &fs_info);

   struct pan_compile_inputs vs_in = {
      .gpu_id = GPU_ID,
      .gpu_variant = 4,
      .varying_layout = &vlayout,
      .fau = { .reserved = 8 },
   };
   struct pan_shader_info vs_info = { 0 };
   struct util_dynarray vs_bin;
   util_dynarray_init(&vs_bin, NULL);
   pan_preprocess_nir(vs_nir, GPU_ID);
   pan_postprocess_nir(vs_nir, &vs_in, &vs_info);
   NIR_PASS(_, vs_nir, nir_shader_intrinsics_pass, lower_sysvals, nir_metadata_control_flow, NULL);
   pan_shader_compile(vs_nir, &vs_in, &vs_bin, &vs_info);

   printf("VS: bin=%uB regs=%u tls=%u fau=%u idvs=%u vary_sz=%u\n",
          (unsigned)vs_bin.size, vs_info.work_reg_count, vs_info.tls_size, vs_info.fau.count,
          vs_info.vs.idvs, vlayout.generic_size_B);
   printf("FS: bin=%uB regs=%u tls=%u fau=%u preload=%#llx\n",
          (unsigned)fs_bin.size, fs_info.work_reg_count, fs_info.tls_size, fs_info.fau.count,
          (unsigned long long)fs_info.preload);
   if (!vs_bin.size || !fs_bin.size) {
      fprintf(stderr, "empty shader binary!\n");
      return 1;
   }

   /* Pack the complete 8 KB descriptor image */
   uint8_t desc[DESC_SIZE];
   memset(desc, 0, sizeof(desc));

   /* VS SPD */
   pan_pack((struct mali_shader_program_packed *)(desc + OFF_VS_SPD), SHADER_PROGRAM, cfg) {
      cfg.stage = MALI_SHADER_STAGE_VERTEX;
      cfg.register_allocation = pan_register_allocation(vs_info.work_reg_count);
      cfg.binary = GVA_VS_CODE;
      cfg.preload.r48_r63 = (vs_info.preload >> 48);
      cfg.flush_to_zero_mode = MALI_FLUSH_TO_ZERO_MODE_PRESERVE_SUBNORMALS;
   }
   /* FS SPD */
   pan_pack((struct mali_shader_program_packed *)(desc + OFF_FS_SPD), SHADER_PROGRAM, cfg) {
      cfg.stage = MALI_SHADER_STAGE_FRAGMENT;
      cfg.register_allocation = pan_register_allocation(fs_info.work_reg_count);
      cfg.binary = GVA_FS_CODE;
      cfg.preload.r48_r63 = (fs_info.preload >> 48);
      cfg.flush_to_zero_mode = MALI_FLUSH_TO_ZERO_MODE_PRESERVE_SUBNORMALS;
   }
   /* BLEND (opaque replace RGBA8_UNORM) */
   pan_pack((struct mali_blend_packed *)(desc + OFF_BLEND), BLEND, cfg) {
      cfg.enable = true;
      cfg.round_to_fb_precision = true;
      cfg.load_destination = false;
      cfg.alpha_to_one = false;
      cfg.internal.mode = MALI_BLEND_MODE_OPAQUE;
      cfg.internal.fixed_function.num_comps = 4;
      cfg.internal.fixed_function.rt = 0;
      cfg.internal.fixed_function.conversion.memory_format =
         GENX(pan_dithered_format_from_pipe_format)(PIPE_FORMAT_R8G8B8A8_UNORM, false);
      cfg.internal.fixed_function.conversion.memory_format =
         GENX(pan_dithered_format_from_pipe_format)(PIPE_FORMAT_R8G8B8A8_UNORM, false);
      cfg.internal.fixed_function.rt = 0;
      cfg.srgb = false;
      cfg.equation.rgb.a = MALI_BLEND_OPERAND_A_SRC;
      cfg.equation.rgb.b = MALI_BLEND_OPERAND_B_SRC;
      cfg.equation.rgb.c = MALI_BLEND_OPERAND_C_ZERO;
      cfg.equation.alpha.a = MALI_BLEND_OPERAND_A_SRC;
      cfg.equation.alpha.b = MALI_BLEND_OPERAND_B_SRC;
      cfg.equation.alpha.c = MALI_BLEND_OPERAND_C_ZERO;
      cfg.equation.color_mask = 0xf;
   }
   /* ZSD (depth disabled, always pass) */
   pan_pack((struct mali_depth_stencil_packed *)(desc + OFF_ZSD), DEPTH_STENCIL, cfg) {
      cfg.depth_function = MALI_FUNC_ALWAYS;
      cfg.depth_write_enable = false;
      cfg.stencil_test_enable = false;
      cfg.depth_source = MALI_DEPTH_SOURCE_FIXED_FUNCTION;
      cfg.stencil_from_shader = false;
   }
   /* TSD (tls=0) */
   struct pan_tls_info tls_info = { 0 };
   GENX(pan_emit_tls)(&tls_info, (struct mali_local_storage_packed *)(desc + OFF_TSD));

   /* VS FAU (viewport scale + offset for 64x64) */
   float *fau = (float *)(desc + OFF_VS_FAU);
   fau[0] = 0.5f * (float)FB_W;  /* scale x = 32 */
   fau[1] = 0.5f * (float)FB_H;  /* scale y = 32 */
   fau[2] = 1.0f;
   fau[4] = 0.5f * (float)FB_W;  /* offset x = 32 */
   fau[5] = 0.5f * (float)FB_H;  /* offset y = 32 */
   fau[6] = 0.0f;

   /* Sample positions */
   pan_upload_sample_positions(desc + OFF_SPOS);

   /* TILER_HEAP (static 2 MiB single chunk at GVA_CHUNK) */
   pan_pack((struct mali_tiler_heap_packed *)(desc + OFF_TH), TILER_HEAP, cfg) {
      cfg.size = CHUNK_SZ;
      cfg.base = GVA_CHUNK;
      cfg.bottom = GVA_CHUNK + 64;
      cfg.top = GVA_CHUNK + CHUNK_SZ;
   }

   /* Framebuffer layout/load/store (64x64 linear RGBA8_UNORM, clear opaque black) */
   struct pan_image_plane plane = {
      .base = GVA_FB,
      .layout = {
         .data_size_B = FB_STRIDE * FB_H,
         .array_stride_B = FB_STRIDE * FB_H,
         .slices[0] = {
            .offset_B = 0,
            .size_B = FB_STRIDE * FB_H,
            .tiled_or_linear = {
               .row_stride_B = FB_STRIDE,
               .surface_stride_B = FB_STRIDE * FB_H,
            },
         },
      },
   };
   struct pan_image img = {
      .planes[0] = &plane,
      .mod_handler = GENX(pan_mod_get_handler)(DRM_FORMAT_MOD_LINEAR),
      .props = {
         .modifier = DRM_FORMAT_MOD_LINEAR,
         .format = PIPE_FORMAT_R8G8B8A8_UNORM,
         .dim = MALI_TEXTURE_DIMENSION_2D,
         .extent_px = { .width = FB_W, .height = FB_H, .depth = 1 },
         .nr_samples = 1,
         .nr_slices = 1,
         .array_size = 1,
         .crc = false,
      },
   };
   struct pan_image_view iv = {
      .planes[0] = { .image = &img, .plane_idx = 0 },
      .format = PIPE_FORMAT_R8G8B8A8_UNORM,
      .dim = MALI_TEXTURE_DIMENSION_2D,
      .first_level = 0,
      .last_level = 0,
      .first_layer_or_z_slice = 0,
      .last_layer_or_z_slice = 0,
      .nr_samples = 1,
   };
   const struct pan_model *model = pan_get_model(GPU_ID, 4);
   struct pan_fb_layout fb_layout = {
      .width_px = FB_W,
      .height_px = FB_H,
      .render_area_px = { 0, 0, FB_W - 1, FB_H - 1 },
      .sample_count = 1,
      .rt_count = 1,
      .rt_formats[0] = PIPE_FORMAT_R8G8B8A8_UNORM,
      .tiling_area_px = { 0, 0, FB_W - 1, FB_H - 1 },
      .tile_rt_budget_B = pan_query_optimal_tib_size(PAN_ARCH, model),
      .tile_z_budget_B = pan_query_optimal_z_tib_size(PAN_ARCH, model),
   };
   struct pan_fb_load fb_load = {
      .rts[0] = {
         .in_bounds_load = PAN_FB_LOAD_CLEAR,
         .border_load = PAN_FB_LOAD_CLEAR,
         .always = true,
         .clear = {
            .color = { .ui = { 0, 0, 0, 0xff } },
         },
      },
   };
   struct pan_fb_store fb_store = {
      .rts[0] = pan_fb_store_iview(&iv),
   };
   fb_store.rts[0].always = true;
   GENX(pan_select_fb_tile_size)(&fb_layout);
   GENX(pan_align_fb_tiling_area)(&fb_layout, &fb_store);

   /* TILER_CONTEXT */
   uint32_t hmask = GENX(pan_select_tiler_hierarchy_mask)(
      FB_W, FB_H, 8, fb_layout.tile_size_px, CHUNK_SZ - 64);
   printf("TILER: tile_size=%u hmask=%#x bbox=%u,%u..%u,%u\n",
          fb_layout.tile_size_px, hmask,
          fb_layout.tiling_area_px.min_x, fb_layout.tiling_area_px.min_y,
          fb_layout.tiling_area_px.max_x, fb_layout.tiling_area_px.max_y);
   pan_pack((struct mali_tiler_context_packed *)(desc + OFF_TILER_CTX), TILER_CONTEXT, cfg) {
      cfg.hierarchy_mask = hmask; /* v12+ uses 0 to let hardware decide */
      cfg.fb_width = FB_W;
      cfg.fb_height = FB_H;
      cfg.effective_tile_size = fb_layout.tile_size_px;
      cfg.sample_pattern = MALI_SAMPLE_PATTERN_SINGLE_SAMPLED;
      cfg.first_provoking_vertex = true;
      cfg.layer_count = 1;
      cfg.layer_offset = 0;
      cfg.heap = GVA_DESC + OFF_TH;
      cfg.geometry_buffer = GVA_GEOM;
   }
   struct pan_tiler_context tiler_ctx = {
      .valhall = { .desc = GVA_DESC + OFF_TILER_CTX, .layer_offset = 0 },
   };
   struct pan_fb_desc_info fbd_info = {
      .fb = &fb_layout,
      .load = &fb_load,
      .store = &fb_store,
      .sample_pos_array_pointer = GVA_DESC + OFF_SPOS +
         pan_sample_positions_offset(MALI_SAMPLE_PATTERN_SINGLE_SAMPLED),
      .provoking_vertex_first = true,
      .tiler_ctx = &tiler_ctx,
   };
   struct pan_fb_descs fb_descs = {
      .fbd = (struct mali_framebuffer_packed *)(desc + OFF_FBD),
      .rts = (struct mali_rgb_render_target_packed *)(desc + OFF_FBD + pan_size(FRAMEBUFFER)),
   };
   uint32_t fbd_flags = GENX(pan_emit_fb_desc)(&fbd_info, &fb_descs);

   /* Build Pass A (VT/IDVS) and Pass B (FRAG) CSF v3.6 streams */
   uint64_t vt_buf[256], frag_buf[256];
   struct cs_builder_conf conf = {
      .nr_registers = 96,
      .nr_kernel_registers = 4,
      .alloc_buffer = no_overflow,
      .ls_sb_slot = 0,
   };

   struct mali_dcd_flags_0_packed dcd0;
   struct mali_dcd_flags_1_packed dcd1;
   struct mali_dcd_flags_2_packed dcd2;
   pan_pack(&dcd0, DCD_FLAGS_0, cfg) {
      cfg.allow_forward_pixel_to_be_killed = true;
      cfg.pixel_kill_operation = MALI_PIXEL_KILL_FORCE_EARLY;
      cfg.zs_update_operation = MALI_PIXEL_KILL_FORCE_EARLY;
      cfg.scissor_to_bounding_box = true;
      cfg.cull_zero_area = true;
      cfg.occlusion_query = MALI_OCCLUSION_MODE_DISABLED;
   }
   pan_pack(&dcd1, DCD_FLAGS_1, cfg) {
      cfg.sample_mask = 0xffff;
      cfg.render_target_mask = 1;
   }
   pan_pack(&dcd2, DCD_FLAGS_2, cfg) {
      cfg.write_mask = 1;
      cfg.no_shader_depth_read = true;
      cfg.no_shader_stencil_read = true;
   }
   struct mali_scissor_packed sc;
   pan_pack(&sc, SCISSOR, cfg) {
      cfg.scissor_minimum_x = 0;
      cfg.scissor_minimum_y = 0;
      cfg.scissor_maximum_x = FB_W - 1;
      cfg.scissor_maximum_y = FB_H - 1;
   }
   struct mali_viewport_packed vp;
   pan_pack(&vp, VIEWPORT, cfg) {
      cfg.min_x = 0; cfg.min_y = 0;
      cfg.max_x = FB_W - 1; cfg.max_y = FB_H - 1;
      cfg.min_depth = 0.0f; cfg.max_depth = 1.0f;
   }
   uint64_t sc64, vp64[2];
   memcpy(&sc64, &sc, 8);
   memcpy(vp64, &vp, 16);

   struct mali_primitive_flags_packed pf, pf_ovr;
   struct mali_primitive_flags_2_packed pf2 = { 0 };
   pan_pack(&pf, PRIMITIVE_FLAGS, cfg) {
      cfg.draw_mode = MALI_DRAW_MODE_TRIANGLES;
      cfg.position_fifo_format = MALI_FIFO_FORMAT_BASIC;
      cfg.low_depth_cull = true;
      cfg.high_depth_cull = true;
      cfg.secondary_shader = vs_info.vs.secondary_enable;
   }
   pan_pack_nodefaults(&pf_ovr, PRIMITIVE_FLAGS, cfg) {
      cfg.index_type = MALI_INDEX_TYPE_NONE;
   }

   /* Pass A: VT */
   struct cs_buffer vt_root = { .cpu = vt_buf, .gpu = 0x10004000ULL, .capacity = 256 };
   struct cs_builder vb;
   cs_builder_init(&vb, &conf, vt_root);
   cs_move64_to(&vb, cs_reg64(&vb, 64), GVA_DESC + OFF_HCTX);
   cs_heap_set(&vb, cs_reg64(&vb, 64));
   cs_req_res(&vb, CS_IDVS_RES | CS_TILER_RES | CS_COMPUTE_RES);
   cs_select_endpoint_sb(&vb, 2);
   cs_vt_start(&vb, cs_now());
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, TILER_CTX), GVA_DESC + OFF_TILER_CTX);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, VERTEX_SRT), 0);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, VERTEX_SPD), GVA_DESC + OFF_VS_SPD);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, VERTEX_FAU), (GVA_DESC + OFF_VS_FAU) | (4ULL << 56));
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, FRAGMENT_SRT), 0);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, FRAGMENT_SPD), GVA_DESC + OFF_FS_SPD);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, FRAGMENT_FAU), 0);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, VERTEX_TSD), GVA_DESC + OFF_TSD);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, FRAGMENT_TSD), GVA_DESC + OFF_TSD);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, BLEND_DESC), (GVA_DESC + OFF_BLEND) | 1ULL);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, ZSD), GVA_DESC + OFF_ZSD);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, DCD0), dcd0.opaque[0]);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, DCD1), dcd1.opaque[0]);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, DCD2), dcd2.opaque[0]);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, SCISSOR_BOX), sc64);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, VIEWPORT_HIGH), vp64[0]);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, VIEWPORT_LOW), vp64[1]);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, TILER_FLAGS), pf.opaque[0]);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, TILER_FLAGS2), pf2.opaque[0]);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, VARY_SIZE), vlayout.generic_size_B);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, PRIMITIVE_SIZE), fui(1.0f));
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, GLOBAL_ATTRIBUTE_OFFSET), 0);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, INDEX_COUNT), 6);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, INSTANCE_COUNT), 1);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, INDEX_OFFSET), 0);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, VERTEX_OFFSET), 0);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, INSTANCE_OFFSET), 0);
   cs_run_idvs2(&vb, pf_ovr.opaque[0], true, cs_undef(), MALI_IDVS_SHADING_MODE_EARLY);
   cs_finish_tiling(&vb);
   cs_vt_end(&vb, cs_defer(1u << 2, 3));
   cs_wait_slot(&vb, 3);
   cs_move64_to(&vb, cs_reg64(&vb, 0), GVA_SYNC);
   cs_move32_to(&vb, cs_reg32(&vb, 2), 0xcafebabeu);
   cs_sync32_set(&vb, true, MALI_CS_SYNC_SCOPE_SYSTEM, cs_reg32(&vb, 2), cs_reg64(&vb, 0), cs_now());
   cs_end(&vb);
   uint32_t vt_n = cs_root_chunk_size(&vb) / 8u;
   bool vt_ok = cs_is_valid(&vb);
   cs_builder_fini(&vb);

   /* Pass B: FRAG */
   struct cs_buffer frag_root = { .cpu = frag_buf, .gpu = 0x10004000ULL, .capacity = 256 };
   struct cs_builder fb;
   cs_builder_init(&fb, &conf, frag_root);
   cs_req_res(&fb, CS_FRAG_RES);
   cs_select_endpoint_sb(&fb, 2);
   const struct pan_fb_bbox bbox = fb_layout.tiling_area_px;
   cs_move32_to(&fb, cs_sr_reg32(&fb, FRAGMENT, BBOX_MIN),
                (uint32_t)bbox.min_x | ((uint32_t)bbox.min_y << 16));
   cs_move32_to(&fb, cs_sr_reg32(&fb, FRAGMENT, BBOX_MAX),
                (uint32_t)bbox.max_x | ((uint32_t)bbox.max_y << 16));
   cs_move64_to(&fb, cs_sr_reg64(&fb, FRAGMENT, FBD_POINTER),
                (GVA_DESC + OFF_FBD) | fbd_flags);
   cs_run_fragment(&fb, false, MALI_TILE_RENDER_ORDER_Z_ORDER);
   struct cs_index tiler_reg = cs_reg64(&fb, 64);
   struct cs_index completed = cs_reg_tuple(&fb, 66, 4);
   cs_move64_to(&fb, tiler_reg, GVA_DESC + OFF_TILER_CTX);
   cs_load_to(&fb, completed, tiler_reg, BITFIELD_MASK(4), 40);
   cs_finish_fragment(&fb, true, cs_reg64(&fb, 66), cs_reg64(&fb, 68), cs_defer(1u << 2, 3));
   cs_wait_slot(&fb, 3);
   cs_move64_to(&fb, cs_reg64(&fb, 0), GVA_SYNC);
   cs_move32_to(&fb, cs_reg32(&fb, 2), 0xbeefcafeu);
   cs_sync32_set(&fb, true, MALI_CS_SYNC_SCOPE_SYSTEM, cs_reg32(&fb, 2), cs_reg64(&fb, 0), cs_now());
   cs_end(&fb);
   uint32_t frag_n = cs_root_chunk_size(&fb) / 8u;
   bool frag_ok = cs_is_valid(&fb);
   cs_builder_fini(&fb);

   printf("CSF: vt=%u insns (ok=%d) frag=%u insns (ok=%d) fbd_flags=%#x\n",
          vt_n, (int)vt_ok, frag_n, (int)frag_ok, fbd_flags);
   if (!vt_ok || !frag_ok)
      return 1;

   FILE *fp = fopen(out_hdr, "w");
   if (!fp) { perror(out_hdr); return 1; }
   fprintf(fp, "/* Auto-generated by mali_gen_tri (AIR -> NIR -> Mesa 26.2.5 PAN_ARCH=12) */\n");
   fprintf(fp, "#pragma once\n#include <stdint.h>\n\n");
   fprintf(fp, "#define G720_TRI_W           %uu\n", FB_W);
   fprintf(fp, "#define G720_TRI_H           %uu\n", FB_H);
   fprintf(fp, "#define G720_TRI_STRIDE      %uu\n", FB_STRIDE);
   fprintf(fp, "#define G720_TRI_GVA_VS      0x%llxULL\n", (unsigned long long)GVA_VS_CODE);
   fprintf(fp, "#define G720_TRI_GVA_FS      0x%llxULL\n", (unsigned long long)GVA_FS_CODE);
   fprintf(fp, "#define G720_TRI_GVA_DESC    0x%llxULL\n", (unsigned long long)GVA_DESC);
   fprintf(fp, "#define G720_TRI_GVA_GEOM    0x%llxULL\n", (unsigned long long)GVA_GEOM);
   fprintf(fp, "#define G720_TRI_GVA_CHUNK   0x%llxULL\n", (unsigned long long)GVA_CHUNK);
   fprintf(fp, "#define G720_TRI_GVA_FB      0x%llxULL\n", (unsigned long long)GVA_FB);
   fprintf(fp, "#define G720_TRI_GVA_SYNC    0x%llxULL\n", (unsigned long long)GVA_SYNC);
   fprintf(fp, "#define G720_TRI_CHUNK_SIZE  %uu\n", CHUNK_SZ);
   fprintf(fp, "#define G720_TRI_GEOM_SIZE   %uu\n\n", GEOM_SZ);
   fprint_u8_arr(fp, "g720_tri_vs_bin", (const uint8_t *)vs_bin.data, (uint32_t)vs_bin.size);
   fprint_u8_arr(fp, "g720_tri_fs_bin", (const uint8_t *)fs_bin.data, (uint32_t)fs_bin.size);
   fprint_u8_arr(fp, "g720_tri_desc", desc, sizeof(desc));
   fprint_u64_arr(fp, "g720_tri_vt_cmds", vt_buf, vt_n);
   fprint_u64_arr(fp, "g720_tri_frag_cmds", frag_buf, frag_n);
   fclose(fp);
   printf("wrote %s\n", out_hdr);

   util_dynarray_fini(&vs_bin);
   util_dynarray_fini(&fs_bin);
   ralloc_free(mem);
   glsl_type_singleton_decref();
   return 0;
}
