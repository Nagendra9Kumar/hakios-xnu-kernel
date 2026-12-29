// Thin userland /dev/darwin-mali runtime executor for MT6899 Mali-G720 MC8.
//
// SPDX-License-Identifier: MIT
#include "arcturus-engine/mali_exec.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "uapi/board/mali.h"

struct mali_device {
    int fd;
    struct darwin_mali_caps caps;
};

static void set_err(char* buf, size_t cap, const char* msg) {
    if (buf && cap) std::snprintf(buf, cap, "%s", msg ? msg : "unknown error");
}

extern "C" {

struct mali_device* mali_dev_open_hw(char* err, size_t err_cap) {
    int fd = ::open(DARWIN_MALI_PATH, O_RDWR);
    if (fd < 0) {
        if (err && err_cap) std::snprintf(err, err_cap, "open(%s): %s", DARWIN_MALI_PATH, std::strerror(errno));
        return nullptr;
    }
    auto* d = new mali_device{};
    d->fd = fd;
    if (::ioctl(fd, DARWIN_MALI_IOC_QUERY_CAPS, &d->caps) < 0) {
        if (err && err_cap) std::snprintf(err, err_cap, "QUERY_CAPS: %s", std::strerror(errno));
        ::close(fd);
        delete d;
        return nullptr;
    }
    return d;
}

void mali_dev_close_hw(struct mali_device* d) {
    if (!d) return;
    if (d->fd >= 0) ::close(d->fd);
    delete d;
}

int mali_dev_bo_alloc(struct mali_device* d, uint64_t size, uint32_t flags, struct mali_bo_ref* out) {
    if (!d || !out) return -EINVAL;
    struct darwin_mali_bo_alloc req{};
    req.size = size;
    req.flags = flags;
    if (::ioctl(d->fd, DARWIN_MALI_IOC_BO_ALLOC, &req) < 0) return -errno;
    *out = {};
    out->handle = req.handle;
    out->gpu_va = req.gpu_va;
    out->size = req.size;
    return 0;
}

void mali_dev_bo_free(struct mali_device* d, struct mali_bo_ref* bo) {
    if (!d || !bo || !bo->handle) return;
    struct darwin_mali_bo_free req{};
    req.handle = bo->handle;
    (void)::ioctl(d->fd, DARWIN_MALI_IOC_BO_FREE, &req);
    *bo = {};
}

int mali_dev_bo_write(struct mali_device* d, const struct mali_bo_ref* bo, uint64_t off, const void* src, uint32_t size) {
    if (!d || !bo || !src) return -EINVAL;
    struct darwin_mali_bo_rw req{};
    req.handle = bo->handle;
    req.offset = off;
    req.size = size;
    req.user_ptr = reinterpret_cast<uint64_t>(src);
    return ::ioctl(d->fd, DARWIN_MALI_IOC_BO_WRITE, &req) < 0 ? -errno : 0;
}

int mali_dev_bo_read(struct mali_device* d, const struct mali_bo_ref* bo, uint64_t off, void* dst, uint32_t size) {
    if (!d || !bo || !dst) return -EINVAL;
    struct darwin_mali_bo_rw req{};
    req.handle = bo->handle;
    req.offset = off;
    req.size = size;
    req.user_ptr = reinterpret_cast<uint64_t>(dst);
    return ::ioctl(d->fd, DARWIN_MALI_IOC_BO_READ, &req) < 0 ? -errno : 0;
}

int mali_dev_import_surface(struct mali_device* d, uint32_t sid, int rw, struct mali_bo_ref* out) {
    if (!d || !sid || !out) return -EINVAL;
    struct darwin_mali_bo_surface req{};
    req.surface_id = sid;
    req.flags = rw ? DARWIN_MALI_BO_WR : 0u;
    if (::ioctl(d->fd, DARWIN_MALI_IOC_BO_IMPORT_SURF, &req) < 0) return -errno;
    *out = {};
    out->handle = req.handle;
    out->gpu_va = req.gpu_va;
    out->size = req.size;
    out->width = req.width;
    out->height = req.height;
    out->bytes_per_row = req.bytes_per_row;
    out->pixel_format = req.pixel_format;
    return 0;
}

int mali_dev_bo_sync(struct mali_device* d, const struct mali_bo_ref* bo, uint64_t off, uint64_t size) {
    if (!d || !bo || !bo->handle) return -EINVAL;
    struct darwin_mali_bo_sync req{};
    req.handle = bo->handle;
    req.op = DARWIN_MALI_SYNC_CLEAN | DARWIN_MALI_SYNC_INV;
    req.offset = off;
    req.size = size;
    return ::ioctl(d->fd, DARWIN_MALI_IOC_BO_SYNC, &req) < 0 ? -errno : 0;
}

int mali_dev_reset_csg(struct mali_device* d, uint32_t* out_ep_cur, uint32_t* out_state) {
    if (!d) return -EINVAL;
    struct darwin_mali_status st{};
    int rc = ::ioctl(d->fd, DARWIN_MALI_IOC_RESET_CSG, &st);
    if (out_ep_cur) *out_ep_cur = st.ep_cur;
    if (out_state) *out_state = st.csg_state;
    return rc < 0 ? -errno : 0;
}

int mali_dev_query_status(struct mali_device* d, uint32_t* out_ep_cur, uint32_t* out_ep_req, uint32_t* out_state) {
    if (!d) return -EINVAL;
    struct darwin_mali_status st{};
    int rc = ::ioctl(d->fd, DARWIN_MALI_IOC_STATUS, &st);
    if (out_ep_cur) *out_ep_cur = st.ep_cur;
    if (out_ep_req) *out_ep_req = st.ep_req;
    if (out_state) *out_state = st.csg_state;
    return rc < 0 ? -errno : 0;
}

static int submit_cmds(struct mali_device* d, const uint64_t* cmds, uint32_t count,
                       const struct mali_bo_ref* sync_bo, uint32_t sync_val, uint32_t timeout_ms,
                       uint32_t* out_us, char* err, size_t err_cap) {
    struct darwin_mali_submit req{};
    req.cmds_ptr = reinterpret_cast<uint64_t>(cmds);
    req.cmds_bytes = count * 8u;
    req.timeout_ms = timeout_ms ? timeout_ms : 1000u;
    req.sync_handle = sync_bo ? sync_bo->handle : 0u;
    req.sync_offset = 0u;
    req.sync_value = sync_val;
    int rc = ::ioctl(d->fd, DARWIN_MALI_IOC_SUBMIT, &req);
    if (out_us) *out_us = req.elapsed_us;
    if (rc < 0) {
        const int saved_errno = errno;
        struct darwin_mali_status st{};
        (void)::ioctl(d->fd, DARWIN_MALI_IOC_STATUS, &st);
        if (err && err_cap) {
            std::snprintf(err, err_cap,
                          "SUBMIT rc=%d(%s) ext=%llu/%llu ep=%#x/%#x st=%#x flt=%#x/%#x as1=%#x@%#llx mmu=%#x",
                          saved_errno, std::strerror(saved_errno),
                          (unsigned long long)st.ring_extract, (unsigned long long)st.ring_insert,
                          st.ep_cur, st.ep_req, st.csg_state,
                          st.cs_fault, st.cs_fatal, st.as1_fault,
                          (unsigned long long)st.as1_fault_addr, st.mmu_rawstat);
        }
        return -saved_errno;
    }
    if (req.cs_fault || req.cs_fatal || req.as1_fault) {
        if (err && err_cap) {
            std::snprintf(err, err_cap, "GPU fault flt=%#x/%#x as1=%#x mmu=%#x",
                          req.cs_fault, req.cs_fatal, req.as1_fault, req.mmu_rawstat);
        }
        return -EIO;
    }
    return 0;
}

int mali_dev_run_compute(struct mali_device* d, const struct mali_emitted_pass* pass,
                         const struct mali_bo_ref* sync_bo, uint32_t sync_val, uint32_t timeout_ms,
                         uint32_t* out_us, char* err, size_t err_cap) {
    if (!d || !pass || !pass->cs_count) { set_err(err, err_cap, "invalid compute pass"); return -EINVAL; }
    uint32_t zero = 0;
    if (sync_bo) (void)mali_dev_bo_write(d, sync_bo, 0, &zero, 4);
    return submit_cmds(d, pass->cs_cmds, pass->cs_count, sync_bo, sync_val, timeout_ms, out_us, err, err_cap);
}

int mali_dev_run_gfx(struct mali_device* d, const struct mali_emitted_pass* pass,
                     const struct mali_bo_ref* sync_bo, uint32_t sync_a, uint32_t sync_b,
                     uint32_t timeout_ms, uint32_t* out_us_a, uint32_t* out_us_b,
                     char* err, size_t err_cap) {
    if (!d || !pass || !pass->vt_count || !pass->frag_count) { set_err(err, err_cap, "invalid gfx pass"); return -EINVAL; }
    uint32_t zero = 0;
    if (sync_bo) (void)mali_dev_bo_write(d, sync_bo, 0, &zero, 4);
    int rc = submit_cmds(d, pass->vt_cmds, pass->vt_count, sync_bo, sync_a, timeout_ms, out_us_a, err, err_cap);
    if (rc != 0) return rc;
    if (sync_bo) (void)mali_dev_bo_write(d, sync_bo, 0, &zero, 4);
    return submit_cmds(d, pass->frag_cmds, pass->frag_count, sync_bo, sync_b, timeout_ms, out_us_b, err, err_cap);
}

}  // extern "C"
