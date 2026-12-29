/*
 * Pure C11 Mali-G720 MC8 (MT6899, PAN_ARCH=12, gpu_variant=4) compiler and
 * CSF v3.6 descriptor + command-stream emitter built on HakiOS libair.a + Mesa 26.2.5.
 *
 * SPDX-License-Identifier: MIT
 */
#define PAN_ARCH 12

#include "arcturus-engine/mali_exec.hpp"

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
#include "panfrost/lib/pan_blend.h"
#include "panfrost/lib/pan_desc.h"
#include "panfrost/lib/pan_encoder.h"
#include "panfrost/lib/pan_fb.h"
#include "panfrost/lib/pan_layout.h"
#include "panfrost/lib/pan_props.h"
#include "panfrost/lib/pan_samples.h"
#include "panfrost/lib/pan_shader.h"
#include "panfrost/lib/pan_texture.h"
#include "panfrost/model/pan_model.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

#define OFF_VS_SPD    0x0000u
#define OFF_FS_SPD    0x0040u
#define OFF_BLEND     0x0080u
#define OFF_ZSD       0x00c0u
#define OFF_TSD       0x0100u
#define OFF_TILER_CTX 0x0180u
#define OFF_FBD       0x0200u
#define OFF_SPOS      0x0400u
#define OFF_TH        0x1000u
#define OFF_HCTX      0x1040u
#define OFF_FS_FAU    0x1200u
#define OFF_VS_FAU    0x1400u
#define OFF_GFX_SRT   0x1800u
#define OFF_CS_FAU    0x1000u
#define OFF_CS_TSD    0x2000u
#define OFF_CS_SRT    0x2400u

static void
set_err(char* buf, size_t cap, const char* msg)
{
   if (buf && cap) {
      snprintf(buf, cap, "%s", msg ? msg : "unknown error");
   }
}

static enum pipe_format
mali_pipe_fmt(enum mali_pixel_fmt f)
{
   switch (f) {
   case MALI_FMT_BGRA8_UNORM:  return PIPE_FORMAT_B8G8R8A8_UNORM;
   case MALI_FMT_R8_UNORM:     return PIPE_FORMAT_R8_UNORM;
   case MALI_FMT_RGBA16_FLOAT: return PIPE_FORMAT_R16G16B16A16_FLOAT;
   default:                    return PIPE_FORMAT_R8G8B8A8_UNORM;
   }
}

static uint32_t
mali_bpp(enum mali_pixel_fmt f)
{
   switch (f) {
   case MALI_FMT_R8_UNORM:     return 1u;
   case MALI_FMT_RGBA16_FLOAT: return 8u;
   default:                    return 4u;
   }
}

/* Pack 2D sampled textures + matching samplers into desc[srt_off..desc_cap) and return SRT | align. */
static uint64_t
pack_tex_srt(uint8_t* desc, uint64_t desc_gva, uint32_t srt_off, uint32_t desc_cap,
             const struct mali_tex_desc* tex, uint32_t num_tex,
             char* err, size_t err_cap)
{
   uint32_t count = num_tex < MALI_MAX_TEX_SLOTS ? num_tex : MALI_MAX_TEX_SLOTS;
   bool any = false;
   for (uint32_t i = 0; i < count; i++) {
      if (tex[i].gpu_va && tex[i].width && tex[i].height)
         any = true;
   }
   if (!any)
      return 0;

   uint32_t descs_off = srt_off + 0x100u;
   uint32_t total_descs = MALI_MAX_TEX_SLOTS * 2u; /* [0..7] textures, [8..15] samplers */
   uint32_t payload_off = ALIGN_POT(descs_off + total_descs * 32u, 64u);
   if (payload_off > desc_cap) {
      set_err(err, err_cap, "descriptor pool too small for texture SRT");
      return ~0ULL;
   }

   for (uint32_t i = 0; i < count; i++) {
      const struct mali_tex_desc* t = &tex[i];
      if (!t->gpu_va || !t->width || !t->height)
         continue;
      enum pipe_format pf = mali_pipe_fmt(t->fmt);
      uint32_t stride = t->stride ? t->stride : t->width * mali_bpp(t->fmt);
      struct pan_image_plane plane = {
         .base = t->gpu_va,
         .layout = {
            .data_size_B = (uint64_t)stride * t->height,
            .array_stride_B = (uint64_t)stride * t->height,
            .slices[0] = {
               .offset_B = 0,
               .size_B = (uint64_t)stride * t->height,
               .tiled_or_linear = {
                  .row_stride_B = stride,
                  .surface_stride_B = (uint64_t)stride * t->height,
               },
            },
         },
      };
      struct pan_image img = {
         .planes[0] = &plane,
         .mod_handler = GENX(pan_mod_get_handler)(DRM_FORMAT_MOD_LINEAR),
         .props = {
            .modifier = DRM_FORMAT_MOD_LINEAR,
            .format = pf,
            .dim = MALI_TEXTURE_DIMENSION_2D,
            .extent_px = { .width = t->width, .height = t->height, .depth = 1 },
            .nr_samples = 1,
            .nr_slices = 1,
            .array_size = 1,
         },
      };
      struct pan_image_view view = {
         .planes[0] = { .image = &img, .plane_idx = 0 },
         .format = pf,
         .dim = MALI_TEXTURE_DIMENSION_2D,
         .nr_samples = 1,
         .swizzle = { PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W },
      };
      uint32_t psz = GENX(pan_texture_estimate_payload_size)(&view);
      if (payload_off + psz > desc_cap) {
         set_err(err, err_cap, "texture payload exceeds descriptor pool");
         return ~0ULL;
      }
      struct pan_ptr payload = {
         .cpu = desc + payload_off,
         .gpu = desc_gva + payload_off,
      };
      GENX(pan_sampled_texture_emit)(
         &view, (struct mali_texture_packed*)(desc + descs_off + i * 32u), &payload);
      payload_off = ALIGN_POT(payload_off + psz, 64u);

      enum mali_wrap_mode wrap = t->repeat ? MALI_WRAP_MODE_REPEAT : MALI_WRAP_MODE_CLAMP_TO_EDGE;
      pan_pack((struct mali_sampler_packed*)(desc + descs_off + (MALI_MAX_TEX_SLOTS + i) * 32u),
               SAMPLER, cfg) {
         cfg.magnify_nearest = t->nearest != 0;
         cfg.minify_nearest = t->nearest != 0;
         cfg.wrap_mode_s = wrap;
         cfg.wrap_mode_t = wrap;
         cfg.wrap_mode_r = wrap;
         cfg.normalized_coordinates = true;
         cfg.minimum_lod = 0.0f;
         cfg.maximum_lod = 0.0f;
         cfg.compare_function = MALI_FUNC_NEVER;
      }
   }
   pan_pack((struct mali_resource_packed*)(desc + srt_off), RESOURCE, cfg) {
      cfg.address = desc_gva + descs_off;
      cfg.size = total_descs * 32u;
      cfg.contains_descriptors = true;
   }
   return (desc_gva + srt_off) | MALI_RESOURCE_TABLE_SIZE_ALIGNMENT;
}

static struct cs_buffer
no_overflow(void* cookie)
{
   (void)cookie;
   return (struct cs_buffer){ 0 };
}

static uint32_t
get_buf_fau_off(struct mali_compiled_shader* s, bool is_ubo, uint32_t slot)
{
   uint32_t* tab = is_ubo ? s->ubo_fau_off : s->ssbo_fau_off;
   if (slot >= MALI_MAX_BUF_SLOTS)
      return 0;
   if (tab[slot] == 0xffffffffu) {
      tab[slot] = s->next_fau_off;
      s->next_fau_off += 8u;
   }
   return tab[slot];
}

static bool
lower_air_buffers(nir_builder* b, nir_intrinsic_instr* intr, void* data)
{
   struct mali_compiled_shader* s = (struct mali_compiled_shader*)data;
   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_load_ubo: {
      if (!nir_src_is_const(intr->src[0]))
         return false;
      bool is_ubo = (intr->intrinsic == nir_intrinsic_load_ubo);
      uint32_t slot = nir_src_comp_as_uint(intr->src[0], 0);
      uint32_t foff = get_buf_fau_off(s, is_ubo, slot);
      nir_def* base = nir_load_push_constant(b, 1, 64, nir_imm_int(b, foff),
                                             .base = 0, .range = 0);
      nir_def* off = nir_u2u64(b, intr->src[1].ssa);
      nir_def* addr = nir_iadd(b, base, off);
      unsigned align_mul = nir_intrinsic_align_mul(intr);
      unsigned align_off = nir_intrinsic_align_offset(intr);
      if (!align_mul)
         align_mul = intr->def.bit_size / 8u;
      nir_def* val = is_ubo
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
      uint32_t foff = get_buf_fau_off(s, false, slot);
      nir_def* base = nir_load_push_constant(b, 1, 64, nir_imm_int(b, foff),
                                             .base = 0, .range = 0);
      nir_def* off = nir_u2u64(b, intr->src[2].ssa);
      nir_def* addr = nir_iadd(b, base, off);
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
lower_sysvals(nir_builder* b, nir_intrinsic_instr* intr, void* data)
{
   (void)data;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def* val = NULL;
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
mali_type_size_vec4(const struct glsl_type* type, bool bindless)
{
   (void)bindless;
   return glsl_count_attribute_slots(type, false);
}

struct mali_vfmt_info {
   uint32_t format;
   uint8_t comps;
   uint8_t bits;
   char kind;      /* f, h, u, s, U (unorm), S (snorm) */
   uint8_t bgra;
};

static const struct mali_vfmt_info mali_vfmt_table[] = {
   { 1, 2, 8, 'u', 0 }, { 2, 3, 8, 'u', 0 }, { 3, 4, 8, 'u', 0 },
   { 4, 2, 8, 's', 0 }, { 5, 3, 8, 's', 0 }, { 6, 4, 8, 's', 0 },
   { 7, 2, 8, 'U', 0 }, { 8, 3, 8, 'U', 0 }, { 9, 4, 8, 'U', 0 },
   { 10, 2, 8, 'S', 0 }, { 11, 3, 8, 'S', 0 }, { 12, 4, 8, 'S', 0 },
   { 13, 2, 16, 'u', 0 }, { 14, 3, 16, 'u', 0 }, { 15, 4, 16, 'u', 0 },
   { 16, 2, 16, 's', 0 }, { 17, 3, 16, 's', 0 }, { 18, 4, 16, 's', 0 },
   { 19, 2, 16, 'U', 0 }, { 20, 3, 16, 'U', 0 }, { 21, 4, 16, 'U', 0 },
   { 22, 2, 16, 'S', 0 }, { 23, 3, 16, 'S', 0 }, { 24, 4, 16, 'S', 0 },
   { 25, 2, 16, 'h', 0 }, { 26, 3, 16, 'h', 0 }, { 27, 4, 16, 'h', 0 },
   { 28, 1, 32, 'f', 0 }, { 29, 2, 32, 'f', 0 }, { 30, 3, 32, 'f', 0 }, { 31, 4, 32, 'f', 0 },
   { 32, 1, 32, 's', 0 }, { 33, 2, 32, 's', 0 }, { 34, 3, 32, 's', 0 }, { 35, 4, 32, 's', 0 },
   { 36, 1, 32, 'u', 0 }, { 37, 2, 32, 'u', 0 }, { 38, 3, 32, 'u', 0 }, { 39, 4, 32, 'u', 0 },
   { 42, 4, 8, 'U', 1 },
   { 45, 1, 8, 'u', 0 }, { 46, 1, 8, 's', 0 }, { 47, 1, 8, 'U', 0 }, { 48, 1, 8, 'S', 0 },
   { 49, 1, 16, 'u', 0 }, { 50, 1, 16, 's', 0 }, { 51, 1, 16, 'U', 0 }, { 52, 1, 16, 'S', 0 },
   { 53, 1, 16, 'h', 0 },
};

static const struct mali_vfmt_info*
find_mali_vfmt(uint32_t fmt)
{
   for (size_t i = 0; i < sizeof(mali_vfmt_table) / sizeof(mali_vfmt_table[0]); i++) {
      if (mali_vfmt_table[i].format == fmt)
         return &mali_vfmt_table[i];
   }
   return NULL;
}

struct vs_stage_in_ctx {
   struct mali_compiled_shader* s;
   const struct mali_vertex_desc* vdesc;
   uint8_t is_int[MALI_MAX_VERTEX_ATTRIBS];
   char err[160];
   bool failed;
};

static bool
lower_vs_stage_in_intr(nir_builder* b, nir_intrinsic_instr* intr, void* data)
{
   struct vs_stage_in_ctx* ctx = (struct vs_stage_in_ctx*)data;
   if (intr->intrinsic != nir_intrinsic_load_input)
      return false;
   unsigned loc = nir_intrinsic_io_semantics(intr).location;
   if (loc < VERT_ATTRIB_GENERIC0)
      return false;
   unsigned attr_idx = loc - VERT_ATTRIB_GENERIC0;
   if (!ctx->vdesc || attr_idx >= MALI_MAX_VERTEX_ATTRIBS) {
      snprintf(ctx->err, sizeof(ctx->err), "stage_in attribute %u out of range or missing descriptor", attr_idx);
      ctx->failed = true;
      return false;
   }
   const struct mali_vertex_attr* a = &ctx->vdesc->attrs[attr_idx];
   if (a->format == 0 || a->buffer_index >= MALI_MAX_VERTEX_BUFFERS) {
      snprintf(ctx->err, sizeof(ctx->err), "stage_in attribute %u unset (fmt=%u buf=%u)", attr_idx, a->format, a->buffer_index);
      ctx->failed = true;
      return false;
   }
   const struct mali_vfmt_info* f = find_mali_vfmt(a->format);
   if (!f) {
      snprintf(ctx->err, sizeof(ctx->err), "unsupported vertex format %u on attribute %u", a->format, attr_idx);
      ctx->failed = true;
      return false;
   }
   const struct mali_vertex_layout* l = &ctx->vdesc->layouts[a->buffer_index];

   b->cursor = nir_before_instr(&intr->instr);
   nir_def* index = NULL;
   if (l->step == 0) {
      index = nir_imm_int(b, 0);
   } else if (l->step == 1) {
      index = nir_load_vertex_id(b);
   } else if (l->step == 2) {
      index = nir_load_instance_id(b);
      if (l->step_rate > 1)
         index = nir_udiv_imm(b, index, l->step_rate);
   } else {
      snprintf(ctx->err, sizeof(ctx->err), "unsupported vertex step %u on buffer %u", l->step, a->buffer_index);
      ctx->failed = true;
      return false;
   }

   uint32_t foff = get_buf_fau_off(ctx->s, false, a->buffer_index);
   nir_def* buf_base = nir_load_push_constant(b, 1, 64, nir_imm_int(b, foff), .base = 0, .range = 0);
   nir_def* byte_off = nir_iadd_imm(b, nir_imul_imm(b, index, l->stride), a->offset);

   nir_def* raw[4] = { NULL, NULL, NULL, NULL };
   for (unsigned i = 0; i < f->comps; i++) {
      const unsigned byte = i * (f->bits / 8u);
      nir_def* addr = nir_iadd(b, buf_base, nir_u2u64(b, nir_iadd_imm(b, byte_off, byte & ~3u)));
      nir_def* word = nir_load_global_constant(b, 1, 32, addr, .align_mul = 4, .align_offset = 0);
      const unsigned shift = (byte & 3u) * 8u;
      if (f->bits == 32) {
         raw[i] = word;
      } else if (f->kind == 'h') {
         raw[i] = nir_channel(b, nir_unpack_half_2x16(b, nir_ushr_imm(b, word, shift)), 0);
      } else if (f->kind == 's' || f->kind == 'S') {
         raw[i] = nir_ibitfield_extract(b, word, nir_imm_int(b, shift), nir_imm_int(b, f->bits));
      } else {
         raw[i] = nir_ubitfield_extract(b, word, nir_imm_int(b, shift), nir_imm_int(b, f->bits));
      }
   }
   if (f->bgra && f->comps >= 3) {
      nir_def* tmp = raw[0];
      raw[0] = raw[2];
      raw[2] = tmp;
   }

   const bool want_int = ctx->is_int[attr_idx] != 0;
   const unsigned want_bits = intr->def.bit_size;
   const unsigned first_comp = nir_intrinsic_component(intr);
   const unsigned ncomp = intr->def.num_components;
   nir_def* out_c[4];
   for (unsigned k = 0; k < ncomp; k++) {
      unsigned ci = first_comp + k;
      nir_def* v = NULL;
      if (ci >= f->comps) {
         v = want_int ? nir_imm_intN_t(b, ci == 3 ? 1 : 0, 32)
                      : nir_imm_floatN_t(b, ci == 3 ? 1.0 : 0.0, 32);
      } else {
         v = raw[ci];
         if (!want_int) {
            if (f->kind == 'U') {
               float scale = 1.0f / (float)((1u << f->bits) - 1u);
               v = nir_fmul_imm(b, nir_u2f32(b, v), scale);
            } else if (f->kind == 'S') {
               float scale = 1.0f / (float)((1u << (f->bits - 1u)) - 1u);
               v = nir_fmax(b, nir_fmul_imm(b, nir_i2f32(b, v), scale), nir_imm_float(b, -1.0f));
            } else if (f->kind == 'u') {
               v = nir_u2f32(b, v);
            } else if (f->kind == 's') {
               v = nir_i2f32(b, v);
            }
         } else {
            if (f->kind == 'f' || f->kind == 'h')
               v = nir_f2i32(b, v);
         }
      }
      if (want_bits == 16)
         v = want_int ? nir_i2i16(b, v) : nir_f2f16(b, v);
      else if (want_bits == 8)
         v = want_int ? nir_i2i8(b, v) : nir_f2i8(b, v);
      out_c[k] = v;
   }
   nir_def* vec = (ncomp == 1) ? out_c[0] : nir_vec(b, out_c, ncomp);
   nir_def_rewrite_uses(&intr->def, vec);
   nir_instr_remove(&intr->instr);
   return true;
}

static bool
shift_tex_sampler_indices(nir_builder* b, nir_tex_instr* tex, void* data)
{
   (void)b;
   (void)data;
   if (tex->sampler_index < MALI_MAX_TEX_SLOTS)
      tex->sampler_index += MALI_MAX_TEX_SLOTS;
   return false;
}

static nir_shader*
load_air_nir(void* mem, const void* bc, size_t bc_size,
             mesa_shader_stage stage_hint, const struct mali_vertex_desc* vdesc,
             struct mali_compiled_shader* s, char* err, size_t err_cap)
{
   const char* aerr = NULL;
   const char* calls = NULL;
   int st = air_module_stage(mem, bc, bc_size, &calls, &aerr);
   if (st < 0)
      st = (int)stage_hint;
   const nir_shader_compiler_options* opts =
      pan_get_nir_shader_compiler_options(PAN_ARCH, (mesa_shader_stage)st, false);
   struct air_to_nir_options aopts = { 0 };
   struct air_shader_info ainfo = { 0 };
   nir_shader* nir = air_to_nir(mem, bc, bc_size, NULL, &aopts, opts, &ainfo, &aerr);
   if (!nir) {
      set_err(err, err_cap, aerr ? aerr : "air_to_nir failed");
      return NULL;
   }
   /* Reserve bytes 0..31 in VS FAU for viewport_scale (0) + viewport_offset (16). */
   if (nir->info.stage == MESA_SHADER_VERTEX && s->next_fau_off < 32u)
      s->next_fau_off = 32u;
   if (nir->info.stage == MESA_SHADER_COMPUTE && nir->info.workgroup_size[0] == 0) {
      nir->info.workgroup_size[0] = 64;
      nir->info.workgroup_size[1] = 1;
      nir->info.workgroup_size[2] = 1;
   }
   NIR_PASS(_, nir, nir_lower_system_values);
   NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries, nir_shader_get_entrypoint(nir), nir_var_shader_out);
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_air_buffers,
            nir_metadata_control_flow, s);

   struct vs_stage_in_ctx si_ctx = { .s = s, .vdesc = vdesc, .failed = false };
   unsigned in_loc = 0, out_loc = 0;
   nir_foreach_shader_in_variable(v, nir) {
      if (nir->info.stage == MESA_SHADER_VERTEX && v->data.location >= VERT_ATTRIB_GENERIC0) {
         unsigned ai = v->data.location - VERT_ATTRIB_GENERIC0;
         if (ai < MALI_MAX_VERTEX_ATTRIBS && glsl_type_is_integer(glsl_without_array(v->type)))
            si_ctx.is_int[ai] = 1;
      }
      v->data.driver_location = in_loc;
      in_loc += glsl_count_attribute_slots(v->type, false);
   }
   nir_foreach_shader_out_variable(v, nir) {
      v->data.driver_location = out_loc;
      out_loc += glsl_count_attribute_slots(v->type, false);
   }
   nir->num_inputs = in_loc;
   nir->num_outputs = out_loc;
   /* Smooth perspective-correct barycentric interpolation on fragment stage (verified on G720!). */
   NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out,
            mali_type_size_vec4,
            nir_lower_io_lower_64bit_to_32 |
               (nir->info.stage == MESA_SHADER_FRAGMENT
                   ? nir_lower_io_use_interpolated_input_intrinsics
                   : 0));
   if (nir->info.stage == MESA_SHADER_VERTEX) {
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_vs_stage_in_intr,
               nir_metadata_control_flow, &si_ctx);
      if (si_ctx.failed) {
         set_err(err, err_cap, si_ctx.err);
         return NULL;
      }
      nir_remove_dead_variables(nir, nir_var_shader_in, NULL);
      nir->num_inputs = 0;
   }
   /* Shift sampler indices past the fixed texture descriptor range [0..MALI_MAX_TEX_SLOTS-1]. */
   nir_shader_tex_pass(nir, shift_tex_sampler_indices, nir_metadata_all, NULL);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   return nir;
}

static int
finish_compile(nir_shader* nir, const struct pan_varying_layout* vlayout,
               struct mali_compiled_shader* out, char* err, size_t err_cap)
{
   struct pan_compile_inputs in = {
      .gpu_id = MALI_G720_GPU_ID,
      .gpu_variant = MALI_G720_GPU_VARIANT,
      .varying_layout = vlayout,
   };
   if (nir->info.stage == MESA_SHADER_VERTEX) {
      in.fau.reserved = out->next_fau_off > 32u ? (out->next_fau_off + 3u) / 4u : 8u;
   } else if (out->next_fau_off > 0) {
      in.fau.reserved = (out->next_fau_off + 3u) / 4u;
   }
   struct pan_shader_info info = { 0 };
   struct util_dynarray bin;
   util_dynarray_init(&bin, NULL);

   pan_preprocess_nir(nir, MALI_G720_GPU_ID);
   pan_postprocess_nir(nir, &in, &info);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_sysvals, nir_metadata_control_flow, NULL);
   pan_shader_compile(nir, &in, &bin, &info);
   if (!bin.size) {
      util_dynarray_fini(&bin);
      set_err(err, err_cap, "pan_shader_compile produced empty binary");
      return -1;
   }
   out->bin = (uint8_t*)malloc(bin.size);
   if (!out->bin) {
      util_dynarray_fini(&bin);
      set_err(err, err_cap, "out of memory");
      return -1;
   }
   memcpy(out->bin, bin.data, bin.size);
   out->bin_size = (uint32_t)bin.size;
   util_dynarray_fini(&bin);

   out->work_reg_count = info.work_reg_count;
   out->tls_size = info.tls_size;
   out->wls_size = info.wls_size;
   out->fau_count = info.fau.count;
   out->preload = info.preload;
   out->wg_size[0] = nir->info.workgroup_size[0];
   out->wg_size[1] = nir->info.workgroup_size[1];
   out->wg_size[2] = nir->info.workgroup_size[2];
   if (nir->info.stage == MESA_SHADER_VERTEX) {
      out->stage = MALI_STAGE_VERTEX;
      out->idvs = info.vs.idvs;
      out->secondary_enable = info.vs.secondary_enable;
      out->vary_size_bytes = vlayout ? vlayout->generic_size_B : 0;
   } else if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      out->stage = MALI_STAGE_FRAGMENT;
   } else {
      out->stage = MALI_STAGE_COMPUTE;
   }
   return 0;
}

static void
init_shader_buf_tabs(struct mali_compiled_shader* s)
{
   memset(s, 0, sizeof(*s));
   memset(s->ssbo_fau_off, 0xff, sizeof(s->ssbo_fau_off));
   memset(s->ubo_fau_off, 0xff, sizeof(s->ubo_fau_off));
}

int
mali_pan_compile_air(const void* bc, size_t bc_size,
                     struct mali_compiled_shader* out,
                     char* err, size_t err_cap)
{
   if (!bc || !bc_size || !out) {
      set_err(err, err_cap, "invalid arguments");
      return -1;
   }
   init_shader_buf_tabs(out);
   glsl_type_singleton_init_or_ref();
   void* mem = ralloc_context(NULL);
   nir_shader* nir = load_air_nir(mem, bc, bc_size, MESA_SHADER_COMPUTE, NULL, out, err, err_cap);
   int rc = -1;
   if (nir) {
      struct pan_varying_layout vlayout = { 0 };
      const struct pan_varying_layout* vl = NULL;
      if (nir->info.stage != MESA_SHADER_COMPUTE) {
         pan_varying_collect_formats(&vlayout, nir, MALI_G720_GPU_ID, false, false);
         pan_build_varying_layout_compact(&vlayout, nir, MALI_G720_GPU_ID);
         vl = &vlayout;
      }
      rc = finish_compile(nir, vl, out, err, err_cap);
   }
   ralloc_free(mem);
   return rc;
}

int
mali_pan_compile_air_pair(const void* vs_bc, size_t vs_sz,
                          const void* fs_bc, size_t fs_sz,
                          const struct mali_vertex_desc* vdesc,
                          struct mali_compiled_shader* out_vs,
                          struct mali_compiled_shader* out_fs,
                          char* err, size_t err_cap)
{
   if (!vs_bc || !fs_bc || !out_vs || !out_fs) {
      set_err(err, err_cap, "invalid arguments");
      return -1;
   }
   init_shader_buf_tabs(out_vs);
   init_shader_buf_tabs(out_fs);
   glsl_type_singleton_init_or_ref();
   void* mem = ralloc_context(NULL);
   nir_shader* vs_nir = load_air_nir(mem, vs_bc, vs_sz, MESA_SHADER_VERTEX, vdesc, out_vs, err, err_cap);
   nir_shader* fs_nir = vs_nir ? load_air_nir(mem, fs_bc, fs_sz, MESA_SHADER_FRAGMENT, NULL, out_fs, err, err_cap) : NULL;
   int rc = -1;
   if (vs_nir && fs_nir) {
      struct pan_varying_layout vlayout = { 0 };
      pan_varying_collect_formats(&vlayout, fs_nir, MALI_G720_GPU_ID, false, false);
      pan_varying_collect_formats(&vlayout, vs_nir, MALI_G720_GPU_ID, false, false);
      pan_build_varying_layout_compact(&vlayout, fs_nir, MALI_G720_GPU_ID);
      rc = finish_compile(fs_nir, &vlayout, out_fs, err, err_cap);
      if (rc == 0)
         rc = finish_compile(vs_nir, &vlayout, out_vs, err, err_cap);
      if (rc != 0)
         mali_pan_free_shader(out_fs);
   }
   ralloc_free(mem);
   return rc;
}

void
mali_pan_free_shader(struct mali_compiled_shader* s)
{
   if (s && s->bin) {
      free(s->bin);
      s->bin = NULL;
      s->bin_size = 0;
   }
}

int
mali_pan_emit_compute(const struct mali_compute_job* job,
                      struct mali_emitted_pass* out,
                      char* err, size_t err_cap)
{
   if (!job || !job->cs || !out) {
      set_err(err, err_cap, "invalid compute job");
      return -1;
   }
   const struct mali_compiled_shader* cs = job->cs;
   memset(out, 0, sizeof(*out));

   pan_pack((struct mali_shader_program_packed*)(out->desc + 0x0000u), SHADER_PROGRAM, cfg) {
      cfg.stage = MALI_SHADER_STAGE_COMPUTE;
      cfg.register_allocation = pan_register_allocation(cs->work_reg_count);
      cfg.binary = job->code_gva;
      cfg.preload.r48_r63 = (cs->preload >> 48);
      cfg.flush_to_zero_mode = MALI_FLUSH_TO_ZERO_MODE_PRESERVE_SUBNORMALS;
   }
   struct pan_tls_info tls_info = { .tls.size = cs->tls_size };
   GENX(pan_emit_tls)(&tls_info, (struct mali_local_storage_packed*)(out->desc + OFF_CS_TSD));

   uint64_t* fau = (uint64_t*)(out->desc + OFF_CS_FAU);
   for (uint32_t i = 0; i < MALI_MAX_BUF_SLOTS; i++) {
      if (cs->ssbo_fau_off[i] != 0xffffffffu && cs->ssbo_fau_off[i] + 8u <= 0x1000u)
         fau[cs->ssbo_fau_off[i] / 8u] = job->ssbo_gva[i];
      if (cs->ubo_fau_off[i] != 0xffffffffu && cs->ubo_fau_off[i] + 8u <= 0x1000u)
         fau[cs->ubo_fau_off[i] / 8u] = job->ubo_gva[i];
   }
   out->desc_size = 0x4000u;

   uint64_t cs_srt = pack_tex_srt(out->desc, job->desc_gva, OFF_CS_SRT, sizeof(out->desc),
                                  job->tex, job->num_tex, err, err_cap);
   if (cs_srt == ~0ULL)
      return -1;

   uint32_t wg_x = job->wg[0] ? job->wg[0] : (cs->wg_size[0] ? cs->wg_size[0] : 64u);
   uint32_t wg_y = job->wg[1] ? job->wg[1] : (cs->wg_size[1] ? cs->wg_size[1] : 1u);
   uint32_t wg_z = job->wg[2] ? job->wg[2] : (cs->wg_size[2] ? cs->wg_size[2] : 1u);
   uint32_t fau_u64 = (cs->next_fau_off + 7u) / 8u;
   if (fau_u64 < cs->fau_count)
      fau_u64 = cs->fau_count;

   struct mali_compute_size_workgroup_packed wg_word;
   pan_pack(&wg_word, COMPUTE_SIZE_WORKGROUP, cfg) {
      cfg.workgroup_size_x = wg_x;
      cfg.workgroup_size_y = wg_y;
      cfg.workgroup_size_z = wg_z;
   }

   struct cs_builder_conf conf = {
      .nr_registers = 96,
      .nr_kernel_registers = 4,
      .alloc_buffer = no_overflow,
      .ls_sb_slot = 0,
   };
   struct cs_buffer root = { .cpu = out->cs_cmds, .gpu = 0x10004000ULL, .capacity = 64 };
   struct cs_builder b;
   cs_builder_init(&b, &conf, root);
   cs_req_res(&b, CS_COMPUTE_RES);
   cs_select_endpoint_sb(&b, 2);
   cs_move64_to(&b, cs_sr_reg64(&b, COMPUTE, SRT_0), cs_srt);
   cs_move64_to(&b, cs_sr_reg64(&b, COMPUTE, FAU_0),
                (job->desc_gva + OFF_CS_FAU) | ((uint64_t)fau_u64 << 56));
   cs_move64_to(&b, cs_sr_reg64(&b, COMPUTE, SPD_0), job->desc_gva + 0x0000u);
   cs_move64_to(&b, cs_sr_reg64(&b, COMPUTE, TSD_0), job->desc_gva + OFF_CS_TSD);
   cs_move32_to(&b, cs_sr_reg32(&b, COMPUTE, GLOBAL_ATTRIBUTE_OFFSET), 0);
   cs_move32_to(&b, cs_sr_reg32(&b, COMPUTE, WG_SIZE), wg_word.opaque[0]);
   cs_move32_to(&b, cs_sr_reg32(&b, COMPUTE, JOB_OFFSET_X), 0);
   cs_move32_to(&b, cs_sr_reg32(&b, COMPUTE, JOB_OFFSET_Y), 0);
   cs_move32_to(&b, cs_sr_reg32(&b, COMPUTE, JOB_OFFSET_Z), 0);
   cs_move32_to(&b, cs_sr_reg32(&b, COMPUTE, JOB_SIZE_X), job->grid[0] ? job->grid[0] : 1u);
   cs_move32_to(&b, cs_sr_reg32(&b, COMPUTE, JOB_SIZE_Y), job->grid[1] ? job->grid[1] : 1u);
   cs_move32_to(&b, cs_sr_reg32(&b, COMPUTE, JOB_SIZE_Z), job->grid[2] ? job->grid[2] : 1u);
   cs_run_compute(&b, 0, MALI_TASK_AXIS_X, cs_shader_res_sel(0, 0, 0, 0));
   cs_wait_slot(&b, 2);
   cs_move64_to(&b, cs_reg64(&b, 0), job->sync_gva);
   cs_move32_to(&b, cs_reg32(&b, 2), job->sync_val);
   cs_sync32_set(&b, true, MALI_CS_SYNC_SCOPE_SYSTEM, cs_reg32(&b, 2), cs_reg64(&b, 0), cs_now());
   cs_end(&b);
   out->cs_count = cs_root_chunk_size(&b) / 8u;
   bool ok = cs_is_valid(&b);
   cs_builder_fini(&b);
   if (!ok) {
      set_err(err, err_cap, "invalid compute CSF stream");
      return -1;
   }
   return 0;
}

int
mali_pan_emit_gfx(const struct mali_gfx_job* job,
                  struct mali_emitted_pass* out,
                  char* err, size_t err_cap)
{
   if (!job || !job->vs || !job->fs || !out || !job->fb_width || !job->fb_height) {
      set_err(err, err_cap, "invalid gfx job");
      return -1;
   }
   memset(out, 0, sizeof(*out));
   uint8_t* desc = out->desc;
   const uint32_t W = job->fb_width, H = job->fb_height;
   const uint32_t stride = job->fb_stride ? job->fb_stride : W * 4u;
   const enum pipe_format pfmt = mali_pipe_fmt(job->fb_format);
   const bool blend_reads_dst = (job->blend != MALI_BLEND_OPAQUE);

   pan_pack((struct mali_shader_program_packed*)(desc + OFF_VS_SPD), SHADER_PROGRAM, cfg) {
      cfg.stage = MALI_SHADER_STAGE_VERTEX;
      cfg.register_allocation = pan_register_allocation(job->vs->work_reg_count);
      cfg.binary = job->vs_gva;
      cfg.preload.r48_r63 = (job->vs->preload >> 48);
      cfg.flush_to_zero_mode = MALI_FLUSH_TO_ZERO_MODE_PRESERVE_SUBNORMALS;
   }
   pan_pack((struct mali_shader_program_packed*)(desc + OFF_FS_SPD), SHADER_PROGRAM, cfg) {
      cfg.stage = MALI_SHADER_STAGE_FRAGMENT;
      cfg.register_allocation = pan_register_allocation(job->fs->work_reg_count);
      cfg.binary = job->fs_gva;
      cfg.preload.r48_r63 = (job->fs->preload >> 48);
      cfg.flush_to_zero_mode = MALI_FLUSH_TO_ZERO_MODE_PRESERVE_SUBNORMALS;
   }
   pan_pack((struct mali_blend_packed*)(desc + OFF_BLEND), BLEND, cfg) {
      cfg.enable = true;
      cfg.round_to_fb_precision = true;
      cfg.load_destination = blend_reads_dst;
      cfg.internal.mode = blend_reads_dst ? MALI_BLEND_MODE_FIXED_FUNCTION : MALI_BLEND_MODE_OPAQUE;
      cfg.internal.fixed_function.num_comps = 4;
      cfg.internal.fixed_function.rt = 0;
      cfg.internal.fixed_function.conversion.memory_format =
         GENX(pan_dithered_format_from_pipe_format)(pfmt, false);
      if (job->blend == MALI_BLEND_OPAQUE) {
         cfg.equation.rgb.a = MALI_BLEND_OPERAND_A_SRC;
         cfg.equation.rgb.b = MALI_BLEND_OPERAND_B_SRC;
         cfg.equation.rgb.c = MALI_BLEND_OPERAND_C_ZERO;
         cfg.equation.alpha.a = MALI_BLEND_OPERAND_A_SRC;
         cfg.equation.alpha.b = MALI_BLEND_OPERAND_B_SRC;
         cfg.equation.alpha.c = MALI_BLEND_OPERAND_C_ZERO;
      } else {
         struct pan_blend_equation eq = {
            .blend_enable = true,
            .rgb_func = PIPE_BLEND_ADD,
            .alpha_func = PIPE_BLEND_ADD,
            .color_mask = 0xf,
         };
         if (job->blend == MALI_BLEND_ALPHA) {
            eq.rgb_src_factor = PIPE_BLENDFACTOR_SRC_ALPHA;
            eq.rgb_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA;
            eq.alpha_src_factor = PIPE_BLENDFACTOR_ONE;
            eq.alpha_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA;
         } else if (job->blend == MALI_BLEND_PREMUL) {
            eq.rgb_src_factor = PIPE_BLENDFACTOR_ONE;
            eq.rgb_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA;
            eq.alpha_src_factor = PIPE_BLENDFACTOR_ONE;
            eq.alpha_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA;
         } else { /* MALI_BLEND_ADD */
            eq.rgb_src_factor = PIPE_BLENDFACTOR_ONE;
            eq.rgb_dst_factor = PIPE_BLENDFACTOR_ONE;
            eq.alpha_src_factor = PIPE_BLENDFACTOR_ONE;
            eq.alpha_dst_factor = PIPE_BLENDFACTOR_ONE;
         }
         pan_blend_to_fixed_function_equation(eq, &cfg.equation);
      }
      cfg.equation.color_mask = 0xf;
   }
   pan_pack((struct mali_depth_stencil_packed*)(desc + OFF_ZSD), DEPTH_STENCIL, cfg) {
      cfg.depth_function = MALI_FUNC_ALWAYS;
      cfg.depth_source = MALI_DEPTH_SOURCE_FIXED_FUNCTION;
   }
   if (job->vs->tls_size || job->fs->tls_size || job->vs->wls_size || job->fs->wls_size) {
      snprintf(err, err_cap, "TLS/WLS required (vs=%u/%u fs=%u/%u)",
               job->vs->tls_size, job->vs->wls_size, job->fs->tls_size, job->fs->wls_size);
      return -1;
   }
   struct pan_tls_info tls_info = { 0 };
   GENX(pan_emit_tls)(&tls_info, (struct mali_local_storage_packed*)(desc + OFF_TSD));

   float* fau = (float*)(desc + OFF_VS_FAU);
   fau[0] = 0.5f * (float)W;
   fau[1] = 0.5f * (float)H;
   fau[2] = 1.0f;
   fau[4] = 0.5f * (float)W;
   fau[5] = 0.5f * (float)H;
   fau[6] = 0.0f;
   uint32_t vs_fau_u64 = 4u;
   if (job->vs_fau && job->vs_fau_floats) {
      uint32_t nf = job->vs_fau_floats < 120u ? job->vs_fau_floats : 120u;
      memcpy(fau + 8, job->vs_fau, nf * sizeof(float));
      vs_fau_u64 = (8u + nf + 1u) / 2u;
   }
   uint64_t* vs_fau_q = (uint64_t*)(desc + OFF_VS_FAU);
   for (uint32_t i = 0; i < MALI_MAX_BUF_SLOTS; i++) {
      uint32_t o = job->vs->ssbo_fau_off[i];
      if (o != 0xffffffffu && o + 8u <= 0x400u) {
         vs_fau_q[o / 8u] = job->vs_ssbo_gva[i];
         if ((o + 8u) / 8u > vs_fau_u64) vs_fau_u64 = (o + 8u) / 8u;
      }
      o = job->vs->ubo_fau_off[i];
      if (o != 0xffffffffu && o + 8u <= 0x400u) {
         vs_fau_q[o / 8u] = job->vs_ubo_gva[i];
         if ((o + 8u) / 8u > vs_fau_u64) vs_fau_u64 = (o + 8u) / 8u;
      }
   }
   if (vs_fau_u64 < job->vs->fau_count) vs_fau_u64 = job->vs->fau_count;
   uint32_t fs_fau_u64 = 0u;
   float* fs_fau = (float*)(desc + OFF_FS_FAU);
   if (job->fs_fau && job->fs_fau_floats) {
      uint32_t nf = job->fs_fau_floats < 128u ? job->fs_fau_floats : 128u;
      memcpy(fs_fau, job->fs_fau, nf * sizeof(float));
      fs_fau_u64 = (nf + 1u) / 2u;
   }
   uint64_t* fs_fau_q = (uint64_t*)(desc + OFF_FS_FAU);
   for (uint32_t i = 0; i < MALI_MAX_BUF_SLOTS; i++) {
      uint32_t o = job->fs->ssbo_fau_off[i];
      if (o != 0xffffffffu && o + 8u <= 0x200u) {
         fs_fau_q[o / 8u] = job->fs_ssbo_gva[i];
         if ((o + 8u) / 8u > fs_fau_u64) fs_fau_u64 = (o + 8u) / 8u;
      }
      o = job->fs->ubo_fau_off[i];
      if (o != 0xffffffffu && o + 8u <= 0x200u) {
         fs_fau_q[o / 8u] = job->fs_ubo_gva[i];
         if ((o + 8u) / 8u > fs_fau_u64) fs_fau_u64 = (o + 8u) / 8u;
      }
   }
   if (fs_fau_u64 < job->fs->fau_count) fs_fau_u64 = job->fs->fau_count;
   uint64_t fs_srt = pack_tex_srt(desc, job->desc_gva, OFF_GFX_SRT, sizeof(out->desc),
                                  job->fs_tex, job->num_fs_tex, err, err_cap);
   if (fs_srt == ~0ULL)
      return -1;
   pan_upload_sample_positions(desc + OFF_SPOS);

   pan_pack((struct mali_tiler_heap_packed*)(desc + OFF_TH), TILER_HEAP, cfg) {
      cfg.size = job->chunk_size;
      cfg.base = job->chunk_gva;
      cfg.bottom = job->chunk_gva + 64u;
      cfg.top = job->chunk_gva + job->chunk_size;
   }

   struct pan_image_plane plane = {
      .base = job->fb_gva,
      .layout = {
         .data_size_B = (uint64_t)stride * H,
         .array_stride_B = (uint64_t)stride * H,
         .slices[0] = {
            .offset_B = 0,
            .size_B = (uint64_t)stride * H,
            .tiled_or_linear = {
               .row_stride_B = stride,
               .surface_stride_B = (uint64_t)stride * H,
            },
         },
      },
   };
   struct pan_image img = {
      .planes[0] = &plane,
      .mod_handler = GENX(pan_mod_get_handler)(DRM_FORMAT_MOD_LINEAR),
      .props = {
         .modifier = DRM_FORMAT_MOD_LINEAR,
         .format = pfmt,
         .dim = MALI_TEXTURE_DIMENSION_2D,
         .extent_px = { .width = W, .height = H, .depth = 1 },
         .nr_samples = 1,
         .nr_slices = 1,
         .array_size = 1,
      },
   };
   struct pan_image_view iv = {
      .planes[0] = { .image = &img, .plane_idx = 0 },
      .format = pfmt,
      .dim = MALI_TEXTURE_DIMENSION_2D,
      .nr_samples = 1,
   };
   const struct pan_model* model = pan_get_model(MALI_G720_GPU_ID, MALI_G720_GPU_VARIANT);
   struct pan_fb_layout fb_layout = {
      .width_px = W,
      .height_px = H,
      .render_area_px = { 0, 0, W - 1, H - 1 },
      .sample_count = 1,
      .rt_count = 1,
      .rt_formats[0] = pfmt,
      .tiling_area_px = { 0, 0, W - 1, H - 1 },
      .tile_rt_budget_B = pan_query_optimal_tib_size(PAN_ARCH, model),
      .tile_z_budget_B = pan_query_optimal_z_tib_size(PAN_ARCH, model),
   };
   struct pan_fb_load fb_load = { 0 };
   if (job->do_clear) {
      fb_load.rts[0].in_bounds_load = PAN_FB_LOAD_CLEAR;
      fb_load.rts[0].border_load = PAN_FB_LOAD_CLEAR;
      fb_load.rts[0].always = true;
      fb_load.rts[0].clear.color.ui[0] = job->clear_rgba[0];
      fb_load.rts[0].clear.color.ui[1] = job->clear_rgba[1];
      fb_load.rts[0].clear.color.ui[2] = job->clear_rgba[2];
      fb_load.rts[0].clear.color.ui[3] = job->clear_rgba[3];
   } else {
      fb_load.rts[0] = pan_fb_load_iview(&iv);
      fb_load.rts[0].always = true;
   }
   struct pan_fb_store fb_store = {
      .rts[0] = pan_fb_store_iview(&iv),
   };
   fb_store.rts[0].always = true;
   GENX(pan_select_fb_tile_size)(&fb_layout);
   GENX(pan_align_fb_tiling_area)(&fb_layout, &fb_store);

   uint32_t hmask = GENX(pan_select_tiler_hierarchy_mask)(
      W, H, 8, fb_layout.tile_size_px, job->chunk_size - 64u);
   pan_pack((struct mali_tiler_context_packed*)(desc + OFF_TILER_CTX), TILER_CONTEXT, cfg) {
      cfg.hierarchy_mask = hmask;
      cfg.fb_width = W;
      cfg.fb_height = H;
      cfg.effective_tile_size = fb_layout.tile_size_px;
      cfg.sample_pattern = MALI_SAMPLE_PATTERN_SINGLE_SAMPLED;
      cfg.first_provoking_vertex = true;
      cfg.layer_count = 1;
      cfg.heap = job->desc_gva + OFF_TH;
      cfg.geometry_buffer = job->geom_gva;
   }
   struct pan_tiler_context tiler_ctx = {
      .valhall = { .desc = job->desc_gva + OFF_TILER_CTX, .layer_offset = 0 },
   };
   struct pan_fb_desc_info fbd_info = {
      .fb = &fb_layout,
      .load = &fb_load,
      .store = &fb_store,
      .sample_pos_array_pointer = job->desc_gva + OFF_SPOS +
         pan_sample_positions_offset(MALI_SAMPLE_PATTERN_SINGLE_SAMPLED),
      .provoking_vertex_first = true,
      .tiler_ctx = &tiler_ctx,
   };
   struct pan_fb_descs fb_descs = {
      .fbd = (struct mali_framebuffer_packed*)(desc + OFF_FBD),
      .rts = (struct mali_rgb_render_target_packed*)(desc + OFF_FBD + pan_size(FRAMEBUFFER)),
   };
   uint32_t fbd_flags = GENX(pan_emit_fb_desc)(&fbd_info, &fb_descs);
   out->desc_size = 0x4000u;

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
      cfg.allow_forward_pixel_to_be_killed = !blend_reads_dst;
      cfg.pixel_kill_operation = blend_reads_dst ? MALI_PIXEL_KILL_WEAK_EARLY : MALI_PIXEL_KILL_FORCE_EARLY;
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
      cfg.scissor_maximum_x = W - 1;
      cfg.scissor_maximum_y = H - 1;
   }
   struct mali_viewport_packed vp;
   pan_pack(&vp, VIEWPORT, cfg) {
      cfg.max_x = W - 1; cfg.max_y = H - 1;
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
      cfg.secondary_shader = job->vs->secondary_enable;
   }
   enum mali_index_type index_type = MALI_INDEX_TYPE_NONE;
   if (job->index_gva && (job->index_size == 2 || job->index_size == 4)) {
      index_type = (job->index_size == 2) ? MALI_INDEX_TYPE_UINT16 : MALI_INDEX_TYPE_UINT32;
   }
   pan_pack_nodefaults(&pf_ovr, PRIMITIVE_FLAGS, cfg) {
      cfg.index_type = index_type;
   }

   /* Pass A: VT/IDVS */
   struct cs_buffer vt_root = { .cpu = out->vt_cmds, .gpu = 0x10004000ULL, .capacity = 128 };
   struct cs_builder vb;
   cs_builder_init(&vb, &conf, vt_root);
   cs_move64_to(&vb, cs_reg64(&vb, 64), job->desc_gva + OFF_HCTX);
   cs_heap_set(&vb, cs_reg64(&vb, 64));
   cs_req_res(&vb, CS_IDVS_RES | CS_TILER_RES | CS_COMPUTE_RES);
   cs_select_endpoint_sb(&vb, 2);
   cs_vt_start(&vb, cs_now());
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, TILER_CTX), job->desc_gva + OFF_TILER_CTX);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, VERTEX_SRT), 0);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, VERTEX_SPD), job->desc_gva + OFF_VS_SPD);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, VERTEX_FAU), (job->desc_gva + OFF_VS_FAU) | ((uint64_t)vs_fau_u64 << 56));
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, FRAGMENT_SRT), fs_srt);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, FRAGMENT_SPD), job->desc_gva + OFF_FS_SPD);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, FRAGMENT_FAU), fs_fau_u64 ? ((job->desc_gva + OFF_FS_FAU) | ((uint64_t)fs_fau_u64 << 56)) : 0);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, VERTEX_TSD), job->desc_gva + OFF_TSD);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, FRAGMENT_TSD), job->desc_gva + OFF_TSD);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, BLEND_DESC), (job->desc_gva + OFF_BLEND) | 1ULL);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, ZSD), job->desc_gva + OFF_ZSD);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, DCD0), dcd0.opaque[0]);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, DCD1), dcd1.opaque[0]);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, DCD2), dcd2.opaque[0]);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, SCISSOR_BOX), sc64);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, VIEWPORT_HIGH), vp64[0]);
   cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, VIEWPORT_LOW), vp64[1]);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, TILER_FLAGS), pf.opaque[0]);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, TILER_FLAGS2), pf2.opaque[0]);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, VARY_SIZE), job->vs->vary_size_bytes);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, PRIMITIVE_SIZE), fui(1.0f));
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, GLOBAL_ATTRIBUTE_OFFSET), 0);
   if (index_type != MALI_INDEX_TYPE_NONE) {
      cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, INDEX_BUFFER_SIZE), job->vertex_count * job->index_size);
      cs_move64_to(&vb, cs_sr_reg64(&vb, IDVS, INDEX_BUFFER), job->index_gva);
   }
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, INDEX_COUNT), job->vertex_count);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, INSTANCE_COUNT), job->instance_count ? job->instance_count : 1u);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, INDEX_OFFSET), 0);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, VERTEX_OFFSET), job->first_vertex);
   cs_move32_to(&vb, cs_sr_reg32(&vb, IDVS, INSTANCE_OFFSET), 0);
   cs_run_idvs2(&vb, pf_ovr.opaque[0], true, cs_undef(), MALI_IDVS_SHADING_MODE_EARLY);
   cs_finish_tiling(&vb);
   cs_vt_end(&vb, cs_defer(1u << 2, 3));
   cs_wait_slot(&vb, 3);
   cs_move64_to(&vb, cs_reg64(&vb, 0), job->sync_gva);
   cs_move32_to(&vb, cs_reg32(&vb, 2), job->sync_a_val);
   cs_sync32_set(&vb, true, MALI_CS_SYNC_SCOPE_SYSTEM, cs_reg32(&vb, 2), cs_reg64(&vb, 0), cs_now());
   cs_end(&vb);
   out->vt_count = cs_root_chunk_size(&vb) / 8u;
   bool vt_ok = cs_is_valid(&vb);
   cs_builder_fini(&vb);

   /* Pass B: FRAG */
   struct cs_buffer frag_root = { .cpu = out->frag_cmds, .gpu = 0x10004000ULL, .capacity = 64 };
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
                (job->desc_gva + OFF_FBD) | fbd_flags);
   cs_run_fragment(&fb, false, MALI_TILE_RENDER_ORDER_Z_ORDER);
   struct cs_index tiler_reg = cs_reg64(&fb, 64);
   struct cs_index completed = cs_reg_tuple(&fb, 66, 4);
   cs_move64_to(&fb, tiler_reg, job->desc_gva + OFF_TILER_CTX);
   cs_load_to(&fb, completed, tiler_reg, BITFIELD_MASK(4), 40);
   cs_finish_fragment(&fb, true, cs_reg64(&fb, 66), cs_reg64(&fb, 68), cs_defer(1u << 2, 3));
   cs_wait_slot(&fb, 3);
   cs_move64_to(&fb, cs_reg64(&fb, 0), job->sync_gva);
   cs_move32_to(&fb, cs_reg32(&fb, 2), job->sync_b_val);
   cs_sync32_set(&fb, true, MALI_CS_SYNC_SCOPE_SYSTEM, cs_reg32(&fb, 2), cs_reg64(&fb, 0), cs_now());
   cs_end(&fb);
   out->frag_count = cs_root_chunk_size(&fb) / 8u;
   bool frag_ok = cs_is_valid(&fb);
   cs_builder_fini(&fb);

   if (!vt_ok || !frag_ok) {
      set_err(err, err_cap, "invalid gfx CSF stream");
      return -1;
   }
   return 0;
}
