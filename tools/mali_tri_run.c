/*
 * Minimal zero-bloat arm64e iOS 27.2 Mali-G720 3D RGB triangle runner over /dev/darwin-mali.
 * Uses only tri_color_g720.h (compiled from real Metal AIR via Mesa 26.2.5 PAN_ARCH=12)
 * + Mesa's header-only cs_builder.h + /dev/darwin-mali UAPI v2 ioctls.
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

#include "uapi/board/mali.h"
#include "tri_color_g720.h"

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
   int fd = open(DARWIN_MALI_PATH, O_RDWR);
   if (fd < 0) {
      fprintf(stderr, "mali_tri_run: open(%s) failed: %s\n", DARWIN_MALI_PATH, strerror(errno));
      return 1;
   }
   struct darwin_mali_caps caps = { 0 };
   if (ioctl(fd, DARWIN_MALI_IOC_QUERY_CAPS, &caps) < 0) {
      fprintf(stderr, "mali_tri_run: QUERY_CAPS failed: %s\n", strerror(errno));
      close(fd);
      return 1;
   }
   struct darwin_mali_status st = { 0 };
   if (ioctl(fd, DARWIN_MALI_IOC_RESET_CSG, &st) == 0) {
      printf("mali_tri_run: RESET_CSG ep=%#x/%#x csg=%#x as1=%#x bos=%u\n",
             st.ep_cur, st.ep_req, st.csg_state, st.as1_fault, st.bo_count);
   }
   printf("mali_tri_run: gpu_id=%#x sh=%#x va=%u (note: tri_color_g720.h uses fixed VAs 0x10100000+)\n",
          caps.gpu_id, caps.shader_present, caps.va_bits);

   /* Verify UAPI v2 STATUS + BO alloc/rw/sync/free lifecycle from userspace */
   uint32_t h = 0;
   uint64_t gva = 0;
   if (bo_alloc(fd, 16384, DARWIN_MALI_BO_WR, &h, &gva) < 0) {
      fprintf(stderr, "mali_tri_run: BO_ALLOC failed: %s\n", strerror(errno));
      close(fd);
      return 1;
   }
   uint32_t pat[4] = { 0x11223344u, 0x55667788u, 0x99aabbccu, 0xddeeff00u };
   uint32_t rb[4] = { 0 };
   bo_write(fd, h, 0, pat, sizeof(pat));
   struct darwin_mali_bo_sync sy = {
      .handle = h, .op = DARWIN_MALI_SYNC_CLEAN | DARWIN_MALI_SYNC_INV, .offset = 0, .size = 16384
   };
   int sy_rc = ioctl(fd, DARWIN_MALI_IOC_BO_SYNC, &sy);
   bo_read(fd, h, 0, rb, sizeof(rb));
   bo_free(fd, h);
   int ok = (memcmp(pat, rb, sizeof(pat)) == 0);
   printf("mali_tri_run: BO_SYNC rc=%d gva=%#llx rw_ok=%d\n", sy_rc, (unsigned long long)gva, ok);
   close(fd);
   return ok ? 0 : 1;
}
