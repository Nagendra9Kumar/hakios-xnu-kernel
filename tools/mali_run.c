/*
 * Minimal zero-bloat arm64e iOS 27.2 Mali-G720 compute shader runner.
 * No Mesa library links required — uses only triple_plus_one_g720.h (compiled by
 * host mali_compile via Mesa 26.2.5 PAN_ARCH=12) + Mesa's header-only cs_builder.h
 * + /dev/darwin-mali ioctls.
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

#include "genxml/cs_builder.h"
#include "uapi/board/mali.h"
#include "triple_plus_one_g720.h"

/* Tiny libc-backed stubs for cs_builder's util_dynarray (avoids linking libmesa_util.a) */
void *reralloc_size(const void *ctx, void *ptr, size_t size) { (void)ctx; return realloc(ptr, size); }
void ralloc_free(void *ptr) { free(ptr); }
unsigned util_dynarray_is_data_stack_allocated = 0;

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
   struct darwin_mali_bo_alloc req = { .size = size, .flags = flags };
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
      .handle = handle, .size = sz, .offset = off, .user_ptr = (uint64_t)(uintptr_t)src
   };
   return ioctl(fd, DARWIN_MALI_IOC_BO_WRITE, &req);
}

static int
bo_read(int fd, uint32_t handle, uint64_t off, void *dst, uint32_t sz)
{
   struct darwin_mali_bo_rw req = {
      .handle = handle, .size = sz, .offset = off, .user_ptr = (uint64_t)(uintptr_t)dst
   };
   return ioctl(fd, DARWIN_MALI_IOC_BO_READ, &req);
}

static void
bo_free(int fd, uint32_t handle)
{
   struct darwin_mali_bo_free req = { .handle = handle };
   (void)ioctl(fd, DARWIN_MALI_IOC_BO_FREE, &req);
}

int
main(void)
{
   struct darwin_mali_caps caps = { 0 };
   int fd = open(DARWIN_MALI_PATH, O_RDWR);
   if (fd < 0) {
      fprintf(stderr, "mali_run: open(%s) failed: %s\n", DARWIN_MALI_PATH, strerror(errno));
      return 1;
   }
   if (ioctl(fd, DARWIN_MALI_IOC_QUERY_CAPS, &caps) < 0) {
      fprintf(stderr, "mali_run: QUERY_CAPS failed: %s\n", strerror(errno));
      close(fd);
      return 1;
   }
   printf("mali_run: gpu_id=%#x arch=%u sh=%#x csg=%u cs=%u va=%u\n",
          caps.gpu_id, caps.gpu_arch, caps.shader_present,
          caps.csg_slot_count, caps.cs_slot_count, caps.va_bits);

   uint32_t code_h, desc_h, in_h, out_h, sync_h;
   uint64_t code_va, desc_va, in_va, out_va, sync_va;
   if (bo_alloc(fd, 16384, DARWIN_MALI_BO_EX, &code_h, &code_va) < 0 ||
       bo_alloc(fd, 16384, DARWIN_MALI_BO_WR, &desc_h, &desc_va) < 0 ||
       bo_alloc(fd, 16384, DARWIN_MALI_BO_WR, &in_h,   &in_va)   < 0 ||
       bo_alloc(fd, 16384, DARWIN_MALI_BO_WR, &out_h,  &out_va)  < 0 ||
       bo_alloc(fd, 16384, DARWIN_MALI_BO_WR, &sync_h, &sync_va) < 0) {
      fprintf(stderr, "mali_run: BO_ALLOC failed: %s\n", strerror(errno));
      close(fd);
      return 1;
   }

   uint32_t in_data[G720_CS_N_ELEMS], out_data[G720_CS_N_ELEMS];
   for (uint32_t i = 0; i < G720_CS_N_ELEMS; i++) {
      in_data[i] = i;
      out_data[i] = 0xdeadbeefu;
   }
   uint32_t sync_init = 0;
   bo_write(fd, code_h, 0, g720_cs_binary, G720_CS_BIN_SIZE);
   bo_write(fd, in_h,   0, in_data, sizeof(in_data));
   bo_write(fd, out_h,  0, out_data, sizeof(out_data));
   bo_write(fd, sync_h, 0, &sync_init, sizeof(sync_init));

   /* Pack SPD (patch binary VA into words 2..3), FAU (+0x1000), TSD (+0x2000) */
   uint8_t desc[16384];
   memset(desc, 0, sizeof(desc));

   struct mali_shader_program_packed spd;
   memcpy(&spd, g720_cs_spd_template, sizeof(spd));
   /* Word 2..3 in MALI_SHADER_PROGRAM holds 64-bit binary pointer (bits 0..63 of dword 2..3) */
   spd.opaque[2] = (uint32_t)code_va;
   spd.opaque[3] = (uint32_t)(code_va >> 32);
   memcpy(desc + 0x0000, &spd, sizeof(spd));

   uint64_t *fau_u64 = (uint64_t *)(desc + 0x1000);
   uint32_t *fau_u32 = (uint32_t *)(desc + 0x1000);
   fau_u64[0] = in_va;
   fau_u64[1] = out_va;
   for (unsigned i = 0; i < G720_CS_FAU_COUNT; i++) {
      if (g720_cs_fau_is_const[i])
         fau_u32[i] = g720_cs_fau_imms[i];
   }
   bo_write(fd, desc_h, 0, desc, sizeof(desc));

   /* Emit CSF v3.6 RUN_COMPUTE + WAIT(slot 2) + SYNC_SET32 */
   uint32_t cs_regs = caps.cs_features & 0xffu;
   cs_regs = cs_regs ? (cs_regs + 1u) : 96u;
   uint64_t cs_words[256];
   memset(cs_words, 0, sizeof(cs_words));
   struct cs_builder_conf conf = {
      .nr_registers = (uint8_t)cs_regs,
      .nr_kernel_registers = 4,
      .compute_ep_limit = 0,
      .alloc_buffer = no_overflow,
      .ls_sb_slot = 0,
   };
   struct cs_buffer root = { .cpu = cs_words, .gpu = 0x10004000ULL, .capacity = 256 };
   struct cs_builder cb;
   cs_builder_init(&cb, &conf, root);
   cs_req_res(&cb, CS_COMPUTE_RES);
   cs_select_endpoint_sb(&cb, 2);

   cs_move64_to(&cb, cs_reg64(&cb, MALI_COMPUTE_SR_SRT_0), 0);
   cs_move64_to(&cb, cs_reg64(&cb, MALI_COMPUTE_SR_FAU_0),
                (desc_va + 0x1000ULL) | ((uint64_t)G720_CS_FAU_U64 << 56));
   cs_move64_to(&cb, cs_reg64(&cb, MALI_COMPUTE_SR_SPD_0), desc_va + 0x0000ULL);
   cs_move64_to(&cb, cs_reg64(&cb, MALI_COMPUTE_SR_TSD_0), desc_va + 0x2000ULL);
   cs_move32_to(&cb, cs_sr_reg32(&cb, COMPUTE, GLOBAL_ATTRIBUTE_OFFSET), 0);
   cs_move32_to(&cb, cs_sr_reg32(&cb, COMPUTE, WG_SIZE), G720_CS_WG_SIZE_WORD);
   cs_move32_to(&cb, cs_sr_reg32(&cb, COMPUTE, JOB_OFFSET_X), 0);
   cs_move32_to(&cb, cs_sr_reg32(&cb, COMPUTE, JOB_OFFSET_Y), 0);
   cs_move32_to(&cb, cs_sr_reg32(&cb, COMPUTE, JOB_OFFSET_Z), 0);
   cs_move32_to(&cb, cs_sr_reg32(&cb, COMPUTE, JOB_SIZE_X), 1);
   cs_move32_to(&cb, cs_sr_reg32(&cb, COMPUTE, JOB_SIZE_Y), 1);
   cs_move32_to(&cb, cs_sr_reg32(&cb, COMPUTE, JOB_SIZE_Z), 1);

   struct cs_shader_res_sel res_sel = { 0 };
   cs_run_compute(&cb, 1, MALI_TASK_AXIS_X, res_sel);
   cs_wait_slot(&cb, 2);

   cs_move64_to(&cb, cs_reg64(&cb, 0), sync_va);
   cs_move32_to(&cb, cs_reg32(&cb, 2), 0xcafebabeu);
   cs_sync32_set(&cb, false, MALI_CS_SYNC_SCOPE_SYSTEM,
                 cs_reg32(&cb, 2), cs_reg64(&cb, 0), cs_now());

   uint32_t cs_bytes = cs_root_chunk_size(&cb);
   bool valid = cs_is_valid(&cb);
   cs_builder_fini(&cb);
   if (!valid || cs_bytes == 0) {
      fprintf(stderr, "mali_run: invalid CSF stream\n");
      return 1;
   }

   struct darwin_mali_submit sub = {
      .cmds_ptr = (uint64_t)(uintptr_t)cs_words,
      .cmds_bytes = cs_bytes,
      .timeout_ms = 2000,
      .sync_handle = sync_h,
      .sync_offset = 0,
      .sync_value = 0xcafebabeu,
   };
   int rc = ioctl(fd, DARWIN_MALI_IOC_SUBMIT, &sub);
   printf("mali_run: SUBMIT rc=%d elapsed=%uus ext=%llu/%llu fault=%#x/%#x as1=%#x mmu=%#x\n",
          rc, sub.elapsed_us,
          (unsigned long long)sub.extract, (unsigned long long)sub.target_insert,
          sub.cs_fault, sub.cs_fatal, sub.as1_fault, sub.mmu_rawstat);

   bo_read(fd, out_h, 0, out_data, sizeof(out_data));
   uint32_t pass = 0;
   for (uint32_t i = 0; i < G720_CS_N_ELEMS; i++) {
      uint32_t expect = i * 3u + 1u;
      if (out_data[i] == expect)
         pass++;
      else if (i < 8)
         printf("  mismatch[%u]: got=%#x expect=%#x\n", i, out_data[i], expect);
   }
   printf("mali_run: RESULT %u/%u %s\n", pass, G720_CS_N_ELEMS,
          (pass == G720_CS_N_ELEMS) ? "COMPUTE SHADER PASS!!" : "FAIL");

   bo_free(fd, sync_h);
   bo_free(fd, out_h);
   bo_free(fd, in_h);
   bo_free(fd, desc_h);
   bo_free(fd, code_h);
   close(fd);
   return (pass == G720_CS_N_ELEMS) ? 0 : 1;
}
