/*
 * /dev/darwin-mali userland <-> kernel interface for MT6899 Mali-G720 MC8 (CSF v3.6).
 *
 * Thin transport exposing the live CSF MCU, AS1 4 KB LPAE VM, BO allocation/sync,
 * and CSG0/CS0 ringbuffer submission so compute/3D/Metal work runs in userland
 * without kernel flashes.
 */
#ifndef _UAPI_BOARD_MALI_H_
#define _UAPI_BOARD_MALI_H_

#include <stdint.h>
#include <sys/ioccom.h>

#define DARWIN_MALI_PATH        "/dev/darwin-mali"

#define DARWIN_MALI_BO_WR       (1u << 0)
#define DARWIN_MALI_BO_EX       (1u << 1)
#define DARWIN_MALI_BO_CACHED   (1u << 2)
#define DARWIN_MALI_BO_SURFACE  (1u << 3) /* read-only/rw imported MiniIOSurface */

#define DARWIN_MALI_SYNC_CLEAN  (1u << 0)
#define DARWIN_MALI_SYNC_INV    (1u << 1)

#define DARWIN_MALI_EP_COMPUTE  0x00008u
#define DARWIN_MALI_EP_FRAG     0x00800u
#define DARWIN_MALI_EP_TILER    0x10000u
#define DARWIN_MALI_EP_ALL      (DARWIN_MALI_EP_COMPUTE | DARWIN_MALI_EP_FRAG | DARWIN_MALI_EP_TILER)

struct darwin_mali_caps {
	uint32_t gpu_id;
	uint32_t gpu_arch;
	uint32_t l2_features;
	uint32_t mmu_features;
	uint32_t csf_id;
	uint32_t glb_version;
	uint32_t shader_present;
	uint32_t shader_present_hi;
	uint32_t l2_present;
	uint32_t coherency_protocol;
	uint32_t csg_slot_count;
	uint32_t cs_slot_count;
	uint32_t cs_features;
	uint32_t suspend_size;
	uint32_t va_bits;
	uint32_t pad;
};

struct darwin_mali_bo_alloc {
	uint64_t size;          /* in: requested bytes (rounded up to 16 KB) */
	uint32_t flags;         /* in: DARWIN_MALI_BO_* */
	uint32_t handle;        /* out: opaque BO handle (> 0) */
	uint64_t gpu_va;        /* out: mapped GPU VA in AS1 */
};

struct darwin_mali_bo_free {
	uint32_t handle;        /* in */
	uint32_t pad;
};

struct darwin_mali_bo_rw {
	uint32_t handle;        /* in */
	uint32_t size;          /* in: bytes to transfer */
	uint64_t offset;        /* in: byte offset in BO */
	uint64_t user_ptr;      /* in: user buffer address */
};

struct darwin_mali_submit {
	uint64_t cmds_ptr;      /* in: user pointer to 64-bit CSF instructions */
	uint32_t cmds_bytes;    /* in: multiple of 8, <= 8192 */
	uint32_t timeout_ms;    /* in: 0 -> default 1000 ms */
	uint32_t sync_handle;   /* in: optional BO handle to poll (0 = none) */
	uint32_t sync_offset;   /* in: 4-byte aligned offset inside sync_handle */
	uint32_t sync_value;    /* in: expected 32-bit value at sync address */
	uint32_t elapsed_us;    /* out */
	uint64_t extract;       /* out: ringbuf extract after wait */
	uint64_t target_insert; /* out: ringbuf insert written for this submit */
	uint32_t cs_fault;      /* out */
	uint32_t cs_fatal;      /* out */
	uint32_t as1_fault;     /* out */
	uint32_t mmu_rawstat;   /* out */
};

struct darwin_mali_bo_surface {
	uint32_t surface_id;    /* in: IOSurfaceID (MiniIOSurface sid) */
	uint32_t flags;         /* in: DARWIN_MALI_BO_WR etc. */
	uint32_t handle;        /* out: opaque BO handle (> 0) */
	uint32_t width;         /* out */
	uint32_t height;        /* out */
	uint32_t bytes_per_row; /* out */
	uint32_t pixel_format;  /* out */
	uint32_t pad;
	uint64_t size;          /* out: mapped bytes (page-rounded) */
	uint64_t gpu_va;        /* out: mapped GPU VA in AS1 */
};

struct darwin_mali_bo_sync {
	uint32_t handle;        /* in */
	uint32_t op;            /* in: DARWIN_MALI_SYNC_CLEAN | DARWIN_MALI_SYNC_INV */
	uint64_t offset;        /* in: byte offset in BO */
	uint64_t size;          /* in: bytes (0 -> whole BO) */
};

struct darwin_mali_status {
	uint32_t ep_cur;        /* out */
	uint32_t ep_req;        /* out */
	uint32_t csg_state;     /* out */
	uint32_t cs_fault;      /* out */
	uint32_t cs_fatal;      /* out */
	uint32_t as1_fault;     /* out */
	uint32_t mmu_rawstat;   /* out */
	uint32_t shader_ready;  /* out */
	uint64_t ring_insert;   /* out */
	uint64_t ring_extract;  /* out */
	uint64_t as1_fault_addr;/* out */
	uint32_t bo_count;      /* out */
	uint32_t pad;
};

#define DARWIN_MALI_IOC_QUERY_CAPS       _IOR('M', 1, struct darwin_mali_caps)
#define DARWIN_MALI_IOC_BO_ALLOC         _IOWR('M', 2, struct darwin_mali_bo_alloc)
#define DARWIN_MALI_IOC_BO_FREE          _IOW('M', 3, struct darwin_mali_bo_free)
#define DARWIN_MALI_IOC_BO_WRITE         _IOW('M', 4, struct darwin_mali_bo_rw)
#define DARWIN_MALI_IOC_BO_READ          _IOWR('M', 5, struct darwin_mali_bo_rw)
#define DARWIN_MALI_IOC_SUBMIT           _IOWR('M', 6, struct darwin_mali_submit)
#define DARWIN_MALI_IOC_BO_IMPORT_SURF   _IOWR('M', 7, struct darwin_mali_bo_surface)
#define DARWIN_MALI_IOC_BO_SYNC          _IOW('M', 8, struct darwin_mali_bo_sync)
#define DARWIN_MALI_IOC_RESET_CSG        _IOWR('M', 9, struct darwin_mali_status)
#define DARWIN_MALI_IOC_STATUS           _IOR('M', 10, struct darwin_mali_status)

#endif /* _UAPI_BOARD_MALI_H_ */
