/*
 * MediaTek MT6899 Mali-G720 MC8 (0x13000000, GPU_ID 0xc8700010, CSF v3.6) driver
 * combining MT6899's GPUEB IPI power/reset/FW bring-up with hackios-lynx-27.2's
 * Panthor-CSF kernel backend (multi-VM, outer-shareable PTE_SH_OS, CMD_FLUSH_L2_LSC,
 * kernel-managed growing TILER_HEAP, CSG slot/group/queue scheduler, single HEAP_SET).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _DARWIN_MALI_MT6899_H
#define _DARWIN_MALI_MT6899_H

#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "board.h"
#include "firmware.h"
#include "kernel.h"
#include "log.h"
#include "time.h"

extern vm_offset_t phystokv(uint64_t pa);
extern void klee_gpu_start(void);

/* MT6899 Mali-G720 + GPUEB addresses */
#define MALI_PHYS               0x13000000ULL
#define MALI_SIZE               0x100000u
#define GPUEB_GPR_PHYS          0x13c4fd1cULL
#define GPUEB_MBOX_CTL_PHYS     0x13c62000ULL
#define GPUEB_MBOX_MEM_PHYS     0x13c4fd80ULL

/* Panthor register offsets */
#define M_GPU_ID                0x000u
#define M_L2_FEATURES           0x004u
#define M_MMU_FEATURES          0x014u
#define M_CSF_ID                0x01cu
#define M_GPU_INT_RAWSTAT       0x020u
#define M_GPU_INT_CLEAR         0x024u
#define M_GPU_INT_MASK          0x028u
#define M_GPU_CMD               0x030u
#define M_GPU_STATUS            0x034u
#define M_GPU_FAULT_STATUS      0x03cu
#define M_GPU_FAULT_ADDR_LO     0x040u
#define M_GPU_FAULT_ADDR_HI     0x044u
#define M_SHADER_PRESENT_LO     0x100u
#define M_SHADER_PRESENT_HI     0x104u
#define M_TILER_PRESENT_LO      0x110u
#define M_L2_PRESENT_LO         0x120u
#define M_SHADER_READY_LO       0x140u
#define M_TILER_READY_LO        0x150u
#define M_L2_READY_LO           0x160u
#define M_SHADER_PWRON_LO       0x180u
#define M_TILER_PWRON_LO        0x190u
#define M_L2_PWRON_LO           0x1a0u
#define M_COHERENCY_FEATURES    0x300u
#define M_COHERENCY_PROTOCOL    0x304u
#define M_MCU_CONTROL           0x700u
#define M_MCU_STATUS            0x704u
#define M_JOB_INT_RAWSTAT       0x1000u
#define M_JOB_INT_CLEAR         0x1004u
#define M_JOB_INT_MASK          0x1008u
#define M_MMU_INT_RAWSTAT       0x2000u
#define M_MMU_INT_CLEAR         0x2004u
#define M_MMU_INT_MASK          0x2008u
#define M_AS0                   0x2400u
#define M_AS_TRANSTAB           0x00u
#define M_AS_MEMATTR            0x08u
#define M_AS_LOCKADDR           0x10u
#define M_AS_COMMAND            0x18u
#define M_AS_FAULTSTATUS        0x1cu
#define M_AS_FAULTADDRESS       0x20u
#define M_AS_STATUS             0x28u
#define M_AS_TRANSCFG           0x30u
#define M_CSF_DOORBELL(i)       (0x80000u + ((uint32_t)(i) * 0x10000u))

/* Commands & IRQ bits (from hackios-lynx-27.2/drivers/board/lynx_mali.c) */
#define M_GPU_SOFT_RESET        0x101u
#define M_CMD_FLUSH_L2_LSC      0x23304u
#define M_IRQ_RESET_COMPLETED   (1u << 8)
#define M_IRQ_CLEAN_CACHES_DONE (1u << 17)
#define M_JOB_INT_GLOBAL_IF     (1u << 31)
#define M_COH_NONE              31u
#define M_AS_CMD_UPDATE         1u
#define M_AS_CMD_LOCK           2u
#define M_AS_CMD_UNLOCK         3u
#define M_AS_STATUS_ACTIVE      1u
#define M_MCU_CTL_DISABLE       0u
#define M_MCU_CTL_AUTO          2u
#define M_MCU_ENABLED           1u

/* Exact Lynx MMU page attributes (PTE_SH_OS = outer shareable!) */
#define M_GPU_PAGE              4096u
#define M_MEMATTR_TABLE         0x00084c8d888d8f88ULL
#define M_ATTR_CACHED           0ULL
#define M_ATTR_NON_CACHEABLE    5ULL
#define M_ATTR_SHARED           6ULL
#define M_TRANSCFG_VALUE        (6ULL | (2ULL << 24) | (1ULL << 30))
#define M_TRANSCFG_UNMAPPED     1ULL
#define M_PTE_VALID             3ULL
#define M_PTE_AF                (1ULL << 10)
#define M_PTE_RW                (1ULL << 6)
#define M_PTE_RO                (3ULL << 6)
#define M_PTE_NX                (1ULL << 54)
#define M_PTE_SH_OS             (2ULL << 8)
#define M_PTE_ADDR              0x000000fffffff000ULL

/* CSF firmware header flags */
#define M_FW_MAGIC              0xc3f13a6eu
#define M_FW_WR                 (1u << 1)
#define M_FW_EX                 (1u << 2)
#define M_FW_CACHE(f)           (((f) >> 3) & 3u)
#define M_FW_PROT               (1u << 5)
#define M_FW_SHARED             (1u << 30)

/* CSF global / group / stream interface offsets */
#define M_GLB_INPUT_VA_W        2u
#define M_GLB_OUTPUT_VA_W       3u
#define M_GLB_GROUP_NUM_W       4u
#define M_GLB_GROUP_STRIDE_W    5u
#define M_GROUP_CONTROL_0       0x1000u
#define M_GLB_DB_REQ            0x08u
#define M_GLB_DB_ACK            0x08u
#define M_GLB_PROGRESS_TIMER    0x10u   /* (lynx GLB_PROGRESS_TIMER) */
#define M_GLB_PWROFF_TIMER      0x14u   /* (lynx GLB_PWROFF_TIMER) */
#define M_GLB_ALLOC_EN_LO       0x18u   /* (lynx GLB_ALLOC_EN_LO) */
#define M_GLB_ALLOC_EN_HI       0x1cu   /* (lynx GLB_ALLOC_EN_HI) */
#define M_GLB_REQ_CFG_PROGRESS_TIMER (1u << 1)
#define M_GLB_REQ_CFG_ALLOC_EN  (1u << 2)
#define M_GLB_REQ_CFG_PWROFF_TIMER (1u << 3)
#define M_GLB_REQ_PING          (1u << 8)
#define M_GROUP_INPUT_VA        0x04u
#define M_GROUP_OUTPUT_VA       0x08u
#define M_GROUP_SUSPEND_SIZE    0x0cu
#define M_GROUP_STREAM_NUM      0x14u
#define M_GROUP_STREAM_STRIDE   0x18u
#define M_STREAM_CONTROL_0      0x40u
#define M_CSG_REQ               0x00u
#define M_CSG_ACK               0x00u
#define M_CSG_ACK_IRQ_MASK      0x04u
#define M_CSG_DB_REQ            0x08u
#define M_CSG_DB_ACK            0x08u
#define M_CSG_IRQ_REQ           0x0cu
#define M_CSG_IRQ_ACK           0x0cu
#define M_CSG_ALLOW_COMPUTE_LO  0x20u
#define M_CSG_ALLOW_COMPUTE_HI  0x24u
#define M_CSG_ALLOW_FRAGMENT_LO 0x28u
#define M_CSG_ALLOW_FRAGMENT_HI 0x2cu
#define M_CSG_ALLOW_OTHER       0x30u
#define M_CSG_EP_REQ_LO         0x34u
#define M_CSG_EP_REQ_HI         0x38u
#define M_CSG_SUSPEND_BUF_LO    0x40u
#define M_CSG_SUSPEND_BUF_HI    0x44u
#define M_CSG_CONFIG            0x50u
#define M_CSG_REQ_EP_CFG        (1u << 4)
#define M_CSG_REQ_IDLE          (1u << 29)
#define M_CSG_STATE_START       1u
#define M_STREAM_FEATURES       0x00u
#define M_STREAM_INPUT_VA       0x04u
#define M_STREAM_OUTPUT_VA      0x08u
#define M_CS_REQ                0x00u
#define M_CS_ACK                0x00u
#define M_CS_CONFIG             0x04u
#define M_CS_ACK_IRQ_MASK       0x0cu
#define M_CS_BASE_LO            0x10u
#define M_CS_BASE_HI            0x14u
#define M_CS_SIZE               0x18u
#define M_CS_HEAP_START         0x20u
#define M_CS_HEAP_END           0x28u
#define M_CS_USER_INPUT_LO      0x30u
#define M_CS_USER_INPUT_HI      0x34u
#define M_CS_USER_OUTPUT_LO     0x38u
#define M_CS_USER_OUTPUT_HI     0x3cu
#define M_CS_FAULT              0x80u
#define M_CS_FATAL              0x84u
#define M_CS_HEAP_ADDRESS       0xd0u
#define M_CS_STATE_START        1u
#define M_CS_REQ_IDLE_BITS      ((1u << 8) | (1u << 10) | (1u << 12))
#define M_CS_TILER_OOM          (1u << 26)
#define M_CS_FAULT_BIT          (1u << 30)
#define M_CS_FATAL_BIT          (1u << 31)
#define M_CS_INSERT             0x00u
#define M_CS_ACTIVE             0x08u

/* Lynx multi-VM / slot / queue / heap capacities */
#define M_MAX_VMS               48u
#define M_MAX_GROUPS            48u
#define M_MAX_QUEUES            4u
#define M_MAX_HEAPS             48u
#define M_MAX_HEAP_CHUNKS       64u
#define M_HEAP_INITIAL_BYTES    (64u << 20)
#define M_CSG_SLOTS             8u
#define M_AS_SLOTS              8u
#define M_LOST_RANGES           16u
#define M_KVM_BASE              0x0000100000000000ULL
#define M_MCU_POOL_SIZE         0x000c0000u

/* Exported to KleeGPU.cpp */
int mali_irq_event = 0;

static vm_offset_t ml_regs;
static uint32_t ml_shared_va_gpu, ml_shared_size;
static vm_offset_t ml_shared_kva;
static uint32_t *ml_glb_ctl;
static volatile uint32_t *ml_glb_in, *ml_glb_out;
static uint32_t ml_mcu_base, ml_mcu_next;
static vm_offset_t ml_mcu_pool;
static uint64_t *ml_as0_root;
static uint64_t *ml_table_pool_va;
static vm_size_t ml_table_left;
static uint64_t *ml_table_free;
static bool ml_kept;
static bool ml_hctl;                    /* mali_hctl=1: the host powers the shader cores on and keeps them on */
static uint64_t ml_flush_stamp;
static uint64_t ml_gpu_bytes;
static uint32_t ml_shader_present, ml_tiler_present;
static uint32_t ml_va_bits = 48;

static struct { uint64_t va; vm_size_t size; vm_offset_t kva; } ml_regions[24];
static unsigned ml_region_count;

struct ml_vm {
	bool used, flush_pending;
	unsigned as;
	uint64_t *root, kernel_next, flushed, last_used;
};
struct ml_lost { uint64_t after, upto; };
struct ml_queue {
	vm_offset_t ring;
	uint64_t ring_va, insert, submitted, seen, seqno_va;
	uint32_t ring_size;
	volatile uint64_t *seqno;
	volatile uint32_t *user_in, *user_out;
	struct ml_lost lost[M_LOST_RANGES];
	unsigned lost_next;
};
struct ml_group {
	bool used;
	int slot;
	unsigned vm, queues, restarts;
	uint8_t priority;
	uint64_t last_used;
	struct ml_queue q[M_MAX_QUEUES];
};
struct ml_slot {
	bool made;
	uint32_t suspend_va, user_va[M_MAX_QUEUES];
	vm_offset_t user[M_MAX_QUEUES];
};
struct ml_heap {
	bool used, told;
	unsigned vm, chunks, max_chunks, at_most;
	uint32_t chunk_size;
	uint64_t ctx_va, chunk_va[M_MAX_HEAP_CHUNKS];
	vm_offset_t ctx, chunk[M_MAX_HEAP_CHUNKS];
};

static struct ml_vm ml_vms[M_MAX_VMS];
static unsigned ml_as_vm[M_AS_SLOTS];
static struct ml_group ml_groups[M_MAX_GROUPS];
static struct ml_slot ml_slots[M_CSG_SLOTS];
static unsigned ml_slot_group[M_CSG_SLOTS];
static bool ml_slot_idle[M_CSG_SLOTS];
static struct ml_heap ml_heaps[M_MAX_HEAPS];

static char g_mali_log[16384];
static uint32_t g_mali_log_len;

static void __printflike(1, 2)
ml_say(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0) {
		uint32_t cp = ((uint32_t)n >= sizeof(buf)) ? ((uint32_t)sizeof(buf) - 1u) : (uint32_t)n;
		loader_log_line(buf);
		if (ml_get_interrupts_enabled()) {
			printf("%s", buf);
		}
		if (g_mali_log_len + cp + 1u < sizeof(g_mali_log)) {
			memcpy(g_mali_log + g_mali_log_len, buf, cp);
			g_mali_log_len += cp;
			g_mali_log[g_mali_log_len] = '\0';
		}
	}
}

/* Milliseconds since boot, for the submit/done timeline in the log. */
static uint64_t
ml_now_ms(void)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static inline uint32_t ml_rd(uint32_t off) { return *(volatile uint32_t *)(ml_regs + off); }
static inline uint64_t ml_rd64(uint32_t off) { return (uint64_t)ml_rd(off) | ((uint64_t)ml_rd(off + 4u) << 32); }
static inline void ml_wr(uint32_t off, uint32_t v) { *(volatile uint32_t *)(ml_regs + off) = v; __asm__ volatile("dsb sy" ::: "memory"); }
static inline void ml_wr64(uint32_t off, uint64_t v) { ml_wr(off, (uint32_t)v); ml_wr(off + 4u, (uint32_t)(v >> 32)); }

static void
ml_to_gpu(const volatile void *p, size_t len)
{
	vm_offset_t s = (vm_offset_t)p & ~(vm_offset_t)63;
	vm_offset_t e = ((vm_offset_t)p + len + 63) & ~(vm_offset_t)63;
	__asm__ volatile("dsb sy" ::: "memory");
	FlushPoC_DcacheRegion(s, (size_t)(e - s));
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
ml_from_gpu(const volatile void *p, size_t len)
{
	vm_offset_t s = (vm_offset_t)p & ~(vm_offset_t)63;
	vm_offset_t e = ((vm_offset_t)p + len + 63) & ~(vm_offset_t)63;
	__asm__ volatile("dsb sy" ::: "memory");
	FlushPoC_DcacheRegion(s, (size_t)(e - s));
	__asm__ volatile("dsb sy" ::: "memory");
}

static bool
ml_wait_for(uint32_t off, uint32_t mask, uint32_t want, unsigned max_us)
{
	for (unsigned t = 0; t < max_us; t += 10) {
		if ((ml_rd(off) & mask) == want) return true;
		delay_for_interval(10, NSEC_PER_USEC);
	}
	return (ml_rd(off) & mask) == want;
}

static void
ml_ring_db(unsigned n)
{
	__asm__ volatile("dsb sy" ::: "memory");
	*(volatile uint32_t *)(ml_regs + M_CSF_DOORBELL(n)) = 1u;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
ml_flush_gpu(void)
{
	ml_wr(M_GPU_INT_CLEAR, M_IRQ_CLEAN_CACHES_DONE);
	ml_wr(M_GPU_CMD, M_CMD_FLUSH_L2_LSC);
	(void)ml_wait_for(M_GPU_INT_RAWSTAT, M_IRQ_CLEAN_CACHES_DONE, M_IRQ_CLEAN_CACHES_DONE, 100000);
	ml_wr(M_GPU_INT_CLEAR, M_IRQ_CLEAN_CACHES_DONE);
}

static vm_offset_t
ml_gpu_mem(vm_size_t size)
{
	vm_offset_t va = 0;
	if (kmem_alloc(kernel_map, &va, round_page(size), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return 0;
	}
	os_atomic_add(&ml_gpu_bytes, (uint64_t)round_page(size), relaxed);
	return va;
}

static uint64_t *
ml_new_table(void)
{
	uint64_t *t;
	if (ml_table_free != NULL) {
		t = ml_table_free;
		ml_table_free = (uint64_t *)(uintptr_t)t[0];
		bzero(t, M_GPU_PAGE);
		return t;
	}
	if (ml_table_left < M_GPU_PAGE) {
		vm_offset_t p = ml_gpu_mem(PAGE_SIZE);
		if (p == 0) return NULL;
		ml_table_pool_va = (uint64_t *)p;
		ml_table_left = PAGE_SIZE;
	}
	t = ml_table_pool_va;
	ml_table_pool_va += M_GPU_PAGE / 8u;
	ml_table_left -= M_GPU_PAGE;
	return t;
}

static void
ml_free_tables(uint64_t *tbl, int level)
{
	if (tbl == NULL) return;
	if (level < 3) {
		for (unsigned i = 0; i < 512; i++) {
			if ((tbl[i] & 3ULL) != 0) {
				ml_free_tables((uint64_t *)phystokv(tbl[i] & M_PTE_ADDR), level + 1);
			}
		}
	}
	tbl[0] = (uint64_t)(uintptr_t)ml_table_free;
	ml_table_free = tbl;
}

static bool
ml_map_page_in(uint64_t *root, uint64_t va, uint64_t phys, uint64_t attr)
{
	uint64_t *tbl = root;
	for (int level = 0; level < 3; level++) {
		uint64_t *ent = &tbl[(va >> (39 - 9 * level)) & 511];
		if ((*ent & 3ULL) == 0) {
			uint64_t *next = ml_new_table();
			if (next == NULL) return false;
			ml_to_gpu(next, M_GPU_PAGE);
			*ent = (kvtophys((vm_offset_t)next) & M_PTE_ADDR) | M_PTE_VALID;
			ml_to_gpu(ent, 8);
		}
		tbl = (uint64_t *)phystokv(*ent & M_PTE_ADDR);
	}
	uint64_t *leaf = &tbl[(va >> 12) & 511];
	*leaf = (phys & M_PTE_ADDR) | attr | M_PTE_SH_OS | M_PTE_AF | M_PTE_VALID;
	ml_to_gpu(leaf, 8);
	return true;
}

static void
ml_unmap_page_in(uint64_t *root, uint64_t va)
{
	uint64_t *tbl = root;
	for (int level = 0; level < 3; level++) {
		uint64_t ent = tbl[(va >> (39 - 9 * level)) & 511];
		if ((ent & 3ULL) == 0) return;
		tbl = (uint64_t *)phystokv(ent & M_PTE_ADDR);
	}
	uint64_t *leaf = &tbl[(va >> 12) & 511];
	*leaf = 0;
	ml_to_gpu(leaf, 8);
}

static uint64_t
ml_transcfg_val(void)
{
	return M_TRANSCFG_VALUE | ((uint64_t)(55u - ml_va_bits) << 6);
}

static void
ml_as_program(unsigned as, uint64_t *root)
{
	uint32_t base = M_AS0 + as * 0x40u;
	ml_flush_gpu();
	(void)ml_wait_for(base + M_AS_STATUS, M_AS_STATUS_ACTIVE, 0, 100000);
	ml_wr64(base + M_AS_TRANSCFG, ml_transcfg_val());
	ml_wr64(base + M_AS_TRANSTAB, kvtophys((vm_offset_t)root));
	ml_wr64(base + M_AS_MEMATTR, M_MEMATTR_TABLE);
	ml_wr(base + M_AS_COMMAND, M_AS_CMD_UPDATE);
	(void)ml_wait_for(base + M_AS_STATUS, M_AS_STATUS_ACTIVE, 0, 100000);
	ml_wr64(base + M_AS_LOCKADDR, 47ULL);
	ml_wr(base + M_AS_COMMAND, M_AS_CMD_LOCK);
	(void)ml_wait_for(base + M_AS_STATUS, M_AS_STATUS_ACTIVE, 0, 100000);
	ml_flush_gpu();
	ml_wr(base + M_AS_COMMAND, M_AS_CMD_UNLOCK);
	(void)ml_wait_for(base + M_AS_STATUS, M_AS_STATUS_ACTIVE, 0, 100000);
}

static void
ml_as_off(unsigned as)
{
	uint32_t base = M_AS0 + as * 0x40u;
	(void)ml_wait_for(base + M_AS_STATUS, M_AS_STATUS_ACTIVE, 0, 100000);
	ml_wr64(base + M_AS_LOCKADDR, 47ULL);
	ml_wr(base + M_AS_COMMAND, M_AS_CMD_LOCK);
	(void)ml_wait_for(base + M_AS_STATUS, M_AS_STATUS_ACTIVE, 0, 100000);
	ml_flush_gpu();
	ml_wr64(base + M_AS_TRANSTAB, 0);
	ml_wr64(base + M_AS_MEMATTR, 0);
	ml_wr64(base + M_AS_TRANSCFG, M_TRANSCFG_UNMAPPED);
	ml_wr(base + M_AS_COMMAND, M_AS_CMD_UPDATE);
	(void)ml_wait_for(base + M_AS_STATUS, M_AS_STATUS_ACTIVE, 0, 100000);
	ml_wr(base + M_AS_COMMAND, M_AS_CMD_UNLOCK);
	(void)ml_wait_for(base + M_AS_STATUS, M_AS_STATUS_ACTIVE, 0, 100000);
}

static void
ml_as_update(unsigned vm)
{
	if (vm == 0) {
		ml_as_program(0, ml_as0_root);
	} else if (vm < M_MAX_VMS && ml_vms[vm].as != 0) {
		ml_as_program(ml_vms[vm].as, ml_vms[vm].root);
		ml_vms[vm].flushed = ++ml_flush_stamp;
	}
}

static void
ml_remember(uint64_t va, vm_size_t size, vm_offset_t kva)
{
	if (ml_region_count < 24) {
		ml_regions[ml_region_count].va = va;
		ml_regions[ml_region_count].size = size;
		ml_regions[ml_region_count].kva = kva;
		ml_region_count++;
	}
}

static void *
ml_kaddr(uint64_t va)
{
	for (unsigned i = 0; i < ml_region_count; i++) {
		if (va >= ml_regions[i].va && va - ml_regions[i].va < ml_regions[i].size) {
			return (void *)(ml_regions[i].kva + (va - ml_regions[i].va));
		}
	}
	return NULL;
}

/* waits for the output word's bits under mask to equal the input word's: the firmware has done what was asked.
 * 1 ms polling, as lynx's acked() (and panthor's firmware ack wait): the global requests are given 100 ms
 * (lynx global_setup), the group/stream handshakes 200 ms (lynx group_start). */
static bool
ml_acked(volatile uint32_t *in, volatile uint32_t *out, uint32_t mask, unsigned max_ms)
{
	for (unsigned t = 0; t <= max_ms; t++) {
		ml_from_gpu(out, 4);
		if ((*out & mask) == (*in & mask)) return true;
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	return false;
}

static void
ml_group_blocks(unsigned s, volatile uint32_t **in, volatile uint32_t **out, uint32_t **gc_out)
{
	uint32_t *gc = ml_glb_ctl + (M_GROUP_CONTROL_0 + s * ml_glb_ctl[M_GLB_GROUP_STRIDE_W]) / 4u;
	*gc_out = gc;
	*in = (volatile uint32_t *)ml_kaddr(gc[M_GROUP_INPUT_VA / 4u]);
	*out = (volatile uint32_t *)ml_kaddr(gc[M_GROUP_OUTPUT_VA / 4u]);
}

static void
ml_stream_blocks(uint32_t *gc, unsigned q, volatile uint32_t **in, volatile uint32_t **out)
{
	uint32_t *sc = gc + (M_STREAM_CONTROL_0 + q * gc[M_GROUP_STREAM_STRIDE / 4u]) / 4u;
	*in = (volatile uint32_t *)ml_kaddr(sc[M_STREAM_INPUT_VA / 4u]);
	*out = (volatile uint32_t *)ml_kaddr(sc[M_STREAM_OUTPUT_VA / 4u]);
}

/* ---- Lynx exported API (called by KleeGPU.cpp) ---- */

bool mt6899_mali_ready(void) { return ml_kept && ml_rd(M_MCU_STATUS) == M_MCU_ENABLED; }
uint64_t mt6899_mali_kernel_bytes(void) { return os_atomic_load(&ml_gpu_bytes, relaxed); }

int mt6899_mali_vm_new(void)
{
	for (unsigned i = 1; i < M_MAX_VMS; i++) {
		if (!ml_vms[i].used) {
			ml_vms[i].root = ml_new_table();
			if (ml_vms[i].root == NULL) return -1;
			ml_to_gpu(ml_vms[i].root, M_GPU_PAGE);
			ml_vms[i].used = true;
			ml_vms[i].kernel_next = M_KVM_BASE;
			ml_vms[i].as = 0;
			ml_vms[i].flush_pending = false;
			ml_vms[i].flushed = ++ml_flush_stamp;
			ml_vms[i].last_used = mach_absolute_time();
			return (int)i;
		}
	}
	return -1;
}

void mt6899_mali_vm_free(int vm)
{
	if (vm > 0 && vm < (int)M_MAX_VMS && ml_vms[vm].used) {
		if (ml_vms[vm].as != 0) {
			ml_as_off(ml_vms[vm].as);
			ml_as_vm[ml_vms[vm].as] = 0;
			ml_vms[vm].as = 0;
		}
		ml_vms[vm].used = false;
		ml_free_tables(ml_vms[vm].root, 0);
		ml_vms[vm].root = NULL;
	}
}

bool mt6899_mali_vm_map(int vm, uint64_t va, uint64_t phys, uint32_t flags)
{
	uint64_t attr = (flags & 1u) ? M_PTE_RO : M_PTE_RW;
	if (vm <= 0 || vm >= (int)M_MAX_VMS || !ml_vms[vm].used || (va & (M_GPU_PAGE - 1)) || va >= M_KVM_BASE) {
		return false;
	}
	if (flags & 2u) attr |= M_PTE_NX;
	attr |= (uint64_t)((flags & 4u) ? M_ATTR_NON_CACHEABLE : M_ATTR_CACHED) << 2;
	return ml_map_page_in(ml_vms[vm].root, va, phys, attr);
}

void mt6899_mali_vm_unmap(int vm, uint64_t va, uint64_t size)
{
	if (vm <= 0 || vm >= (int)M_MAX_VMS || !ml_vms[vm].used) return;
	for (uint64_t off = 0; off < size; off += M_GPU_PAGE) {
		ml_unmap_page_in(ml_vms[vm].root, va + off);
	}
}

void mt6899_mali_vm_flush(int vm)
{
	if (vm > 0 && vm < (int)M_MAX_VMS && ml_vms[vm].used) {
		ml_as_update((unsigned)vm);
		ml_vms[vm].flush_pending = false;
	}
}

int mt6899_mali_vm_unflushed(int vm, uint64_t *stamp_now)
{
	if (vm <= 0 || vm >= (int)M_MAX_VMS || !ml_vms[vm].used) return 0;
	*stamp_now = ml_vms[vm].flushed;
	return ml_vms[vm].as != 0 && ml_vms[vm].flush_pending;
}

int mt6899_mali_vm_stale(int vm, uint64_t stamp)
{
	return vm > 0 && vm < (int)M_MAX_VMS && ml_vms[vm].used && ml_vms[vm].as != 0 && ml_vms[vm].flushed == stamp;
}

void mt6899_mali_vm_flush_later(int vm)
{
	if (vm > 0 && vm < (int)M_MAX_VMS && ml_vms[vm].used) ml_vms[vm].flush_pending = true;
}

static vm_offset_t
ml_vm_kregion(unsigned vm, vm_size_t size, uint64_t *va, bool exec)
{
	vm_offset_t mem = ml_gpu_mem(size);
	if (mem == 0) return 0;
	ml_to_gpu((void *)mem, round_page(size));
	*va = ml_vms[vm].kernel_next;
	for (vm_size_t off = 0; off < size; off += M_GPU_PAGE) {
		if (!ml_map_page_in(ml_vms[vm].root, *va + off, kvtophys(mem + off),
		    (exec ? M_PTE_RO : (M_PTE_RW | M_PTE_NX)) | (M_ATTR_CACHED << 2))) {
			return 0;
		}
	}
	ml_vms[vm].kernel_next += round_page(size) + PAGE_SIZE;
	return mem;
}

static void
ml_vm_kfree(unsigned vm, uint64_t va, vm_offset_t mem, vm_size_t size)
{
	if (mem == 0) return;
	if (ml_vms[vm].used) {
		for (vm_size_t off = 0; off < size; off += M_GPU_PAGE) {
			ml_unmap_page_in(ml_vms[vm].root, va + off);
		}
		ml_as_update(vm);
	}
	kmem_free(kernel_map, mem, round_page(size));
	os_atomic_sub(&ml_gpu_bytes, (uint64_t)round_page(size), relaxed);
}

void mt6899_mali_heap_free(int h)
{
	if (h < 0 || h >= (int)M_MAX_HEAPS || !ml_heaps[h].used) return;
	for (unsigned i = 0; i < ml_heaps[h].chunks; i++) {
		ml_vm_kfree(ml_heaps[h].vm, ml_heaps[h].chunk_va[i], ml_heaps[h].chunk[i], ml_heaps[h].chunk_size);
	}
	ml_vm_kfree(ml_heaps[h].vm, ml_heaps[h].ctx_va, ml_heaps[h].ctx, M_GPU_PAGE);
	bzero(&ml_heaps[h], sizeof(ml_heaps[h]));
}

int mt6899_mali_heap_new(int vm, uint32_t chunk_size, uint32_t initial, uint32_t max_chunks, uint32_t in_flight,
    uint64_t *ctx_va, uint64_t *first_chunk_va)
{
	int h;
	if (vm <= 0 || vm >= (int)M_MAX_VMS || !ml_vms[vm].used || chunk_size < (128u << 10) ||
	    chunk_size > (8u << 20) || (chunk_size & (chunk_size - 1)) != 0 || initial == 0 ||
	    initial > max_chunks || in_flight == 0 || in_flight > 65535 || initial > M_MAX_HEAP_CHUNKS ||
	    (uint64_t)initial * chunk_size > M_HEAP_INITIAL_BYTES) {
		return -1;
	}
	for (h = 0; h < (int)M_MAX_HEAPS && ml_heaps[h].used; h++) {}
	if (h == (int)M_MAX_HEAPS) return -1;
	ml_heaps[h].used = true;
	ml_heaps[h].vm = (unsigned)vm;
	ml_heaps[h].chunk_size = chunk_size;
	ml_heaps[h].max_chunks = max_chunks < M_MAX_HEAP_CHUNKS ? max_chunks : M_MAX_HEAP_CHUNKS;
	ml_heaps[h].ctx = ml_vm_kregion((unsigned)vm, M_GPU_PAGE, &ml_heaps[h].ctx_va, false);
	if (ml_heaps[h].ctx == 0) { mt6899_mali_heap_free(h); return -1; }
	for (unsigned i = 0; i < initial; i++) {
		ml_vms[vm].kernel_next = (ml_vms[vm].kernel_next + chunk_size - 1) & ~(uint64_t)(chunk_size - 1);
		ml_heaps[h].chunk[i] = ml_vm_kregion((unsigned)vm, chunk_size, &ml_heaps[h].chunk_va[i], false);
		if (ml_heaps[h].chunk[i] == 0) { mt6899_mali_heap_free(h); return -1; }
		ml_heaps[h].chunks = i + 1;
		uint64_t *hdr = (uint64_t *)ml_heaps[h].chunk[i];
		hdr[0] = (i == 0) ? 0 : ((ml_heaps[h].chunk_va[i - 1] & ~0xfffULL) | (chunk_size >> 12));
		ml_to_gpu(hdr, 64);
	}
	ml_as_update((unsigned)vm);
	*ctx_va = ml_heaps[h].ctx_va;
	*first_chunk_va = ml_heaps[h].chunk_va[initial - 1];
	ml_say("mali: heap %d vm=%d ctx=%#llx %ux%uK first=%#llx\n",
	    h, vm, (unsigned long long)*ctx_va, initial, chunk_size >> 10, (unsigned long long)*first_chunk_va);
	return h;
}

static vm_offset_t
ml_mcu_region(vm_size_t size, uint32_t *va)
{
	size = round_page(size);
	if (ml_mcu_pool == 0 || ml_mcu_next + size > ml_mcu_base + M_MCU_POOL_SIZE) return 0;
	vm_offset_t mem = ml_mcu_pool + (ml_mcu_next - ml_mcu_base);
	bzero((void *)mem, size);
	ml_to_gpu((void *)mem, size);
	*va = ml_mcu_next;
	ml_mcu_next += (uint32_t)size;
	return mem;
}

static bool
ml_slot_make(unsigned s)
{
	volatile uint32_t *gin, *gout;
	uint32_t *gc;
	if (ml_slots[s].made) return true;
	ml_group_blocks(s, &gin, &gout, &gc);
	if (gin == NULL || gout == NULL || gc[M_GROUP_SUSPEND_SIZE / 4u] > 0x40000u ||
	    ml_mcu_region(gc[M_GROUP_SUSPEND_SIZE / 4u], &ml_slots[s].suspend_va) == 0) {
		return false;
	}
	for (unsigned q = 0; q < M_MAX_QUEUES; q++) {
		ml_slots[s].user[q] = ml_mcu_region(2 * M_GPU_PAGE, &ml_slots[s].user_va[q]);
		if (ml_slots[s].user[q] == 0) return false;
	}
	ml_slots[s].made = true;
	return true;
}

static bool
ml_slot_stop(unsigned s)
{
	volatile uint32_t *gin, *gout, *sin, *sout;
	uint32_t *gc;
	ml_group_blocks(s, &gin, &gout, &gc);
	/* Stop streams first (live-verified on MT6899 CSF v3.6 so TERMINATE completes in 1 ms). */
	for (unsigned q = 0; q < M_MAX_QUEUES && q < gc[M_GROUP_STREAM_NUM / 4u]; q++) {
		ml_stream_blocks(gc, q, &sin, &sout);
		if (sin != NULL) {
			sin[M_CS_REQ / 4u] = 0u;
			ml_to_gpu(sin, 64);
		}
	}
	ml_from_gpu(gout, 64);
	gin[M_CSG_REQ / 4u] = (gin[M_CSG_REQ / 4u] & ~7u);
	ml_to_gpu(gin, 64);
	ml_from_gpu(ml_glb_out, 64);
	ml_glb_in[M_GLB_DB_REQ / 4u] = (ml_glb_in[M_GLB_DB_REQ / 4u] & ~(1u << s)) |
	    ((ml_glb_out[M_GLB_DB_ACK / 4u] ^ (1u << s)) & (1u << s));
	ml_to_gpu(ml_glb_in, 64);
	ml_ring_db(0);
	return ml_acked(&gin[M_CSG_REQ / 4u], &gout[M_CSG_ACK / 4u], 7u, 200);
}

static bool
ml_slot_start(unsigned s, unsigned g)
{
	struct ml_group *grp = &ml_groups[g];
	volatile uint32_t *gin, *gout, *sin, *sout;
	uint32_t *gc;
	uint64_t shaders = ml_shader_present;
	unsigned compute = 0;

	/* Only mali_hctl=1 (the old way, lynx's hctl path): the host powers the shader cores & tiler on.
	 * Otherwise the firmware owns their power (CFG_PWROFF_TIMER, 10 ms idle by default, lynx global_setup):
	 * it turns them on for work and off after the idle time, and the host must not write PWRON itself. */
	if (ml_hctl) {
		ml_wr(M_SHADER_PWRON_LO, ml_shader_present);
		ml_wr(M_TILER_PWRON_LO, ml_tiler_present ? ml_tiler_present : 1u);
		unsigned pw = 0;
		for (; pw < 50; pw++) {
			if ((ml_rd(M_SHADER_READY_LO) & ml_shader_present) == ml_shader_present &&
			    (ml_rd(M_TILER_READY_LO) & 1u) != 0) {
				break;
			}
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		ml_say("mali: pwr %ums L2=%#x SH=%#x TL=%#x\n",
		    pw, ml_rd(M_L2_READY_LO), ml_rd(M_SHADER_READY_LO), ml_rd(M_TILER_READY_LO));
	}

	ml_group_blocks(s, &gin, &gout, &gc);
	if (gin == NULL || gout == NULL || grp->queues > gc[M_GROUP_STREAM_NUM / 4u]) return false;
	for (unsigned q = 0; q < grp->queues; q++) {
		struct ml_queue *mq = &grp->q[q];
		uint64_t *r = (uint64_t *)mq->ring;
		*mq->seqno = mq->submitted;
		ml_to_gpu(mq->seqno, 8);
		mq->seen = mq->submitted;
		bzero((void *)mq->ring, mq->ring_size);
		r[0] = 34ULL << 56 | 0xfULL; /* REQ_RESOURCE: compute, fragment, tiler, IDVS */
		for (unsigned h = 0; h < M_MAX_HEAPS; h++) {
			if (ml_heaps[h].used && ml_heaps[h].vm == grp->vm) {
				r[1] = 1ULL << 56 | (ml_heaps[h].ctx_va & 0xffffffffffffULL); /* MOVE48 r0 <- ctx */
				r[2] = 48ULL << 56;                                           /* HEAP_SET */
				break;
			}
		}
		mq->insert = 64;
		ml_to_gpu((void *)mq->ring, mq->ring_size);
		mq->user_in = (volatile uint32_t *)ml_slots[s].user[q];
		mq->user_out = (volatile uint32_t *)(ml_slots[s].user[q] + M_GPU_PAGE);
		bzero((void *)mq->user_in, M_GPU_PAGE);
		bzero((void *)mq->user_out, M_GPU_PAGE);
		mq->user_in[M_CS_INSERT / 4u] = (uint32_t)mq->insert;
		ml_to_gpu(mq->user_in, M_GPU_PAGE);
		ml_to_gpu(mq->user_out, M_GPU_PAGE);
		ml_stream_blocks(gc, q, &sin, &sout);
		if (sin == NULL || sout == NULL) return false;
		ml_from_gpu(sin, 128);
		ml_from_gpu(sout, 128);
		sin[M_CS_BASE_LO / 4u] = (uint32_t)mq->ring_va;
		sin[M_CS_BASE_HI / 4u] = (uint32_t)(mq->ring_va >> 32);
		sin[M_CS_SIZE / 4u] = mq->ring_size;
		sin[M_CS_USER_INPUT_LO / 4u] = ml_slots[s].user_va[q];
		sin[M_CS_USER_INPUT_HI / 4u] = 0;
		sin[M_CS_USER_OUTPUT_LO / 4u] = ml_slots[s].user_va[q] + M_GPU_PAGE;
		sin[M_CS_USER_OUTPUT_HI / 4u] = 0;
		sin[M_CS_CONFIG / 4u] = ((1u + s) << 8) | 1u;
		sin[M_CS_ACK_IRQ_MASK / 4u] = 0xffffffffu;
		sin[M_CS_REQ / 4u] = (sout[M_CS_ACK / 4u] & 0xc0000000u) | M_CS_REQ_IDLE_BITS | M_CS_STATE_START;
		ml_to_gpu(sin, 128);
	}
	for (uint64_t m = shaders; m; m &= m - 1) compute++;
	ml_from_gpu(gout, 64);
	uint32_t gack = gout[M_CSG_ACK / 4u];
	gin[M_CSG_DB_REQ / 4u] = gout[M_CSG_DB_ACK / 4u] ^ ((1u << grp->queues) - 1u);
	gin[M_CSG_ALLOW_COMPUTE_LO / 4u] = (uint32_t)shaders;
	gin[M_CSG_ALLOW_COMPUTE_HI / 4u] = 0;
	gin[M_CSG_ALLOW_FRAGMENT_LO / 4u] = (uint32_t)shaders;
	gin[M_CSG_ALLOW_FRAGMENT_HI / 4u] = 0;
	gin[M_CSG_ALLOW_OTHER / 4u] = ml_tiler_present ? ml_tiler_present : 1u;
	gin[M_CSG_EP_REQ_LO / 4u] = compute | (compute << 8) | (1u << 16) | ((uint32_t)(15u - s) << 28);
	gin[M_CSG_EP_REQ_HI / 4u] = 0;
	gin[M_CSG_CONFIG / 4u] = ml_vms[grp->vm].as;
	gin[M_CSG_SUSPEND_BUF_LO / 4u] = ml_slots[s].suspend_va;
	gin[M_CSG_SUSPEND_BUF_HI / 4u] = 0;
	gin[M_CSG_ACK_IRQ_MASK / 4u] = 0xffffffffu;
	gin[M_CSG_REQ / 4u] = (gack & ~(7u | M_CSG_REQ_EP_CFG)) | M_CSG_STATE_START | ((~gack) & M_CSG_REQ_EP_CFG);
	ml_to_gpu(gin, 128);
	ml_from_gpu(ml_glb_out, 64);
	ml_glb_in[M_GLB_DB_REQ / 4u] = (ml_glb_in[M_GLB_DB_REQ / 4u] & ~(1u << s)) |
	    ((ml_glb_out[M_GLB_DB_ACK / 4u] ^ (1u << s)) & (1u << s));
	ml_to_gpu(ml_glb_in, 64);
	ml_ring_db(0);
	ml_ring_db(1u + s);
	if (!ml_acked(&gin[M_CSG_REQ / 4u], &gout[M_CSG_ACK / 4u], 7u, 200)) {
		ml_say("mali: group %u did not start in slot %u (req=%#x ack=%#x)\n",
		    g, s, gin[M_CSG_REQ / 4u], gout[M_CSG_ACK / 4u]);
		return false;
	}
	ml_slot_idle[s] = false;
	ml_from_gpu(gout, 64);
	ml_say("mali: group %u started slot=%u as=%u ep=%#x/%#x\n",
	    g, s, ml_vms[grp->vm].as, gout[0x10 / 4u], gout[0x14 / 4u]);
	return true;
}

static bool
ml_group_idle(unsigned g)
{
	for (unsigned q = 0; q < ml_groups[g].queues; q++) {
		ml_from_gpu(ml_groups[g].q[q].seqno, 8);
		if (*ml_groups[g].q[q].seqno < ml_groups[g].q[q].submitted) return false;
	}
	return true;
}

static bool
ml_evict_one(unsigned keep, bool other_vm)
{
	int victim = -1;
	uint64_t oldest = ~0ULL;
	ml_flush_gpu();
	for (unsigned s = 0; s < M_CSG_SLOTS; s++) {
		if (ml_slot_group[s] == 0 || ml_slot_group[s] == 0xff) continue;
		unsigned v = ml_slot_group[s] - 1u;
		if (v == keep || (other_vm && ml_groups[v].vm == ml_groups[keep].vm) || !ml_group_idle(v)) continue;
		if (ml_groups[v].last_used < oldest) { oldest = ml_groups[v].last_used; victim = (int)s; }
	}
	if (victim < 0) return false;
	(void)ml_slot_stop((unsigned)victim);
	ml_groups[ml_slot_group[victim] - 1u].slot = -1;
	ml_slot_group[victim] = 0;
	return true;
}

static bool
ml_vm_bind(unsigned vm)
{
	unsigned as = 0;
	if (ml_vms[vm].as != 0) return true;
	for (unsigned a = 1; a < M_AS_SLOTS && as == 0; a++) {
		if (ml_as_vm[a] == 0) as = a;
	}
	if (as == 0) {
		uint64_t oldest = ~0ULL;
		for (unsigned a = 1; a < M_AS_SLOTS; a++) {
			unsigned v = ml_as_vm[a];
			bool working = false;
			for (unsigned g = 0; g < M_MAX_GROUPS && !working; g++) {
				working = ml_groups[g].used && ml_groups[g].vm == v && ml_groups[g].slot >= 0;
			}
			if (!working && ml_vms[v].last_used < oldest) { oldest = ml_vms[v].last_used; as = a; }
		}
		if (as == 0) return false;
		ml_as_off(as);
		ml_vms[ml_as_vm[as]].as = 0;
	}
	ml_as_vm[as] = vm;
	ml_vms[vm].as = as;
	ml_vms[vm].flush_pending = false;
	ml_as_program(as, ml_vms[vm].root);
	ml_vms[vm].flushed = ++ml_flush_stamp;
	return true;
}

static bool
ml_group_bind(unsigned g)
{
	struct ml_group *grp = &ml_groups[g];
	unsigned slots_there = ml_glb_ctl[M_GLB_GROUP_NUM_W] < M_CSG_SLOTS ? ml_glb_ctl[M_GLB_GROUP_NUM_W] : M_CSG_SLOTS;
	int s = -1;
	if (grp->slot >= 0) return true;
	while (!ml_vm_bind(grp->vm)) {
		if (!ml_evict_one(g, true)) return false;
	}
	for (;;) {
		for (unsigned i = 0; i < slots_there && s < 0; i++) {
			if (ml_slot_group[i] == 0) s = (int)i;
		}
		if (s >= 0) break;
		if (!ml_evict_one(g, false)) return false;
	}
	if (!ml_slot_make((unsigned)s) || !ml_slot_start((unsigned)s, g)) return false;
	ml_slot_group[s] = g + 1u;
	grp->slot = s;
	return true;
}

int mt6899_mali_group_new(int vm, unsigned int nqueues, const uint32_t *ring_sizes, uint8_t priority)
{
	unsigned g;
	if (vm <= 0 || vm >= (int)M_MAX_VMS || !ml_vms[vm].used || nqueues == 0 || nqueues > M_MAX_QUEUES) return -1;
	for (g = 0; g < M_MAX_GROUPS && ml_groups[g].used; g++) {}
	if (g == M_MAX_GROUPS) return -1;
	struct ml_group *grp = &ml_groups[g];
	bzero(grp, sizeof(*grp));
	grp->slot = -1;
	grp->vm = (unsigned)vm;
	for (unsigned q = 0; q < nqueues; q++) {
		struct ml_queue *mq = &grp->q[q];
		uint32_t sz = ring_sizes[q];
		if (sz < 0x1000u || sz > 0x100000u || (sz & (sz - 1u))) sz = 0;
		else {
			mq->ring = ml_vm_kregion((unsigned)vm, sz, &mq->ring_va, false);
			mq->seqno = (volatile uint64_t *)ml_vm_kregion((unsigned)vm, M_GPU_PAGE, &mq->seqno_va, false);
		}
		if (sz == 0 || mq->ring == 0 || mq->seqno == NULL) {
			for (unsigned k = 0; k <= q; k++) {
				ml_vm_kfree((unsigned)vm, grp->q[k].ring_va, grp->q[k].ring, grp->q[k].ring_size);
				ml_vm_kfree((unsigned)vm, grp->q[k].seqno_va, (vm_offset_t)grp->q[k].seqno, M_GPU_PAGE);
			}
			return -1;
		}
		mq->ring_size = sz;
		*mq->seqno = 0;
		ml_to_gpu(mq->seqno, 8);
	}
	ml_as_update((unsigned)vm);
	grp->used = true;
	grp->queues = nqueues;
	grp->priority = priority;
	grp->last_used = mach_absolute_time();
	ml_say("mali: group %u made vm=%d q=%u\n", g, vm, nqueues);
	return (int)g;
}

void mt6899_mali_group_free(int g)
{
	if (g < 0 || g >= (int)M_MAX_GROUPS || !ml_groups[g].used) return;
	struct ml_group *grp = &ml_groups[g];
	if (grp->slot >= 0) {
		(void)ml_slot_stop((unsigned)grp->slot);
		ml_slot_group[grp->slot] = 0;
		grp->slot = -1;
	}
	grp->used = false;
	for (unsigned q = 0; q < grp->queues; q++) {
		ml_vm_kfree(grp->vm, grp->q[q].ring_va, grp->q[q].ring, grp->q[q].ring_size);
		ml_vm_kfree(grp->vm, grp->q[q].seqno_va, (vm_offset_t)grp->q[q].seqno, M_GPU_PAGE);
	}
}

static uint64_t
ml_heap_grow(unsigned vm, uint64_t ctx_va)
{
	for (unsigned h = 0; h < M_MAX_HEAPS; h++) {
		if (!ml_heaps[h].used || ml_heaps[h].ctx_va != ctx_va || ml_heaps[h].vm != vm) continue;
		unsigned i = ml_heaps[h].chunks;
		uint32_t sz = ml_heaps[h].chunk_size;
		if (i >= ml_heaps[h].max_chunks) { ml_heaps[h].at_most++; return 0; }
		ml_vms[vm].kernel_next = (ml_vms[vm].kernel_next + sz - 1) & ~(uint64_t)(sz - 1);
		ml_heaps[h].chunk[i] = ml_vm_kregion(vm, sz, &ml_heaps[h].chunk_va[i], false);
		if (ml_heaps[h].chunk[i] == 0) return 0;
		*(uint64_t *)ml_heaps[h].chunk[i] = 0;
		ml_to_gpu((void *)ml_heaps[h].chunk[i], 64);
		ml_heaps[h].chunks = i + 1;
		ml_as_update(vm);
		return (ml_heaps[h].chunk_va[i] & ~0xfffULL) | (sz >> 12);
	}
	return 0;
}

static void
ml_group_restart(unsigned g)
{
	struct ml_group *grp = &ml_groups[g];
	if (grp->slot < 0) return;
	unsigned s = (unsigned)grp->slot;
	grp->restarts++;
	bool stopped = ml_slot_stop(s);
	ml_as_update(grp->vm);
	for (unsigned q = 0; q < grp->queues; q++) {
		struct ml_queue *mq = &grp->q[q];
		ml_from_gpu(mq->seqno, 8);
		if (*mq->seqno < mq->submitted) {
			mq->lost[mq->lost_next % M_LOST_RANGES].after = *mq->seqno;
			mq->lost[mq->lost_next % M_LOST_RANGES].upto = mq->submitted;
			mq->lost_next++;
		}
		if (!stopped) { *mq->seqno = mq->submitted; ml_to_gpu(mq->seqno, 8); mq->seen = mq->submitted; }
	}
	if (!stopped) { ml_slot_group[s] = 0xff; grp->slot = -1; return; }
	if (!ml_slot_start(s, g)) {
		ml_slot_group[s] = 0; grp->slot = -1;
		for (unsigned q = 0; q < grp->queues; q++) {
			*grp->q[q].seqno = grp->q[q].submitted;
			ml_to_gpu(grp->q[q].seqno, 8);
			grp->q[q].seen = grp->q[q].submitted;
		}
		return;
	}
	ml_wr(M_MMU_INT_CLEAR, 0xffffffffu);
	ml_say("mali: group %u restarted (#%u)\n", g, grp->restarts);
}

/*
 * What the page tables of `root' say about the faulting page: mapped or not (mapped but faulting points
 * at a stale TLB or the wrong AS; unmapped points at the client), and the nearest mapped pages either
 * side of it in its 2 MiB block, to name the allocation that was overrun.
 */
static void
ml_fault_window(uint64_t *root, uint64_t va, bool *mapped, uint64_t *below, uint64_t *above)
{
	uint64_t page = va & ~(uint64_t)(M_GPU_PAGE - 1), first, *tbl = root;

	*mapped = false;
	*below = 0;
	*above = 0;
	if (tbl == NULL) return;
	for (int level = 0; level < 3; level++) {
		uint64_t ent = tbl[(page >> (39 - 9 * level)) & 511];
		if ((ent & 3ULL) == 0) return;
		tbl = (uint64_t *)phystokv(ent & M_PTE_ADDR);
	}
	first = page & ~0x1fffffULL;
	for (uint64_t p = first; p < first + 0x200000ULL; p += M_GPU_PAGE) {
		if (!(tbl[(p >> 12) & 511] & M_PTE_VALID)) continue;
		if (p == page) *mapped = true;
		else if (p < page) *below = p;
		else if (*above == 0) *above = p;
	}
}

static void
ml_mmu_faults(void)
{
	uint32_t raw = ml_rd(M_MMU_INT_RAWSTAT);
	if (raw == 0) return;
	for (unsigned as = 1; as < M_AS_SLOTS; as++) {
		uint32_t bits = 1u << as;
		unsigned vm = ml_as_vm[as];
		if (vm == 0 || !ml_vms[vm].used || !(raw & bits)) continue;
		uint32_t base = M_AS0 + as * 0x40u;
		uint64_t far = ml_rd64(base + M_AS_FAULTADDRESS);
		bool mapped = false;
		uint64_t below = 0, above = 0;

		ml_say("mali: AS%u (vm=%u) page fault %#x @ %#llx\n",
		    as, vm, ml_rd(base + M_AS_FAULTSTATUS), (unsigned long long)far);
		ml_fault_window(ml_vms[vm].root, far, &mapped, &below, &above);
		ml_say("mali: AS%u fault page %s (mapped below=%#llx above=%#llx)\n",
		    as, mapped ? "is MAPPED: stale TLB or wrong AS" : "is not mapped: access past an allocation",
		    (unsigned long long)below, (unsigned long long)above);
		ml_wr(M_MMU_INT_CLEAR, bits);
		ml_as_off(as);
		bool any = false;
		for (unsigned g = 0; g < M_MAX_GROUPS; g++) {
			if (ml_groups[g].used && ml_groups[g].vm == vm && ml_groups[g].slot >= 0) {
				ml_group_restart(g); any = true;
			}
		}
		if (!any) ml_as_update(vm);
	}
}

static void
ml_tiler_oom(void)
{
	static volatile UInt32 busy;
	if (!OSCompareAndSwap(0, 1, &busy)) return;
	for (unsigned s = 0; s < M_CSG_SLOTS; s++) {
		if (ml_slot_group[s] == 0 || ml_slot_group[s] == 0xff) continue;
		unsigned g = ml_slot_group[s] - 1u;
		volatile uint32_t *gin, *gout, *sin, *sout;
		uint32_t *gc;
		bool rang = false;
		ml_group_blocks(s, &gin, &gout, &gc);
		for (unsigned q = 0; q < ml_groups[g].queues; q++) {
			ml_stream_blocks(gc, q, &sin, &sout);
			ml_from_gpu(sout, 256);
			uint32_t ev = sin[M_CS_REQ / 4u] ^ sout[M_CS_ACK / 4u];
			if (ev & M_CS_FATAL_BIT) {
				ml_say("mali: g%u q%u fatal %#x info=%#x%08x\n",
				    g, q, sout[M_CS_FATAL / 4u], sout[0x94 / 4u], sout[0x90 / 4u]);
				ml_group_restart(g);
				rang = false;
				break;
			}
			if (ev & M_CS_FAULT_BIT) {
				ml_say("mali: g%u q%u fault %#x info=%#x%08x\n",
				    g, q, sout[M_CS_FAULT / 4u], sout[0x8c / 4u], sout[0x88 / 4u]);
				sin[M_CS_REQ / 4u] = (sin[M_CS_REQ / 4u] & ~M_CS_FAULT_BIT) | (sout[M_CS_ACK / 4u] & M_CS_FAULT_BIT);
				ml_to_gpu(sin, 64);
				ml_from_gpu(gout, 64);
				gin[M_CSG_DB_REQ / 4u] = (gin[M_CSG_DB_REQ / 4u] & ~(1u << q)) |
				    ((gout[M_CSG_DB_ACK / 4u] ^ (1u << q)) & (1u << q));
				rang = true;
			}
			if (!(ev & M_CS_TILER_OOM)) continue;
			uint64_t ctx = (uint64_t)sout[M_CS_HEAP_ADDRESS / 4u] | ((uint64_t)sout[M_CS_HEAP_ADDRESS / 4u + 1] << 32);
			uint64_t chunk = ml_heap_grow(ml_groups[g].vm, ctx);
			*(volatile uint64_t *)&sin[M_CS_HEAP_START / 4u] = chunk;
			*(volatile uint64_t *)&sin[M_CS_HEAP_END / 4u] = chunk;
			sin[M_CS_REQ / 4u] = (sin[M_CS_REQ / 4u] & ~M_CS_TILER_OOM) | (sout[M_CS_ACK / 4u] & M_CS_TILER_OOM);
			ml_to_gpu(sin, 64);
			ml_from_gpu(gout, 64);
			gin[M_CSG_DB_REQ / 4u] = (gin[M_CSG_DB_REQ / 4u] & ~(1u << q)) |
			    ((gout[M_CSG_DB_ACK / 4u] ^ (1u << q)) & (1u << q));
			rang = true;
		}
		if (rang) {
			ml_from_gpu(gout, 64);
			gin[M_CSG_IRQ_ACK / 4u] = gout[M_CSG_IRQ_REQ / 4u];
			ml_to_gpu(gin, 64);
			ml_from_gpu(ml_glb_out, 64);
			ml_glb_in[M_GLB_DB_REQ / 4u] = (ml_glb_in[M_GLB_DB_REQ / 4u] & ~(1u << s)) |
			    ((ml_glb_out[M_GLB_DB_ACK / 4u] ^ (1u << s)) & (1u << s));
			ml_to_gpu(ml_glb_in, 64);
			ml_ring_db(0);
			ml_ring_db(1u + s);
		}
	}
	busy = 0;
}

/*
 * Tell the firmware there is new work in queue q of the group in slot s: the queue's insert point has
 * moved, so toggle the group's and the global doorbell bits and ring both. Shared by the client submit
 * path and ml_selftest(), so the self-test drives exactly the doorbell sequence clients use.
 */
static void
ml_group_kick(unsigned s, unsigned q)
{
	volatile uint32_t *gin, *gout;
	uint32_t *gc;
	bool was_idle;

	/* Required on MT6899 Mali-G720 for cross-group CALL/SYNC_ADD64 L2 visibility (boot36 proved g1 lags without it). */
	ml_flush_gpu();
	ml_group_blocks(s, &gin, &gout, &gc);
	ml_from_gpu(gout, 64);
	was_idle = ml_slot_idle[s] || (((gin[M_CSG_REQ / 4u] ^ gout[M_CSG_ACK / 4u]) & M_CSG_REQ_IDLE) != 0);
	ml_slot_idle[s] = false;
	gin[M_CSG_REQ / 4u] = (gin[M_CSG_REQ / 4u] & ~M_CSG_REQ_IDLE) | (gout[M_CSG_ACK / 4u] & M_CSG_REQ_IDLE);
	if (was_idle) {
		gin[M_CSG_REQ / 4u] = (gin[M_CSG_REQ / 4u] & ~M_CSG_REQ_EP_CFG) |
		    ((gout[M_CSG_ACK / 4u] ^ M_CSG_REQ_EP_CFG) & M_CSG_REQ_EP_CFG);
	}
	gin[M_CSG_IRQ_ACK / 4u] = gout[M_CSG_IRQ_REQ / 4u];
	gin[M_CSG_DB_REQ / 4u] = (gin[M_CSG_DB_REQ / 4u] & ~(1u << q)) | ((gout[M_CSG_DB_ACK / 4u] ^ (1u << q)) & (1u << q));
	ml_to_gpu(gin, 64);
	ml_from_gpu(ml_glb_out, 64);
	ml_glb_in[M_GLB_DB_REQ / 4u] = (ml_glb_in[M_GLB_DB_REQ / 4u] & ~(1u << s)) |
	    ((ml_glb_out[M_GLB_DB_ACK / 4u] ^ (1u << s)) & (1u << s));
	ml_to_gpu(ml_glb_in, 64);
	ml_ring_db(0);
	ml_ring_db(1u + s);
}

uint64_t mt6899_mali_submit(int g, unsigned int q, uint64_t stream, uint32_t size)
{
	if (g < 0 || g >= (int)M_MAX_GROUPS || !ml_groups[g].used || q >= ml_groups[g].queues || (size & 7u) || size == 0) {
		return 0;
	}
	uint64_t deadline;
	clock_interval_to_deadline(3000, 1000 * 1000, &deadline);
	while (!ml_group_bind((unsigned)g)) {
		if (mach_absolute_time() >= deadline) return 0;
		ml_flush_gpu();
		ml_mmu_faults();
		ml_tiler_oom();
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	unsigned s = (unsigned)ml_groups[g].slot;
	ml_groups[g].last_used = ml_vms[ml_groups[g].vm].last_used = mach_absolute_time();
	struct ml_queue *mq = &ml_groups[g].q[q];
	ml_from_gpu(mq->user_out, 16);
	uint64_t cmd[24];
	if (mq->insert + sizeof(cmd) - *(volatile uint64_t *)mq->user_out > mq->ring_size) return 0;
	if (ml_vms[ml_groups[g].vm].flush_pending) {
		ml_as_update(ml_groups[g].vm);
		ml_vms[ml_groups[g].vm].flush_pending = false;
	}
	mq->submitted++;
	unsigned n = 0;
	cmd[n++] = 1ULL << 56 | 92ULL << 48 | (stream & 0xffffffffffffULL); /* MOVE48 r92 <- stream */
	cmd[n++] = 2ULL << 56 | 94ULL << 48 | size;                          /* MOVE32 r94 <- size */
	cmd[n++] = 32ULL << 56 | 92ULL << 40 | 94ULL << 32;                  /* CALL [r92], r94 */
	cmd[n++] = 3ULL << 56 | 0xffffULL << 16;                             /* WAIT_ALL (v12: 16 scoreboards) */
	cmd[n++] = 1ULL << 56 | 92ULL << 48 | mq->seqno_va;                  /* MOVE48 r92 <- seqno_va */
	cmd[n++] = 1ULL << 56 | 94ULL << 48 | 1ULL;                          /* MOVE48 r94 <- 1 */
	cmd[n++] = 51ULL << 56 | 92ULL << 40 | 94ULL << 32 | 2ULL << 1;      /* SYNC_ADD64 [r92] += 1 */
	cmd[n++] = 0ULL;
	while ((mq->insert + n * 8u) & 63u) cmd[n++] = 0ULL;
	for (unsigned i = 0; i < n; i++) {
		*(uint64_t *)(mq->ring + ((mq->insert + i * 8u) & (mq->ring_size - 1u))) = cmd[i];
	}
	uint64_t at = mq->insert & (mq->ring_size - 1u), len = (uint64_t)n * 8u;
	if (at + len <= mq->ring_size) ml_to_gpu((void *)(mq->ring + at), (size_t)len);
	else {
		ml_to_gpu((void *)(mq->ring + at), (size_t)(mq->ring_size - at));
		ml_to_gpu((void *)mq->ring, (size_t)(at + len - mq->ring_size));
	}
	mq->insert += len;
	*(volatile uint64_t *)mq->user_in = mq->insert;
	ml_to_gpu(mq->user_in, 16);
	ml_group_kick(s, (unsigned)q);
	ml_say("mali: t=%llums submit g%u q%u seq=%llu stream=%#llx size=%u\n",
	    (unsigned long long)ml_now_ms(), g, q, (unsigned long long)mq->submitted,
	    (unsigned long long)stream, size);
	return mq->submitted;
}

/*
 * Kernel self-test of the whole job path, with no client involved (boot-arg mali_selftest=1, run once
 * at the end of bring-up, before any client starts). It builds a fresh VM and heap of its own -- the
 * same page tables, address-space slot, heap context and group a Metal client gets -- puts one page
 * in it, starts a group with one queue, and submits the smallest job there is: CSF v3.6 control-stream
 * instructions (MOVE48 opcode 1, SYNC_ADD64 opcode 51, END opcode 0) that add a known constant into
 * the page and 1 into the queue's sequence number, both through the VM's page tables. The page word
 * and the sequence number are read back after an L2 flush; the test passes only if both moved as
 * asked. Steps 1..6 are reported, after the Redwood port's first jobs:
 *   1 VM made, 2 heap made and page mapped in the VM, 3 group started in a slot (firmware CSG ack),
 *   4 job submitted, 5 GPU wrote the word through the VM's page tables, 6 seqno advanced and cleaned up.
 * Nothing is kept: the group, heap and VM are freed again, so the client path sees the GPU as at boot.
 */
#define ML_SELFTEST_VALUE       0x5e1f7e57u
#define ML_SELFTEST_START       0x11111111u

static bool
ml_selftest(void)
{
	uint32_t sizes[1] = { 0x1000 };
	struct ml_queue *mq = NULL;
	uint64_t va = 0, want = (uint64_t)ML_SELFTEST_START + (uint64_t)ML_SELFTEST_VALUE;
	uint64_t cmd[16], at, len, ctx_va = 0, first_va = 0;
	vm_offset_t mem = 0;
	unsigned n = 0, as;
	bool wrote = false, seq = false, ok = false;
	int vm, g = -1, h = -1;

	ml_say("mali: selftest: start (mali_selftest=1)\n");
	vm = mt6899_mali_vm_new();
	if (vm <= 0) {
		ml_say("mali: selftest 1/6 FAIL: no VM (%d)\n", vm);
		return false;
	}
	ml_say("mali: selftest 1/6 VM %d made\n", vm);

	h = mt6899_mali_heap_new(vm, 128u << 10, 1, 8, 16, &ctx_va, &first_va);
	mem = ml_vm_kregion((unsigned)vm, M_GPU_PAGE, &va, false);
	if (h < 0 || mem == 0) {
		ml_say("mali: selftest 2/6 FAIL: heap %d page %#lx\n", h, (unsigned long)mem);
		goto out;
	}
	*(volatile uint32_t *)mem = ML_SELFTEST_START;
	ml_to_gpu((void *)mem, M_GPU_PAGE);
	ml_say("mali: selftest 2/6 heap %d ctx=%#llx, page mapped in the VM's page tables at %#llx\n",
	    h, (unsigned long long)ctx_va, (unsigned long long)va);

	g = mt6899_mali_group_new(vm, 1, sizes, 0);
	if (g < 0 || !ml_group_bind((unsigned)g)) {
		ml_say("mali: selftest 3/6 FAIL: group %d did not start\n", g);
		goto out;
	}
	ml_say("mali: selftest 3/6 group %d started in slot %d as=%u\n", g, ml_groups[g].slot, ml_vms[vm].as);

	/* The smallest job: page += value, seqno += 1, then END. Placed at the queue's insert point, past
	 * the REQ_RESOURCE and HEAP_SET that slot start already wrote. */
	mq = &ml_groups[g].q[0];
	cmd[n++] = 1ULL << 56 | 92ULL << 48 | (va & 0xffffffffffffULL);      /* MOVE48 r92 <- page VA */
	cmd[n++] = 1ULL << 56 | 94ULL << 48 | (uint64_t)ML_SELFTEST_VALUE;   /* MOVE48 r94 <- value */
	cmd[n++] = 51ULL << 56 | 92ULL << 40 | 94ULL << 32 | 2ULL << 1;      /* SYNC_ADD64 [r92] += r94 */
	cmd[n++] = 1ULL << 56 | 92ULL << 48 | (mq->seqno_va & 0xffffffffffffULL); /* MOVE48 r92 <- seqno VA */
	cmd[n++] = 1ULL << 56 | 94ULL << 48 | 1ULL;                          /* MOVE48 r94 <- 1 */
	cmd[n++] = 51ULL << 56 | 92ULL << 40 | 94ULL << 32 | 2ULL << 1;      /* SYNC_ADD64 [r92] += r94 */
	cmd[n++] = 0ULL;                                                      /* END */
	while ((mq->insert + n * 8u) & 63u) cmd[n++] = 0ULL;
	if (mq->insert + n * 8u - *(volatile uint64_t *)mq->user_out > mq->ring_size) {
		ml_say("mali: selftest 4/6 FAIL: no room in the ring\n");
		goto out;
	}
	for (unsigned i = 0; i < n; i++) {
		*(uint64_t *)(mq->ring + ((mq->insert + i * 8u) & (mq->ring_size - 1u))) = cmd[i];
	}
	at = mq->insert & (mq->ring_size - 1u);
	len = (uint64_t)n * 8u;
	if (at + len <= mq->ring_size) {
		ml_to_gpu((void *)(mq->ring + at), (size_t)len);
	} else {
		ml_to_gpu((void *)(mq->ring + at), (size_t)(mq->ring_size - at));
		ml_to_gpu((void *)mq->ring, (size_t)(at + len - mq->ring_size));
	}
	mq->insert += len;
	*(volatile uint64_t *)mq->user_in = mq->insert;
	ml_to_gpu(mq->user_in, 16);
	ml_group_kick((unsigned)ml_groups[g].slot, 0);
	ml_say("mali: selftest 4/6 job submitted: %u instructions, page %#llx += %#x, seqno += 1\n",
	    n, (unsigned long long)va, ML_SELFTEST_VALUE);

	/* The GPU's writes land in its L2/LSC first: flush, then read through the processor's caches. */
	for (unsigned t = 0; t < 500 && !(wrote && seq); t++) {
		ml_flush_gpu();
		ml_from_gpu((void *)mem, 8);
		ml_from_gpu((void *)mq->seqno, 8);
		wrote = *(volatile uint64_t *)mem == want;
		seq = *mq->seqno >= 1;
		if (!wrote || !seq) delay_for_interval(1, NSEC_PER_MSEC);
	}
	as = ml_vms[vm].as;
	if (!wrote) {
		ml_say("mali: selftest 5/6 FAIL: word is %#llx, wanted %#llx (seqno=%llu, AS%u fault %#x @ %#llx, gpu st=%#x)\n",
		    (unsigned long long)*(volatile uint64_t *)mem, (unsigned long long)want,
		    (unsigned long long)*mq->seqno, as,
		    ml_rd(M_AS0 + as * 0x40u + M_AS_FAULTSTATUS),
		    (unsigned long long)ml_rd64(M_AS0 + as * 0x40u + M_AS_FAULTADDRESS),
		    ml_rd(M_GPU_STATUS));
		goto out;
	}
	ml_say("mali: selftest 5/6 GPU wrote %#llx through the VM's page tables\n",
	    (unsigned long long)*(volatile uint64_t *)mem);
	if (!seq) {
		ml_say("mali: selftest 6/6 FAIL: seqno is %llu, wanted 1\n",
		    (unsigned long long)*mq->seqno);
		goto out;
	}
	ml_say("mali: selftest 6/6 seqno advanced to 1\n");
	ok = true;

out:
	if (g >= 0) mt6899_mali_group_free(g);
	if (h >= 0) mt6899_mali_heap_free(h);
	if (mem != 0) ml_vm_kfree((unsigned)vm, va, mem, M_GPU_PAGE);
	mt6899_mali_vm_free(vm);
	ml_say("mali: selftest: %s\n", ok ? "PASS" : "FAIL");
	return ok;
}

bool mt6899_mali_lost(int g, unsigned int q, uint64_t seqno)
{
	if (g < 0 || g >= (int)M_MAX_GROUPS || !ml_groups[g].used || q >= ml_groups[g].queues) return false;
	for (unsigned i = 0; i < M_LOST_RANGES; i++) {
		if (seqno > ml_groups[g].q[q].lost[i].after && seqno <= ml_groups[g].q[q].lost[i].upto) return true;
	}
	return false;
}

uint64_t mt6899_mali_reached(int g, unsigned int q)
{
	if (g < 0 || g >= (int)M_MAX_GROUPS || !ml_groups[g].used || q >= ml_groups[g].queues) return 0;
	struct ml_queue *mq = &ml_groups[g].q[q];
	if (ml_groups[g].slot < 0) {
		ml_from_gpu(mq->seqno, 8);
		if (*mq->seqno != mq->seen) {
			ml_say("mali: t=%llums done g%u q%u seq=%llu/%llu (no slot)\n",
			    (unsigned long long)ml_now_ms(), g, q,
			    (unsigned long long)*mq->seqno, (unsigned long long)mq->submitted);
		}
		mq->seen = *mq->seqno;
		return mq->seen;
	}
	/* The GPU's seqno write sits in its L2/LSC until flushed: read it only after a clean, as the lynx
	 * reference does (lynx_mali_reached: flush_gpu(); mmu_faults(); tiler_oom(); from_gpu(seqno)). */
	ml_flush_gpu();
	ml_mmu_faults();
	ml_tiler_oom();
	ml_from_gpu(mq->seqno, 8);
	if (*mq->seqno != mq->seen) {
		ml_say("mali: t=%llums done g%u q%u seq=%llu/%llu\n",
		    (unsigned long long)ml_now_ms(), g, q,
		    (unsigned long long)*mq->seqno, (unsigned long long)mq->submitted);
	}
	mq->seen = *mq->seqno;
	return mq->seen;
}

unsigned mt6899_mali_snapshot_group(int g, uint64_t *snap, unsigned most)
{
	unsigned n = 0;
	if (g < 0 || g >= (int)M_MAX_GROUPS || !ml_groups[g].used) return 0;
	for (unsigned q = 0; q < ml_groups[g].queues && n < most; q++, n++) snap[n] = ml_groups[g].q[q].submitted;
	return n;
}

bool mt6899_mali_done_group(int g, const uint64_t *snap, unsigned n)
{
	if (g < 0 || g >= (int)M_MAX_GROUPS || !ml_groups[g].used) return true;
	for (unsigned q = 0; q < n && q < ml_groups[g].queues; q++) {
		if (snap[q] != 0 && mt6899_mali_reached(g, q) < snap[q]) return false;
	}
	return true;
}

unsigned mt6899_mali_snapshot(uint64_t *snap, unsigned most)
{
	unsigned n = 0;
	for (unsigned g = 0; g < M_MAX_GROUPS; g++) {
		for (unsigned q = 0; q < M_MAX_QUEUES && n < most; q++, n++) {
			snap[n] = (ml_groups[g].used && q < ml_groups[g].queues) ? ml_groups[g].q[q].submitted : 0;
		}
	}
	return n;
}

bool mt6899_mali_done(const uint64_t *snap, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		unsigned g = i / M_MAX_QUEUES, q = i % M_MAX_QUEUES;
		if (snap[i] != 0 && ml_groups[g].used && q < ml_groups[g].queues && mt6899_mali_reached((int)g, q) < snap[i]) {
			return false;
		}
	}
	return true;
}

void mt6899_mali_debug(void)
{
	ml_say("mali: debug gpu_st=%#x mcu=%u mmu_irq=%#x job_irq=%#x L2=%#x SH=%#x TL=%#x as1_flt=%#x@%#llx as2_flt=%#x@%#llx gflt=%#x@%#llx\n",
	    ml_rd(M_GPU_STATUS), ml_rd(M_MCU_STATUS), ml_rd(M_MMU_INT_RAWSTAT), ml_rd(M_JOB_INT_RAWSTAT),
	    ml_rd(M_L2_READY_LO), ml_rd(M_SHADER_READY_LO), ml_rd(M_TILER_READY_LO),
	    ml_rd(M_AS0 + 0x40u + M_AS_FAULTSTATUS), (unsigned long long)ml_rd64(M_AS0 + 0x40u + M_AS_FAULTADDRESS),
	    ml_rd(M_AS0 + 0x80u + M_AS_FAULTSTATUS), (unsigned long long)ml_rd64(M_AS0 + 0x80u + M_AS_FAULTADDRESS),
	    ml_rd(M_GPU_FAULT_STATUS), (unsigned long long)ml_rd64(M_GPU_FAULT_ADDR_LO));
	for (unsigned s = 0; s < M_CSG_SLOTS; s++) {
		if (ml_slot_group[s] == 0 || ml_slot_group[s] == 0xff) continue;
		unsigned g = ml_slot_group[s] - 1u;
		volatile uint32_t *gin, *gout, *sin, *sout;
		uint32_t *gc;
		ml_group_blocks(s, &gin, &gout, &gc);
		ml_from_gpu(gout, 64);
		ml_say("mali: s%u g%u vm=%u as=%u csg req=%#x ack=%#x ep=%#x/%#x\n",
		    s, g, ml_groups[g].vm, ml_vms[ml_groups[g].vm].as,
		    gin[M_CSG_REQ / 4u], gout[M_CSG_ACK / 4u], gout[0x10 / 4u], gout[0x14 / 4u]);
		for (unsigned q = 0; q < ml_groups[g].queues; q++) {
			struct ml_queue *mq = &ml_groups[g].q[q];
			ml_stream_blocks(gc, q, &sin, &sout);
			ml_from_gpu(sout, 256);
			ml_from_gpu(mq->user_out, 16);
			ml_from_gpu(mq->seqno, 8);
			ml_say("mali:   q%u ins=%#llx ext=%#llx wait=%#x blk=%#x flt=%#x fat=%#x seq=%llu/%llu\n",
			    q, (unsigned long long)mq->insert, (unsigned long long)*(volatile uint64_t *)mq->user_out,
			    sout[0x48 / 4u], sout[0x60 / 4u], sout[M_CS_FAULT / 4u], sout[M_CS_FATAL / 4u],
			    (unsigned long long)*mq->seqno, (unsigned long long)mq->submitted);
		}
	}
}

void mt6899_mali_flush(void) { ml_flush_gpu(); }

void mt6899_mali_info(uint32_t *regs, uint32_t *csif)
{
	uint32_t *gc = ml_glb_ctl + M_GROUP_CONTROL_0 / 4u;
	uint32_t *sc = gc + M_STREAM_CONTROL_0 / 4u;
	for (unsigned i = 0; i < 0x130u / 4u; i++) regs[i] = ml_rd(i * 4u);
	regs[M_COHERENCY_FEATURES / 4u] = ml_rd(M_COHERENCY_FEATURES);
	ml_from_gpu((void *)ml_shared_kva, ml_shared_size);
	uint32_t feat = sc[M_STREAM_FEATURES / 4u];
	csif[0] = ml_glb_ctl[M_GLB_GROUP_NUM_W];
	csif[1] = gc[M_GROUP_STREAM_NUM / 4u];
	csif[2] = (feat & 0xffu) + 1u;
	csif[3] = (feat >> 8) & 0xffu;
	csif[4] = 4u;
}

/* ---- MT6899 GPUEB IPI power-on + CSF v3.6 boot ---- */

static vm_offset_t ml_gpueb_gpr_va, ml_gpueb_mctl_va, ml_gpueb_mmem_va;
static uint32_t ml_gpueb_magic;

static bool
ml_gpueb_init_maps(void)
{
	if (ml_gpueb_gpr_va == 0) ml_gpueb_gpr_va = ml_io_map((vm_offset_t)GPUEB_GPR_PHYS, 0x64);
	if (ml_gpueb_mctl_va == 0) ml_gpueb_mctl_va = ml_io_map((vm_offset_t)GPUEB_MBOX_CTL_PHYS, 0x80);
	if (ml_gpueb_mmem_va == 0) ml_gpueb_mmem_va = ml_io_map((vm_offset_t)GPUEB_MBOX_MEM_PHYS, 0x280);
	if (ml_gpueb_gpr_va == 0 || ml_gpueb_mctl_va == 0 || ml_gpueb_mmem_va == 0) return false;
	if (ml_gpueb_magic == 0) ml_gpueb_magic = *(volatile uint32_t *)(ml_gpueb_gpr_va + 13u * 4u);
	return ml_gpueb_magic != 0;
}

static bool
ml_gpueb_ipi(uint32_t cmd, uint32_t target, uint32_t val, uint32_t *out_val, unsigned *wait_ms_out)
{
	if (!ml_gpueb_init_maps()) return false;
	volatile uint32_t *tx = (volatile uint32_t *)(ml_gpueb_mmem_va + 4u * 4u);
	volatile uint32_t *rx = (volatile uint32_t *)(ml_gpueb_mmem_va + 58u * 4u);
	tx[0] = ml_gpueb_magic; tx[1] = cmd; tx[2] = target; tx[3] = 0;
	tx[4] = val;            tx[5] = 0;   tx[6] = 0;      tx[7] = 0;
	__asm__ volatile("dsb sy" ::: "memory");
	*(volatile uint32_t *)(ml_gpueb_mctl_va + 0x04) = (1u << 1);
	__asm__ volatile("dsb sy" ::: "memory");
	uint32_t rbit = 0, w;
	for (w = 0; w < 50; w++) {
		rbit = *(volatile uint32_t *)(ml_gpueb_mctl_va + 0x78);
		if (rbit & (1u << 1)) break;
		delay_for_interval(100, NSEC_PER_USEC);
	}
	if (!(rbit & (1u << 1))) {
		for (; w < 500; w++) {
			rbit = *(volatile uint32_t *)(ml_gpueb_mctl_va + 0x78);
			if (rbit & (1u << 1)) break;
			delay_for_interval(1, NSEC_PER_MSEC);
		}
	}
	if (wait_ms_out != NULL) *wait_ms_out = w;
	if (!(rbit & (1u << 1))) return false;
	if (out_val != NULL) *out_val = (cmd == 6u) ? rx[0] : rx[4];
	*(volatile uint32_t *)(ml_gpueb_mctl_va + 0x74) = (1u << 1);
	return true;
}

static bool
ml_gpueb_power_on(void)
{
	uint32_t rval = 0;
	unsigned w = 0;
	if (!ml_gpueb_init_maps()) { ml_say("mali: mt6899: gpueb map/magic=0!\n"); return false; }
	/* CMD_POWER_CONTROL = 6, power_state = 1 (GPU_PWR_ON) */
	bool ok = ml_gpueb_ipi(6u, 0u, 1u, &rval, &w);
	ml_say("mali: mt6899: gpueb pwr_on ok=%d steps=%u rx4=%#x\n", ok ? 1 : 0, w, rval);
	return ok && rval == 0;
}

static void
ml_gpueb_dvfs_probe_and_commit(void)
{
	static const uint32_t sample_idx[5] = { 0u, 10u, 20u, 30u, 40u };
	uint32_t f[5] = { 0 };
	uint32_t opp_ask = 0;
	uint32_t has_opp = PE_parse_boot_argn("mali_opp", &opp_ask, sizeof(opp_ask));
	/* CMD_GET_FREQ_BY_IDX = 1, TARGET_GPU = 1 (verified gpufreq_ipi.h:25, gpufreq_v2.h:118) */
	for (unsigned i = 0; i < 5u; i++) {
		(void)ml_gpueb_ipi(1u, 1u, sample_idx[i], &f[i], NULL);
	}
	ml_say("mali: mt6899: gpufreq opp[0/10/20/30/40] = %u/%u/%u/%u/%u kHz\n",
	    f[0], f[1], f[2], f[3], f[4]);
	/* Nothing else drives GPUFREQ in this kernel (no mtk gpufreq driver), so without a commit the GPU
	 * stays at the OPP the bootloader left it on -- typically the bottom one (468 MHz). Commit the top
	 * OPP (index 0, the highest frequency in the table) by default; boot-arg mali_opp=N (0..64) picks
	 * another (e.g. mali_opp=10 = 1248 MHz if the phone runs hot). */
	bool asked = has_opp && opp_ask <= 64u;
	if (!asked) {
		opp_ask = 0;
	}
	uint32_t rv = 0, freq_khz = 0;
	unsigned w = 0;
	(void)ml_gpueb_ipi(1u, 1u, opp_ask, &freq_khz, NULL);
	/* CMD_COMMIT = 8, TARGET_GPU = 1 (verified gpufreq_ipi.h:32, gpufreq_v2.c:883-885) */
	bool ok = ml_gpueb_ipi(8u, 1u, opp_ask, &rv, &w);
	ml_say("mali: mt6899: gpufreq COMMIT opp=%u (%u kHz) ok=%d steps=%u rv=%d%s\n",
	    opp_ask, freq_khz, ok ? 1 : 0, w, (int32_t)rv, asked ? "" : " (default: top)");
}

/* One global request (lynx global_setup): toggle bit against GLB_ACK, doorbell 0, wait for the firmware's ack. */
static bool
ml_glb_req(uint32_t bit, unsigned max_ms, const char *what)
{
	ml_from_gpu(ml_glb_out, 64);
	ml_glb_in[0] = (ml_glb_in[0] & ~bit) | ((ml_glb_out[0] ^ bit) & bit);
	ml_to_gpu(ml_glb_in, 64);
	ml_ring_db(0);
	if (!ml_acked(&ml_glb_in[0], &ml_glb_out[0], bit, max_ms)) {
		ml_say("mali: GLB %s NOT ACKED in %u ms (REQ %#x ACK %#x)\n",
		    what, max_ms, ml_glb_in[0], ml_glb_out[0]);
		return false;
	}
	return true;
}

static void
darwin_mali_mt6899_init(void)
{
	uint32_t ask = 0;
	if (darwin_board()->soc == NULL || strcmp(darwin_board()->soc, "mt6899") != 0) return;
	if (!PE_parse_boot_argn("mali_boot", &ask, sizeof(ask)) || ask == 0) return;

	ml_say("mali: mt6899: === BOOT ===\n");
	ml_regs = ml_io_map((vm_offset_t)MALI_PHYS, MALI_SIZE);
	if (ml_regs == 0) { ml_say("mali: map 0x13000000 failed\n"); return; }
	if (ml_rd(M_GPU_ID) == 0 && !ml_gpueb_power_on()) {
		ml_say("mali: GPUEB power-on failed\n");
		return;
	}
	ml_gpueb_dvfs_probe_and_commit();
	uint32_t gpu_id = ml_rd(M_GPU_ID), mmuf = ml_rd(M_MMU_FEATURES);
	ml_shader_present = ml_rd(M_SHADER_PRESENT_LO);
	ml_tiler_present = ml_rd(M_TILER_PRESENT_LO);
	uint32_t l2_lo = ml_rd(M_L2_PRESENT_LO);
	ml_va_bits = mmuf & 0xffu;
	if (ml_va_bits == 0 || ml_va_bits > 48u) ml_va_bits = 48u;
	ml_say("mali: GPU_ID=%#x CSF=%#x SH=%#x L2P=%#x TP=%#x VA=%u\n",
	    gpu_id, ml_rd(M_CSF_ID), ml_shader_present, l2_lo, ml_tiler_present, ml_va_bits);
	if (gpu_id == 0 || gpu_id == 0xffffffffu) return;

	uint64_t fw_size = 0;
	const uint8_t *fw = darwin_image_file("fw", "mali_csffw.bin", &fw_size, NULL);
	if (fw == NULL || fw_size < 20) { ml_say("mali: mali_csffw.bin missing!\n"); return; }
	uint32_t magic = 0, hdr_end = 0;
	memcpy(&magic, fw, 4);
	memcpy(&hdr_end, fw + 16, 4);
	if (magic != M_FW_MAGIC || hdr_end > fw_size) { ml_say("mali: bad fw hdr\n"); return; }

	ml_wr(M_GPU_INT_CLEAR, 0xffffffffu);
	ml_wr(M_GPU_INT_MASK, 0);
	ml_wr(M_JOB_INT_MASK, 0);
	ml_wr(M_MMU_INT_MASK, 0);
	ml_wr(M_GPU_CMD, M_GPU_SOFT_RESET);
	(void)ml_wait_for(M_GPU_INT_RAWSTAT, M_IRQ_RESET_COMPLETED, M_IRQ_RESET_COMPLETED, 100000);
	ml_wr(M_GPU_INT_CLEAR, 0xffffffffu);
	ml_wr(M_COHERENCY_PROTOCOL, M_COH_NONE);
	ml_wr(M_L2_PWRON_LO, l2_lo ? l2_lo : 1u);
	(void)ml_wait_for(M_L2_READY_LO, l2_lo ? l2_lo : 1u, l2_lo ? l2_lo : 1u, 100000);

	ml_as0_root = ml_new_table();
	if (ml_as0_root == NULL) return;
	uint32_t max_va_end = 0x04000000u;
	for (uint32_t p = 20; p + 4 <= hdr_end;) {
		uint32_t eh = 0;
		memcpy(&eh, fw + p, 4);
		uint32_t etype = eh & 0xffu, esize = (eh >> 8) & 0xffu;
		if (esize < 4 || p + esize > hdr_end) break;
		if (etype == 0 && esize >= 24) {
			uint32_t flags = 0, va_s = 0, va_e = 0, d_s = 0, d_e = 0;
			memcpy(&flags, fw + p + 4, 4); memcpy(&va_s, fw + p + 8, 4);
			memcpy(&va_e, fw + p + 12, 4); memcpy(&d_s, fw + p + 16, 4);
			memcpy(&d_e, fw + p + 20, 4);
			if (!(flags & M_FW_PROT) && va_e > va_s) {
				uint32_t sec_sz = va_e - va_s, dlen = d_e - d_s;
				bool is_wr = (flags & M_FW_WR) != 0, is_ex = (flags & M_FW_EX) != 0;
				bool is_shared = (flags & M_FW_SHARED) != 0;
				unsigned cache = M_FW_CACHE(flags);
				vm_offset_t mem = ml_gpu_mem(sec_sz);
				if (mem == 0) return;
				if (dlen > 0 && d_e <= fw_size && dlen <= sec_sz) memcpy((void *)mem, fw + d_s, dlen);
				ml_to_gpu((void *)mem, round_page(sec_sz));
				uint64_t attr = is_wr ? M_PTE_RW : M_PTE_RO;
				if (!is_ex) attr |= M_PTE_NX;
				attr |= (uint64_t)(cache == 1 ? M_ATTR_CACHED : cache == 3 ? M_ATTR_SHARED : M_ATTR_NON_CACHEABLE) << 2;
				for (uint32_t off = 0; off < sec_sz; off += M_GPU_PAGE) {
					if (!ml_map_page_in(ml_as0_root, (uint64_t)va_s + off, kvtophys(mem + off), attr)) return;
				}
				ml_remember(va_s, sec_sz, mem);
				if (is_shared) { ml_shared_kva = mem; ml_shared_va_gpu = va_s; ml_shared_size = sec_sz; }
				if (va_e > max_va_end) max_va_end = va_e;
			}
		}
		p += esize;
	}
	if (ml_shared_kva == 0) { ml_say("mali: no SHARED section!\n"); return; }

	/* Map MCU pool right above FW sections (stays strictly inside MCU 28-bit VA window). */
	ml_mcu_base = (max_va_end + 0xfffffu) & ~0xfffffu;
	ml_mcu_next = ml_mcu_base;
	ml_mcu_pool = ml_gpu_mem(M_MCU_POOL_SIZE);
	if (ml_mcu_pool == 0) return;
	ml_to_gpu((void *)ml_mcu_pool, M_MCU_POOL_SIZE);
	for (uint32_t off = 0; off < M_MCU_POOL_SIZE; off += M_GPU_PAGE) {
		if (!ml_map_page_in(ml_as0_root, (uint64_t)ml_mcu_base + off, kvtophys(ml_mcu_pool + off),
		    M_PTE_RW | M_PTE_NX | (M_ATTR_CACHED << 2))) {
			return;
		}
	}
	ml_remember(ml_mcu_base, M_MCU_POOL_SIZE, ml_mcu_pool);

	ml_as_program(0, ml_as0_root);
	ml_wr(M_JOB_INT_CLEAR, 0xffffffffu);
	ml_wr(M_MMU_INT_CLEAR, 0xffffffffu);
	ml_wr(M_GPU_INT_CLEAR, 0xffffffffu);
	ml_wr(M_JOB_INT_MASK, 0xffffffffu);
	ml_wr(M_MMU_INT_MASK, 0xffffffffu);
	ml_wr(M_MCU_CONTROL, M_MCU_CTL_AUTO);
	bool booted = false;
	for (unsigned i = 0; i < 500; i++) {
		if (ml_rd(M_JOB_INT_RAWSTAT) & M_JOB_INT_GLOBAL_IF) { booted = true; break; }
		if (ml_rd(M_MMU_INT_RAWSTAT) != 0 || ml_rd(M_MCU_STATUS) == 3u) break;
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	if (!booted) {
		ml_say("mali: MCU boot fail st=%u mmu=%#x gpu=%#x\n",
		    ml_rd(M_MCU_STATUS), ml_rd(M_MMU_INT_RAWSTAT), ml_rd(M_GPU_INT_RAWSTAT));
		return;
	}
	ml_from_gpu((void *)ml_shared_kva, ml_shared_size);
	ml_glb_ctl = (uint32_t *)ml_shared_kva;
	ml_glb_in = (volatile uint32_t *)ml_kaddr(ml_glb_ctl[M_GLB_INPUT_VA_W]);
	ml_glb_out = (volatile uint32_t *)ml_kaddr(ml_glb_ctl[M_GLB_OUTPUT_VA_W]);
	if (ml_glb_in == NULL || ml_glb_out == NULL) { ml_say("mali: GLB pointers invalid!\n"); return; }

	ml_wr(M_JOB_INT_CLEAR, M_JOB_INT_GLOBAL_IF);
	ml_from_gpu(ml_glb_out, 64);
	ml_from_gpu(ml_glb_in, 64);

	/* The global setup, step by step as lynx's global_setup(): each request a bit toggled against GLB_ACK
	 * and doorbell 0, 100 ms to answer. (One combined PING|CFG_ALLOC_EN request left the firmware without
	 * the progress timer -- its watchdog for work that stops moving -- and with the shader cores' power
	 * left to the host.) */
	if (!ml_glb_req(M_GLB_REQ_PING, 100, "PING")) {
		return;
	}
	ml_say("mali: GLB_PING OK groups=%u mcu_pool=%#x\n",
	    ml_glb_ctl[M_GLB_GROUP_NUM_W], ml_mcu_base);

	/* the shader cores this GPU has, told to the firmware */
	ml_glb_in[M_GLB_ALLOC_EN_LO / 4u] = ml_shader_present;
	ml_glb_in[M_GLB_ALLOC_EN_HI / 4u] = 0;
	if (!ml_glb_req(M_GLB_REQ_CFG_ALLOC_EN, 100, "CFG_ALLOC_EN")) {
		return;
	}
	ml_say("mali: GLB_ALLOC_EN OK shader cores %#x allowed\n", ml_shader_present);

	/* the progress timer: 2.5e9 cycles in units of 1024 (Google's set_timeout_global / lynx) */
	ml_glb_in[M_GLB_PROGRESS_TIMER / 4u] = (uint32_t)(2500000000ULL / 1024);
	if (!ml_glb_req(M_GLB_REQ_CFG_PROGRESS_TIMER, 100, "CFG_PROGRESS_TIMER")) {
		return;
	}

	/* the shader cores' power: left to the firmware (off after mali_pwroff_us idle, default 10 ms -- panthor's
	 * PWROFF_HYSTERESIS_US, lynx's default), or mali_hctl=1: the host powers them once and they stay on. */
	{
		uint32_t hctl = 0, pwroff_us = 10000;

		(void)PE_parse_boot_argn("mali_hctl", &hctl, sizeof(hctl));
		(void)PE_parse_boot_argn("mali_pwroff_us", &pwroff_us, sizeof(pwroff_us));
		ml_hctl = hctl != 0;
		if (!ml_hctl) {
			/* in units of 1024 system timestamp ticks (24.576 MHz), source "timestamp" (bit 31 0):
			 * panthor's panthor_fw_conv_timeout = timeout * rate / (1e6 << 10) */
			uint64_t ticks = ((uint64_t)pwroff_us * 24576 / 1000 + 1023) >> 10;

			ml_glb_in[M_GLB_PWROFF_TIMER / 4u] =
			    (uint32_t)(ticks > 0x7fffffffULL ? 0x7fffffffULL : ticks ? ticks : 1);
			if (!ml_glb_req(M_GLB_REQ_CFG_PWROFF_TIMER, 100, "CFG_PWROFF_TIMER")) {
				return;
			}
			ml_say("mali: shader cores left to the firmware: off after %u us idle (ticks %u)\n",
			    pwroff_us, ml_glb_in[M_GLB_PWROFF_TIMER / 4u]);
		} else {
			ml_glb_in[M_GLB_PWROFF_TIMER / 4u] = 0;
			if (!ml_glb_req(M_GLB_REQ_CFG_PWROFF_TIMER, 100, "CFG_PWROFF_TIMER(0)")) {
				return;
			}
			ml_wr(M_TILER_PWRON_LO, ml_tiler_present ? ml_tiler_present : 1u);
			ml_wr(M_SHADER_PWRON_LO, ml_shader_present);
			if (!ml_wait_for(M_SHADER_READY_LO, ml_shader_present, ml_shader_present, 100000)) {
				ml_say("mali: shader cores not ready in 100 ms: ready %#x present %#x\n",
				    ml_rd(M_SHADER_READY_LO), ml_shader_present);
				return;
			}
			/* the stable core mask, told to the firmware now that the cores are on (lynx / KBASE_MCU_HCTL_SHADERS_PEND_ON) */
			ml_glb_in[M_GLB_ALLOC_EN_LO / 4u] = ml_rd(M_SHADER_READY_LO);
			ml_glb_in[M_GLB_ALLOC_EN_HI / 4u] = 0;
			if (!ml_glb_req(M_GLB_REQ_CFG_ALLOC_EN, 100, "CFG_ALLOC_EN(stable)")) {
				return;
			}
			(void)ml_wait_for(M_TILER_READY_LO, 1u, 1u, 100000);
			ml_say("mali: shader cores powered by the host (mali_hctl=1): ready %#x tiler %#x\n",
			    ml_rd(M_SHADER_READY_LO), ml_rd(M_TILER_READY_LO));
		}
	}

	ml_kept = true;
	/* mali_selftest=1: run the kernel's own smallest job through a fresh VM's page tables and report
	 * steps 1..6 before any client starts; nothing is kept and no client queue is touched. */
	{
		uint32_t st = 0;
		if (PE_parse_boot_argn("mali_selftest", &st, sizeof(st)) && st != 0) {
			(void)ml_selftest();
		}
	}
	klee_gpu_start();
	ml_say("mali: mt6899: HakiosGPU (panthor) READY!\n");
}

#endif /* _DARWIN_MALI_MT6899_H */
