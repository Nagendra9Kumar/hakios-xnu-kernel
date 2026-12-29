/*
 * End-to-end bare-metal Mali-G720 MC8 (PAN_ARCH=12, CSF v3.6) compute shader test
 * running on iOS 27.2 userland over /dev/darwin-mali using Mesa 26.2.5.
 *
 * Builds a real NIR compute kernel (out[gid] = in[gid] * 3 + 1), compiles it with
 * pan_shader_compile() for gpu_id 0xc8700010, packs SHADER_PROGRAM + LOCAL_STORAGE
 * + FAU + RUN_COMPUTE via Mesa's cs_builder.h, submits over /dev/darwin-mali, and
 * verifies all 64 output elements.
 */
#define PAN_ARCH 12

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "genxml/cs_builder.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/lib/pan_desc.h"
#include "panfrost/lib/pan_encoder.h"
#include "panfrost/lib/pan_shader.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

#include "uapi/board/mali.h"

#define N_ELEMS 64u

static struct cs_buffer
no_overflow(void *cookie)
{
   (void)cookie;
   struct cs_buffer empty = { 0 };
   return empty;
}

static int
bo_alloc(int fd, uint64_t size, uint32_t flags, uint32_t *handle, uint64_t *gpu_va)
{
   struct darwin_mali_bo_alloc req = {
      .size = size,
      .flags = flags,
   };
   if (ioctl(fd, DARWIN_MALI_IOC_BO_ALLOC, &req) < 0)
      return -1;
   *handle = req.handle;
   *gpu_va = req.gpu_va;
   return 0;
}

static int
bo_write(int fd, uint32_t handle, uint64_t off, const void *src, uint32_t sz)
{
   struct darwin_mali_bo_rw req = {
      .handle = handle,
      .size = sz,
      .offset = off,
      .user_ptr = (uint64_t)(uintptr_t)src,
   };
   return ioctl(fd, DARWIN_MALI_IOC_BO_WRITE, &req);
}

static int
bo_read(int fd, uint32_t handle, uint64_t off, void *dst, uint32_t sz)
{
   struct darwin_mali_bo_rw req = {
      .handle = handle,
      .size = sz,
      .offset = off,
      .user_ptr = (uint64_t)(uintptr_t)dst,
   };
   return ioctl(fd, DARWIN_MALI_IOC_BO_READ, &req);
}

static void
bo_free(int fd, uint32_t handle)
{
   struct darwin_mali_bo_free req = { .handle = handle };
   (void)ioctl(fd, DARWIN_MALI_IOC_BO_FREE, &req);
}

/* Build NIR: out[gid.x] = in[gid.x] * 3 + 1; pointers passed in push constants 0..15 */
static nir_shader *
build_triple_plus_one_nir(uint32_t arch)
{
   const nir_shader_compiler_options *opts =
      pan_get_nir_shader_compiler_options(arch, MESA_SHADER_COMPUTE, false);
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts,
                                                  "klee_triple_plus_one");
   b.shader->info.workgroup_size[0] = N_ELEMS;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;

   nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);
   nir_def *byte_off = nir_u2u64(&b, nir_imul_imm(&b, gid, 4));
   nir_def *in_base = nir_load_push_constant(&b, 1, 64, nir_imm_int(&b, 0),
                                             .base = 0, .range = 16);
   nir_def *out_base = nir_load_push_constant(&b, 1, 64, nir_imm_int(&b, 8),
                                              .base = 0, .range = 16);
   nir_def *in_addr = nir_iadd(&b, in_base, byte_off);
   nir_def *out_addr = nir_iadd(&b, out_base, byte_off);
   nir_def *val = nir_load_global(&b, 1, 32, in_addr, .align_mul = 4);
   nir_def *res = nir_iadd_imm(&b, nir_imul_imm(&b, val, 3), 1);
   nir_store_global(&b, res, out_addr, .write_mask = 1, .align_mul = 4);
   return b.shader;
}

int
main(int argc, char **argv)
{
   bool compile_only = (argc > 1 && strcmp(argv[1], "--compile-only") == 0);
   uint64_t gpu_id = 0xc8700010ULL;
   struct darwin_mali_caps caps = { 0 };
   int fd = -1;

   if (!compile_only) {
      fd = open(DARWIN_MALI_PATH, O_RDWR);
      if (fd < 0) {
         fprintf(stderr, "mali-test: open(%s) failed: %s\n", DARWIN_MALI_PATH, strerror(errno));
         return 1;
      }
      if (ioctl(fd, DARWIN_MALI_IOC_QUERY_CAPS, &caps) < 0) {
         fprintf(stderr, "mali-test: QUERY_CAPS failed: %s\n", strerror(errno));
         close(fd);
         return 1;
      }
      gpu_id = caps.gpu_id;
      printf("mali-test: gpu_id=%#x arch=%u l2=%#x mmu=%#x csf=%#x glb=%#x sh=%#x csg=%u cs=%u va=%u\n",
             caps.gpu_id, caps.gpu_arch, caps.l2_features, caps.mmu_features,
             caps.csf_id, caps.glb_version, caps.shader_present,
             caps.csg_slot_count, caps.cs_slot_count, caps.va_bits);
   }

   /* 1. Compile real Mali-G720 (PAN_ARCH=12) compute shader from NIR via Mesa 26.2.5 */
   glsl_type_singleton_init_or_ref();
   nir_shader *nir = build_triple_plus_one_nir(PAN_ARCH);
   struct pan_compile_inputs inputs = {
      .gpu_id = gpu_id,
      .gpu_variant = 0,
      .fau = {
         .reserved = 4, /* words 0..1: in_ptr, words 2..3: out_ptr */
      },
   };
   struct pan_shader_info info = { 0 };
   struct util_dynarray binary;
   util_dynarray_init(&binary, NULL);

   pan_preprocess_nir(nir, gpu_id);
   pan_postprocess_nir(nir, &inputs, &info);
   pan_shader_compile(nir, &inputs, &binary, &info);

   printf("mali-test: compiled G720 CS: %u bytes, work_regs=%u, tls=%u, wls=%u, fau=%u\n",
          (unsigned)binary.size, info.work_reg_count, info.tls_size, info.wls_size,
          info.fau.count);
   if (binary.size == 0) {
      fprintf(stderr, "mali-test: empty shader binary!\n");
      return 1;
   }
   if (compile_only) {
      util_dynarray_fini(&binary);
      ralloc_free(nir);
      glsl_type_singleton_decref();
      printf("mali-test: --compile-only PASS\n");
      return 0;
   }

   /* 2. Allocate BOs in AS1 */
   uint32_t code_h, desc_h, in_h, out_h, sync_h;
   uint64_t code_va, desc_va, in_va, out_va, sync_va;
   if (bo_alloc(fd, 16384, DARWIN_MALI_BO_EX, &code_h, &code_va) < 0 ||
       bo_alloc(fd, 16384, DARWIN_MALI_BO_WR, &desc_h, &desc_va) < 0 ||
       bo_alloc(fd, 16384, DARWIN_MALI_BO_WR, &in_h,   &in_va)   < 0 ||
       bo_alloc(fd, 16384, DARWIN_MALI_BO_WR, &out_h,  &out_va)  < 0 ||
       bo_alloc(fd, 16384, DARWIN_MALI_BO_WR, &sync_h, &sync_va) < 0) {
      fprintf(stderr, "mali-test: BO_ALLOC failed: %s\n", strerror(errno));
      return 1;
   }

   uint32_t in_data[N_ELEMS], out_data[N_ELEMS];
   for (uint32_t i = 0; i < N_ELEMS; i++) {
      in_data[i] = i;
      out_data[i] = 0xdeadbeefu;
   }
   uint32_t sync_init = 0;
   bo_write(fd, code_h, 0, binary.data, (uint32_t)binary.size);
   bo_write(fd, in_h,   0, in_data, sizeof(in_data));
   bo_write(fd, out_h,  0, out_data, sizeof(out_data));
   bo_write(fd, sync_h, 0, &sync_init, sizeof(sync_init));

   /* 3. Pack SPD (0x0000), FAU (0x1000), TSD (0x2000) */
   uint8_t desc[16384];
   memset(desc, 0, sizeof(desc));

   pan_pack((struct mali_shader_program_packed *)(desc + 0x0000), SHADER_PROGRAM, cfg) {
      cfg.stage = MALI_SHADER_STAGE_COMPUTE;
      cfg.register_allocation = pan_register_allocation(info.work_reg_count);
      cfg.binary = code_va;
      cfg.preload.r48_r63 = (info.preload >> 48);
      cfg.flush_to_zero_mode = MALI_FLUSH_TO_ZERO_MODE_PRESERVE_SUBNORMALS;
   }

   uint64_t *fau_u64 = (uint64_t *)(desc + 0x1000);
   uint32_t *fau_u32 = (uint32_t *)(desc + 0x1000);
   fau_u64[0] = in_va;
   fau_u64[1] = out_va;
   pan_fau_foreach_imm(&info.fau, i) {
      if ((i + 1u) * 4u <= 4096u)
         fau_u32[i] = info.fau.words[i].constant;
   }
   uint32_t fau_count_u64 = (info.fau.count + 1u) / 2u;
   if (fau_count_u64 < 2u)
      fau_count_u64 = 2u;

   struct pan_tls_info tls_info = { 0 };
   GENX(pan_emit_tls)(&tls_info, (struct mali_local_storage_packed *)(desc + 0x2000));
   bo_write(fd, desc_h, 0, desc, sizeof(desc));

   /* 4. Emit CSF v3.6 RUN_COMPUTE + WAIT + SYNC_SET32 stream */
   uint32_t cs_regs = caps.cs_features & 0xffu;
   if (cs_regs == 0) cs_regs = 96;
   else cs_regs += 1;

   uint64_t cs_words[256];
   memset(cs_words, 0, sizeof(cs_words));
   struct cs_builder_conf conf = {
      .nr_registers = (uint8_t)cs_regs,
      .nr_kernel_registers = 4,
      .compute_ep_limit = 0,
      .alloc_buffer = no_overflow,
      .ls_sb_slot = 0,
   };
   struct cs_buffer root = {
      .cpu = cs_words,
      .gpu = 0x10004000ULL,
      .capacity = 256,
   };
   struct cs_builder cb;
   cs_builder_init(&cb, &conf, root);
   cs_req_res(&cb, CS_COMPUTE_RES);
   cs_select_endpoint_sb(&cb, 2);

   cs_move64_to(&cb, cs_reg64(&cb, MALI_COMPUTE_SR_SRT_0), 0);
   cs_move64_to(&cb, cs_reg64(&cb, MALI_COMPUTE_SR_FAU_0),
                (desc_va + 0x1000ULL) | ((uint64_t)fau_count_u64 << 56));
   cs_move64_to(&cb, cs_reg64(&cb, MALI_COMPUTE_SR_SPD_0), desc_va + 0x0000ULL);
   cs_move64_to(&cb, cs_reg64(&cb, MALI_COMPUTE_SR_TSD_0), desc_va + 0x2000ULL);
   cs_move32_to(&cb, cs_sr_reg32(&cb, COMPUTE, GLOBAL_ATTRIBUTE_OFFSET), 0);

   struct mali_compute_size_workgroup_packed wg;
   pan_pack(&wg, COMPUTE_SIZE_WORKGROUP, cfg) {
      cfg.workgroup_size_x = N_ELEMS;
      cfg.workgroup_size_y = 1;
      cfg.workgroup_size_z = 1;
      cfg.allow_merging_workgroups = false;
   }
   cs_move32_to(&cb, cs_sr_reg32(&cb, COMPUTE, WG_SIZE), wg.opaque[0]);
   cs_move32_to(&cb, cs_sr_reg32(&cb, COMPUTE, JOB_OFFSET_X), 0);
   cs_move32_to(&cb, cs_sr_reg32(&cb, COMPUTE, JOB_OFFSET_Y), 0);
   cs_move32_to(&cb, cs_sr_reg32(&cb, COMPUTE, JOB_OFFSET_Z), 0);
   cs_move32_to(&cb, cs_sr_reg32(&cb, COMPUTE, JOB_SIZE_X), 1);
   cs_move32_to(&cb, cs_sr_reg32(&cb, COMPUTE, JOB_SIZE_Y), 1);
   cs_move32_to(&cb, cs_sr_reg32(&cb, COMPUTE, JOB_SIZE_Z), 1);

   struct cs_shader_res_sel res_sel = { 0 };
   cs_run_compute(&cb, 1, MALI_TASK_AXIS_X, res_sel);
   cs_wait_slot(&cb, 2);

   /* Signal completion to sync_bo[0] = 0xcafebabe */
   cs_move64_to(&cb, cs_reg64(&cb, 0), sync_va);
   cs_move32_to(&cb, cs_reg32(&cb, 2), 0xcafebabeu);
   cs_sync32_set(&cb, false, MALI_CS_SYNC_SCOPE_SYSTEM,
                 cs_reg32(&cb, 2), cs_reg64(&cb, 0), cs_now());

   uint32_t cs_bytes = cs_root_chunk_size(&cb);
   bool valid = cs_is_valid(&cb);
   cs_builder_fini(&cb);
   printf("mali-test: CSF stream %u bytes (valid=%d)\n", cs_bytes, (int)valid);
   if (!valid || cs_bytes == 0) {
      fprintf(stderr, "mali-test: invalid CSF stream!\n");
      return 1;
   }

   /* 5. Submit! */
   struct darwin_mali_submit sub = {
      .cmds_ptr = (uint64_t)(uintptr_t)cs_words,
      .cmds_bytes = cs_bytes,
      .timeout_ms = 2000,
      .sync_handle = sync_h,
      .sync_offset = 0,
      .sync_value = 0xcafebabeu,
   };
   int rc = ioctl(fd, DARWIN_MALI_IOC_SUBMIT, &sub);
   printf("mali-test: SUBMIT rc=%d elapsed=%uus ext=%llu/%llu fault=%#x/%#x as1=%#x mmu=%#x\n",
          rc, sub.elapsed_us,
          (unsigned long long)sub.extract, (unsigned long long)sub.target_insert,
          sub.cs_fault, sub.cs_fatal, sub.as1_fault, sub.mmu_rawstat);

   /* 6. Read back & verify! */
   bo_read(fd, out_h, 0, out_data, sizeof(out_data));
   uint32_t pass = 0;
   for (uint32_t i = 0; i < N_ELEMS; i++) {
      uint32_t expect = i * 3u + 1u;
      if (out_data[i] == expect)
         pass++;
      else if (i < 8)
         printf("  mismatch[%u]: got=%#x expect=%#x\n", i, out_data[i], expect);
   }
   printf("mali-test: RESULT %u/%u %s\n", pass, N_ELEMS, (pass == N_ELEMS) ? "COMPUTE SHADER PASS!!" : "FAIL");

   bo_free(fd, sync_h);
   bo_free(fd, out_h);
   bo_free(fd, in_h);
   bo_free(fd, desc_h);
   bo_free(fd, code_h);
   close(fd);
   util_dynarray_fini(&binary);
   ralloc_free(nir);
   glsl_type_singleton_decref();
   return (pass == N_ELEMS) ? 0 : 1;
}
