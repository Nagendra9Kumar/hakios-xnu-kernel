/*
 * MediaTek MT6899 Mali-G720 MC8 (0x13000000, CSF v3.6) bare-metal XNU bring-up driver.
 *
 * Boot-args:
 *   mali_boot=1   power on via GPUEB IPI, soft-reset, power L2, map mali_csffw.bin into
 *                 AArch64 4KB LPAE AS0, boot CSF v3.6 MCU, verify GLB_VERSION & GLB_PING ACK.
 */
#ifndef _DARWIN_MALI_MT6899_H
#define _DARWIN_MALI_MT6899_H

#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "board.h"
#include "firmware.h"
#include "kernel.h"
#include "log.h"
#include "time.h"
#include <sys/board/uapi/mali.h>
#include "triple_plus_one_g720.h"
#include "tri_color_g720.h"

/* MT6899 Mali-G720 + GPUEB addresses */
#define MALI_PHYS               0x13000000ULL
#define MALI_SIZE               0x100000u   /* covers regs + LATEST_FLUSH_ID + DB0 */
#define GPUEB_PWR_CON_PHYS      0x1c001f04ULL
#define GPUEB_GPR_PHYS          0x13c4fd1cULL
#define GPUEB_MBOX_CTL_PHYS     0x13c62000ULL
#define GPUEB_MBOX_MEM_PHYS     0x13c4fd80ULL

/* Panthor register offsets (panthor_regs.h) */
#define M_GPU_ID                0x000u
#define M_L2_FEATURES           0x004u
#define M_TILER_FEATURES        0x00cu
#define M_MEM_FEATURES          0x010u
#define M_MMU_FEATURES          0x014u
#define M_AS_PRESENT            0x018u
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
#define M_JOB_INT_STAT          0x100cu
#define M_MMU_INT_RAWSTAT       0x2000u
#define M_MMU_INT_CLEAR         0x2004u
#define M_MMU_INT_MASK          0x2008u

#define M_AS_BASE(as)           (0x2400u + ((uint32_t)(as) << 6))
#define M_AS_TRANSTAB_LO(as)    (M_AS_BASE(as) + 0x00u)
#define M_AS_TRANSTAB_HI(as)    (M_AS_BASE(as) + 0x04u)
#define M_AS_MEMATTR_LO(as)     (M_AS_BASE(as) + 0x08u)
#define M_AS_MEMATTR_HI(as)     (M_AS_BASE(as) + 0x0cu)
#define M_AS_COMMAND(as)        (M_AS_BASE(as) + 0x18u)
#define M_AS_FAULTSTATUS(as)    (M_AS_BASE(as) + 0x1cu)
#define M_AS_FAULTADDR_LO(as)   (M_AS_BASE(as) + 0x20u)
#define M_AS_FAULTADDR_HI(as)   (M_AS_BASE(as) + 0x24u)
#define M_AS_STATUS(as)         (M_AS_BASE(as) + 0x28u)
#define M_AS_TRANSCFG_LO(as)    (M_AS_BASE(as) + 0x30u)
#define M_AS_TRANSCFG_HI(as)    (M_AS_BASE(as) + 0x34u)

#define M_CSF_DOORBELL(i)       (0x80000u + ((uint32_t)(i) * 0x10000u))

/* GPU command / irq bits */
#define M_GPU_SOFT_RESET        ((1u << 0) | (1u << 8))
#define M_IRQ_RESET_COMPLETED   (1u << 8)
#define M_IRQ_POWER_CHANGED_ALL (1u << 10)
#define M_JOB_INT_GLOBAL_IF     (1u << 31)
#define M_MCU_CTL_ENABLE        1u
#define M_MCU_CTL_AUTO          2u
#define M_AS_CMD_UPDATE         1u
#define M_AS_CMD_UNLOCK         4u
#define M_AS_CMD_FLUSH_MEM      5u
#define M_COH_NONE              31u

/* CSF FW binary header & section flags (panthor_fw.c) */
#define M_FW_MAGIC              0xc3f13a6eu
#define M_FW_RD                 (1u << 0)
#define M_FW_WR                 (1u << 1)
#define M_FW_EX                 (1u << 2)
#define M_FW_CM_MASK            (3u << 3)
#define M_FW_CM_NONE            (0u << 3)
#define M_FW_CM_CACHED          (1u << 3)
#define M_FW_CM_UC_COH          (2u << 3)
#define M_FW_CM_CACHED_COH      (3u << 3)
#define M_FW_PROT               (1u << 5)
#define M_FW_SHARED             (1u << 30)
#define M_FW_ZERO               (1u << 31)

/* Global interface req/ack bits */
#define M_GLB_CFG_PROGRESS_TMR  (1u << 1)
#define M_GLB_CFG_ALLOC_EN      (1u << 2)
#define M_GLB_CFG_POWEROFF_TMR  (1u << 3)
#define M_GLB_PING              (1u << 8)
#define M_GLB_IDLE_EN           (1u << 10)
#define M_GLB_IDLE              (1u << 26)

/* 4 KB LPAE stage-1 page table pool (simple bump allocator from 16 KB XNU pages) */
struct mali_pt_pool {
	vm_offset_t slab_va;
	uint64_t    slab_pa;
	uint32_t    used_4k;
	uint32_t    total_4k;
};

/* Optional zero-copy MiniIOSurface bridge (drivers/iokit/MiniIOSurface.cpp) */
extern void *MiniIOSurfaceMaliAcquire(uint32_t sid, uint64_t *out_kva, uint64_t *out_size,
    uint32_t *out_w, uint32_t *out_h, uint32_t *out_bpr, uint32_t *out_fmt, bool *out_ro);
extern uint64_t MiniIOSurfaceMaliPhys(void *raw, uint64_t offset, uint64_t *out_len);
extern void MiniIOSurfaceMaliRelease(void *raw);

#define MALI_MAX_BOS      2048u
#define MALI_MAX_FREE_VAS 1024u
#define MALI_MAX_BO_SIZE  (256ULL << 20)
struct mali_va_free {
	bool     used;
	uint64_t base;
	uint64_t size; /* includes 64 KB guard */
};
struct mali_bo {
	bool        used;
	void       *surf;  /* non-NULL if imported MiniIOSurface (zero-copy) */
	vm_offset_t kva;
	uint64_t    size;
	uint64_t    gpu_va;
	uint32_t    flags;
};

struct mali_state {
	vm_offset_t regs;
	uint64_t    l0_pa;
	uint64_t   *l0_va;
	struct mali_pt_pool pt;
	vm_offset_t shared_va;
	uint32_t    shared_gpu_va;
	uint32_t    shared_size;
	uint32_t    gpu_id;
	uint32_t    l2_features;
	uint32_t    mmu_features;
	uint32_t    csf_id;
	uint32_t    glb_version;
	uint32_t    shader_present;
	uint32_t    shader_present_hi;
	uint32_t    l2_present;
	uint32_t    csg_slot_count;
	uint32_t    cs_slot_count;
	uint32_t    cs_features;
	uint32_t    suspend_size;
	uint32_t    va_bits;
	bool        fw_booted;
	bool        cs0_ready;
	/* Persistent AS1 + CSG0 + CS0 state for /dev/darwin-mali */
	uint64_t    as1_l0_pa;
	uint64_t   *as1_l0_va;
	uint64_t    as1_next_gva;
	vm_offset_t uio_va;
	vm_offset_t ring_va;
	uint64_t    ring_size;
	uint64_t    ring_insert;
	volatile uint32_t *glb_in;
	volatile uint32_t *glb_out;
	volatile uint32_t *csg_in;
	volatile uint32_t *csg_out;
	volatile uint32_t *cs_in;
	volatile uint32_t *cs_out;
	/* Live G720 CS test state for interactive USB debugging (zero flashes!) */
	vm_offset_t cs_code_va;
	vm_offset_t cs_desc_va;
	vm_offset_t cs_in_va2;
	vm_offset_t cs_out_va2;
	vm_offset_t cs_sync_va;
	uint64_t    cs_cmds[20];
	/* Live G720 3D triangle state (AIR -> Mesa 26.2.5 PAN_ARCH=12) */
	bool        tri_mapped;
	vm_offset_t tri_vs_va;
	vm_offset_t tri_fs_va;
	vm_offset_t tri_desc_va;
	vm_offset_t tri_geom_va;
	vm_offset_t tri_chunk_va;
	vm_offset_t tri_fb_va;
	vm_offset_t tri_sync_va;
};

static struct mali_bo g_mali_bos[MALI_MAX_BOS];
static struct mali_va_free g_mali_va_free[MALI_MAX_FREE_VAS];
static struct mali_state g_mali;
static LCK_GRP_DECLARE(g_mali_lck_grp, "darwin-mali");
static LCK_MTX_DECLARE(g_mali_lock, &g_mali_lck_grp);

static void __printflike(1, 2)
mali_say(const char *fmt, ...)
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
#define darwin_say mali_say

static inline uint32_t
mali_rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
mali_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(base + off) = val;
}

static bool
mali_alloc_zero(size_t size, vm_offset_t *out_va)
{
	vm_offset_t va = 0;

	if (kmem_alloc(kernel_map, &va, round_page(size),
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	*out_va = va;
	return true;
}

static uint64_t *
mali_pt_alloc_4k(struct mali_pt_pool *p, uint64_t *out_pa)
{
	uint32_t idx;
	vm_offset_t va;

	if (p->used_4k >= p->total_4k) {
		vm_offset_t slab = 0;

		if (!mali_alloc_zero(PAGE_SIZE, &slab)) {
			return NULL;
		}
		p->slab_va = slab;
		p->slab_pa = kvtophys(slab);
		p->used_4k = 0;
		p->total_4k = (uint32_t)(PAGE_SIZE / 4096u);
	}
	idx = p->used_4k++;
	va = p->slab_va + (vm_offset_t)idx * 4096u;
	*out_pa = p->slab_pa + (uint64_t)idx * 4096u;
	return (uint64_t *)va;
}

/* Flush both CPU D-cache to PoC (for non-coherent GPU) */
static void
mali_flush_poc(vm_offset_t va, size_t len)
{
	__asm__ volatile("dsb sy" ::: "memory");
	FlushPoC_DcacheRegion(va, len);
	__asm__ volatile("dsb sy" ::: "memory");
}

static bool
mali_map_4k(struct mali_state *m, uint64_t gva, uint64_t pa, bool wr, bool ex, bool cached)
{
	uint64_t *tbl = m->l0_va;
	uint64_t tbl_pa = m->l0_pa;
	uint32_t l;

	/* 48-bit VA: L0[47:39], L1[38:30], L2[29:21], L3[20:12] */
	for (l = 0; l < 3; l++) {
		uint32_t shift = 39u - l * 9u;
		uint32_t idx = (uint32_t)((gva >> shift) & 0x1ffu);
		uint64_t ent = tbl[idx];
		uint64_t next_pa;
		uint64_t *next_va;

		if (ent & 1ULL) {
			/* Look up virtual address via static? Actually we track small tables via direct mapping */
			next_pa = ent & 0x0000fffffffff000ULL;
			/* For kernel slab pages we keep a linear cache below */
			(void)next_pa;
			return false; /* overridden by cached-node version below */
		}
		next_va = mali_pt_alloc_4k(&m->pt, &next_pa);
		if (next_va == NULL) {
			return false;
		}
		tbl[idx] = (next_pa & 0x0000fffffffff000ULL) | 0x3ULL;
		mali_flush_poc((vm_offset_t)&tbl[idx], 8);
		tbl = next_va;
		tbl_pa = next_pa;
		(void)tbl_pa;
	}
	(void)wr; (void)ex; (void)cached;
	return false;
}

/* Small PT table directory (512 * 4KB = 2MB page tables, plenty for ~1GB GPU VA space) */
#define MALI_MAX_PTS 512u
struct mali_pt_dir {
	uint64_t  pa[MALI_MAX_PTS];
	uint64_t *va[MALI_MAX_PTS];
	uint32_t  count;
};
static struct mali_pt_dir g_mali_ptd;

static uint64_t *
mali_pt_lookup_va(uint64_t pa)
{
	for (uint32_t i = 0; i < g_mali_ptd.count; i++) {
		if (g_mali_ptd.pa[i] == pa) {
			return g_mali_ptd.va[i];
		}
	}
	return NULL;
}

static uint64_t *
mali_pt_new_tbl(struct mali_state *m, uint64_t *out_pa)
{
	uint64_t pa = 0;
	uint64_t *va;

	if (g_mali_ptd.count >= MALI_MAX_PTS) {
		return NULL;
	}
	va = mali_pt_alloc_4k(&m->pt, &pa);
	if (va == NULL) {
		return NULL;
	}
	mali_flush_poc((vm_offset_t)va, 4096);
	g_mali_ptd.pa[g_mali_ptd.count] = pa;
	g_mali_ptd.va[g_mali_ptd.count] = va;
	g_mali_ptd.count++;
	*out_pa = pa;
	return va;
}

static bool
mali_mmu_map_page(struct mali_state *m, uint64_t gva, uint64_t pa,
                  bool wr, bool ex, bool cached)
{
	uint64_t *tbl = m->l0_va;
	uint32_t l, idx;
	uint64_t attr;

	for (l = 0; l < 3; l++) {
		uint32_t shift = 39u - l * 9u;

		idx = (uint32_t)((gva >> shift) & 0x1ffu);
		if (tbl[idx] & 1ULL) {
			uint64_t next_pa = tbl[idx] & 0x0000fffffffff000ULL;

			tbl = mali_pt_lookup_va(next_pa);
			if (tbl == NULL) {
				return false;
			}
		} else {
			uint64_t next_pa = 0;
			uint64_t *next_va = mali_pt_new_tbl(m, &next_pa);

			if (next_va == NULL) {
				return false;
			}
			tbl[idx] = (next_pa & 0x0000fffffffff000ULL) | 0x3ULL;
			mali_flush_poc((vm_offset_t)tbl, 4096);
			tbl = next_va;
		}
	}

	idx = (uint32_t)((gva >> 12) & 0x1ffu);
	/* Lower attributes: Valid+Page(3) | AttrIndx(0=WB, 1=NC) | AP(RO=3, RW=1 << 6) | SH(IS=3<<8 if WB else 0) | AF(1<<10) */
	attr = 0x3ULL | (1ULL << 10) | (1ULL << 6); /* AP[1]=1 (matches io-pgtable-arm) */
	if (cached) {
		attr |= (0ULL << 2) | (3ULL << 8);
	} else {
		attr |= (1ULL << 2) | (0ULL << 8);
	}
	/* AP[2]: bit7=1 for RO */
	if (!wr) {
		attr |= (1ULL << 7);
	}
	/* XN/PXN for non-executable */
	if (!ex) {
		attr |= (1ULL << 54) | (1ULL << 53);
	}
	tbl[idx] = (pa & 0x0000fffffffff000ULL) | attr;
	mali_flush_poc((vm_offset_t)tbl, 4096);
	return true;
}

static void
mali_mmu_unmap_page(struct mali_state *m, uint64_t gva)
{
	uint64_t *tbl = m->l0_va;
	uint32_t l, idx;

	for (l = 0; l < 3; l++) {
		uint32_t shift = 39u - l * 9u;

		idx = (uint32_t)((gva >> shift) & 0x1ffu);
		if (!(tbl[idx] & 1ULL)) {
			return;
		}
		tbl = mali_pt_lookup_va(tbl[idx] & 0x0000fffffffff000ULL);
		if (tbl == NULL) {
			return;
		}
	}
	idx = (uint32_t)((gva >> 12) & 0x1ffu);
	tbl[idx] = 0ULL;
	mali_flush_poc((vm_offset_t)tbl, 4096);
}

static uint64_t
mali_as1_va_alloc(struct mali_state *m, uint64_t sz)
{
	uint64_t need = sz + 0x10000ULL; /* 64 KB guard between BOs */
	uint64_t gva;

	for (uint32_t i = 0; i < MALI_MAX_FREE_VAS; i++) {
		if (g_mali_va_free[i].used && g_mali_va_free[i].size >= need) {
			gva = g_mali_va_free[i].base;
			if (g_mali_va_free[i].size - need >= 0x20000ULL) {
				g_mali_va_free[i].base += need;
				g_mali_va_free[i].size -= need;
			} else {
				g_mali_va_free[i].used = false;
			}
			return gva;
		}
	}
	gva = m->as1_next_gva;
	m->as1_next_gva = gva + need;
	return gva;
}

static void
mali_as1_va_free(struct mali_state *m, uint64_t gva, uint64_t sz)
{
	uint64_t span = sz + 0x10000ULL;

	if (gva + span == m->as1_next_gva) {
		m->as1_next_gva = gva;
		return;
	}
	for (uint32_t i = 0; i < MALI_MAX_FREE_VAS; i++) {
		if (!g_mali_va_free[i].used) {
			g_mali_va_free[i].used = true;
			g_mali_va_free[i].base = gva;
			g_mali_va_free[i].size = span;
			return;
		}
	}
}

static void
mali_fill_status(struct mali_state *m, struct darwin_mali_status *st)
{
	volatile uint64_t *uio_out = (volatile uint64_t *)(m->uio_va + 0x1000u);
	uint32_t cnt = 0;

	mali_flush_poc((vm_offset_t)m->csg_out, 64);
	mali_flush_poc((vm_offset_t)m->cs_out, 256);
	mali_flush_poc(m->uio_va + 0x1000u, 64);
	for (uint32_t i = 0; i < MALI_MAX_BOS; i++) {
		if (g_mali_bos[i].used) {
			cnt++;
		}
	}
	memset(st, 0, sizeof(*st));
	st->ep_cur = m->csg_out[4];
	st->ep_req = m->csg_out[5];
	st->csg_state = m->csg_out[6];
	st->cs_fault = m->cs_out[32];
	st->cs_fatal = m->cs_out[33];
	st->as1_fault = mali_rd(m->regs, M_AS_FAULTSTATUS(1));
	st->mmu_rawstat = mali_rd(m->regs, M_MMU_INT_RAWSTAT);
	st->shader_ready = mali_rd(m->regs, M_SHADER_READY_LO);
	st->ring_insert = m->ring_insert;
	st->ring_extract = uio_out[0];
	st->as1_fault_addr = ((uint64_t)mali_rd(m->regs, M_AS_FAULTADDR_HI(1)) << 32) |
	    mali_rd(m->regs, M_AS_FAULTADDR_LO(1));
	st->bo_count = cnt;
}

/* Ensure CSG0 has all requested endpoints granted (default 0x10808: Tiler+Frag+Compute) & active. */
static void
mali_ensure_csg_eps(struct mali_state *m, uint32_t need_mask, bool force_cycle)
{
	uint32_t i, gack0;

	mali_flush_poc((vm_offset_t)m->csg_out, 64);
	if (!force_cycle && (m->csg_out[4] & need_mask) == need_mask && m->csg_out[6] != 0u) {
		return;
	}
	/* Clear stale AS1 fault if any before restarting CSG0 */
	if (mali_rd(m->regs, M_AS_FAULTSTATUS(1)) != 0u) {
		mali_wr(m->regs, M_MMU_INT_CLEAR, 0xffffffffu);
		mali_wr(m->regs, M_AS_COMMAND(1), M_AS_CMD_UNLOCK);
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	/* Ensure shader cores + tiler are powered ON */
	mali_wr(m->regs, M_SHADER_PWRON_LO, m->shader_present);
	mali_wr(m->regs, M_TILER_PWRON_LO, 1u);
	for (i = 0; i < 30; i++) {
		if ((mali_rd(m->regs, M_SHADER_READY_LO) & m->shader_present) == m->shader_present &&
		    (mali_rd(m->regs, M_TILER_READY_LO) & 1u) != 0u) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	for (uint32_t attempt = 0; attempt < 2; attempt++) {
		/* TERMINATE (0) */
		m->csg_in[0] = 0u;
		mali_flush_poc((vm_offset_t)m->csg_in, 64);
		mali_flush_poc((vm_offset_t)m->glb_out, 64);
		m->glb_in[2] = m->glb_out[2] ^ 1u;
		mali_flush_poc((vm_offset_t)m->glb_in, 64);
		mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);
		for (i = 0; i < 50; i++) {
			mali_flush_poc((vm_offset_t)m->csg_out, 64);
			if ((m->csg_out[0] & 7u) == 0u) {
				break;
			}
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		/* Re-START | EP_CFG (0x11) with full ep_req */
		mali_flush_poc((vm_offset_t)m->csg_out, 64);
		gack0 = m->csg_out[0];
		m->csg_in[13] = (8u) | (8u << 8) | (1u << 16) | (1u << 28);
		m->csg_in[0] = (gack0 & ~(7u | (1u << 4))) | 1u | ((~gack0) & (1u << 4));
		m->csg_in[2] = m->csg_out[2] ^ 1u;
		mali_flush_poc((vm_offset_t)m->csg_in, 128);
		mali_flush_poc((vm_offset_t)m->glb_out, 64);
		m->glb_in[2] = m->glb_out[2] ^ 1u;
		mali_flush_poc((vm_offset_t)m->glb_in, 64);
		mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);
		mali_wr(m->regs, M_CSF_DOORBELL(1), 1u);
		for (i = 0; i < 100; i++) {
			mali_flush_poc((vm_offset_t)m->csg_out, 64);
			if ((m->csg_out[4] & need_mask) == need_mask && m->csg_out[6] != 0u) {
				return;
			}
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		/* Follow up with STATUS_UPDATE (bit 5) to latch endpoint grant */
		mali_flush_poc((vm_offset_t)m->csg_out, 64);
		gack0 = m->csg_out[0];
		m->csg_in[0] = (m->csg_in[0] & ~(1u << 5)) | ((~gack0) & (1u << 5));
		mali_flush_poc((vm_offset_t)m->csg_in, 64);
		mali_flush_poc((vm_offset_t)m->glb_out, 64);
		m->glb_in[2] = m->glb_out[2] ^ 1u;
		mali_flush_poc((vm_offset_t)m->glb_in, 64);
		mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);
		for (i = 0; i < 50; i++) {
			mali_flush_poc((vm_offset_t)m->csg_out, 64);
			if ((m->csg_out[4] & need_mask) == need_mask && m->csg_out[6] != 0u) {
				return;
			}
			delay_for_interval(1, NSEC_PER_MSEC);
		}
	}
}

static int
mali_dev_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return g_mali.cs0_ready ? 0 : ENXIO;
}

static int
mali_dev_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
mali_dev_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flags, __unused struct proc *p)
{
	struct mali_state *m = &g_mali;
	int err = 0;

	if (!m->cs0_ready) {
		return ENXIO;
	}

	switch (cmd) {
	case DARWIN_MALI_IOC_QUERY_CAPS: {
		struct darwin_mali_caps *out = (struct darwin_mali_caps *)data;

		memset(out, 0, sizeof(*out));
		out->gpu_id = m->gpu_id;
		out->gpu_arch = (m->gpu_id >> 28) & 0xfu;
		out->l2_features = m->l2_features;
		out->mmu_features = m->mmu_features;
		out->csf_id = m->csf_id;
		out->glb_version = m->glb_version;
		out->shader_present = m->shader_present;
		out->shader_present_hi = m->shader_present_hi;
		out->l2_present = m->l2_present;
		out->coherency_protocol = M_COH_NONE;
		out->csg_slot_count = m->csg_slot_count;
		out->cs_slot_count = m->cs_slot_count;
		out->cs_features = m->cs_features;
		out->suspend_size = m->suspend_size;
		out->va_bits = m->va_bits;
		return 0;
	}
	case DARWIN_MALI_IOC_BO_ALLOC: {
		struct darwin_mali_bo_alloc *req = (struct darwin_mali_bo_alloc *)data;
		uint64_t sz;
		uint32_t slot = MALI_MAX_BOS;
		vm_offset_t kva = 0;
		uint64_t gva;
		struct mali_state as1_m = { 0 };
		bool wr, ex, cached;

		if (req->size == 0 || req->size > MALI_MAX_BO_SIZE) {
			return EINVAL;
		}
		sz = (uint64_t)round_page((size_t)req->size);
		wr = (req->flags & DARWIN_MALI_BO_WR) != 0;
		ex = (req->flags & DARWIN_MALI_BO_EX) != 0;
		cached = (req->flags & DARWIN_MALI_BO_CACHED) != 0;

		if (!mali_alloc_zero((size_t)sz, &kva)) {
			return ENOMEM;
		}
		mali_flush_poc(kva, (size_t)sz);

		lck_mtx_lock(&g_mali_lock);
		for (uint32_t i = 0; i < MALI_MAX_BOS; i++) {
			if (!g_mali_bos[i].used) {
				slot = i;
				break;
			}
		}
		if (slot >= MALI_MAX_BOS) {
			lck_mtx_unlock(&g_mali_lock);
			kmem_free(kernel_map, kva, (vm_size_t)sz);
			return ENOMEM;
		}
		gva = mali_as1_va_alloc(m, sz);
		as1_m.l0_va = m->as1_l0_va;
		as1_m.l0_pa = m->as1_l0_pa;
		as1_m.pt = m->pt;
		for (uint64_t off = 0; off < sz; off += 4096ULL) {
			if (!mali_mmu_map_page(&as1_m, gva + off, kvtophys(kva + (vm_offset_t)off),
			    wr, ex, cached)) {
				for (uint64_t u = 0; u < off; u += 4096ULL) {
					mali_mmu_unmap_page(&as1_m, gva + u);
				}
				mali_as1_va_free(m, gva, sz);
				m->pt = as1_m.pt;
				lck_mtx_unlock(&g_mali_lock);
				kmem_free(kernel_map, kva, (vm_size_t)sz);
				return ENOMEM;
			}
		}
		m->pt = as1_m.pt;
		mali_wr(m->regs, M_AS_COMMAND(1), M_AS_CMD_FLUSH_MEM);
		delay_for_interval(50, NSEC_PER_USEC);

		g_mali_bos[slot].used = true;
		g_mali_bos[slot].surf = NULL;
		g_mali_bos[slot].kva = kva;
		g_mali_bos[slot].size = sz;
		g_mali_bos[slot].gpu_va = gva;
		g_mali_bos[slot].flags = req->flags;
		req->size = sz;
		req->handle = slot + 1u;
		req->gpu_va = gva;
		lck_mtx_unlock(&g_mali_lock);
		return 0;
	}
	case DARWIN_MALI_IOC_BO_FREE: {
		struct darwin_mali_bo_free *req = (struct darwin_mali_bo_free *)data;
		uint32_t idx;
		vm_offset_t kva;
		uint64_t sz, gva;
		struct mali_state as1_m = { 0 };

		if (req->handle == 0 || req->handle > MALI_MAX_BOS) {
			return EINVAL;
		}
		idx = req->handle - 1u;
		lck_mtx_lock(&g_mali_lock);
		if (!g_mali_bos[idx].used) {
			lck_mtx_unlock(&g_mali_lock);
			return ENOENT;
		}
		void *surf = g_mali_bos[idx].surf;
		kva = g_mali_bos[idx].kva;
		sz = g_mali_bos[idx].size;
		gva = g_mali_bos[idx].gpu_va;
		g_mali_bos[idx].used = false;
		g_mali_bos[idx].surf = NULL;
		g_mali_bos[idx].kva = 0;
		as1_m.l0_va = m->as1_l0_va;
		as1_m.l0_pa = m->as1_l0_pa;
		for (uint64_t off = 0; off < sz; off += 4096ULL) {
			mali_mmu_unmap_page(&as1_m, gva + off);
		}
		mali_as1_va_free(m, gva, sz);
		mali_wr(m->regs, M_AS_COMMAND(1), M_AS_CMD_FLUSH_MEM);
		delay_for_interval(50, NSEC_PER_USEC);
		lck_mtx_unlock(&g_mali_lock);
		if (surf != NULL) {
			MiniIOSurfaceMaliRelease(surf);
		} else {
			kmem_free(kernel_map, kva, (vm_size_t)sz);
		}
		return 0;
	}
	case DARWIN_MALI_IOC_BO_WRITE:
	case DARWIN_MALI_IOC_BO_READ: {
		struct darwin_mali_bo_rw *req = (struct darwin_mali_bo_rw *)data;
		uint32_t idx;

		if (req->handle == 0 || req->handle > MALI_MAX_BOS || req->size == 0) {
			return EINVAL;
		}
		idx = req->handle - 1u;
		lck_mtx_lock(&g_mali_lock);
		if (!g_mali_bos[idx].used) {
			lck_mtx_unlock(&g_mali_lock);
			return ENOENT;
		}
		if (req->offset > g_mali_bos[idx].size ||
		    (uint64_t)req->size > g_mali_bos[idx].size - req->offset) {
			lck_mtx_unlock(&g_mali_lock);
			return EINVAL;
		}
		if (cmd == DARWIN_MALI_IOC_BO_WRITE) {
			err = copyin((user_addr_t)req->user_ptr,
			    (void *)(g_mali_bos[idx].kva + (vm_offset_t)req->offset), req->size);
			if (err == 0) {
				mali_flush_poc(g_mali_bos[idx].kva + (vm_offset_t)req->offset, req->size);
			}
		} else {
			mali_flush_poc(g_mali_bos[idx].kva + (vm_offset_t)req->offset, req->size);
			err = copyout((const void *)(g_mali_bos[idx].kva + (vm_offset_t)req->offset),
			    (user_addr_t)req->user_ptr, req->size);
		}
		lck_mtx_unlock(&g_mali_lock);
		return err;
	}
	case DARWIN_MALI_IOC_SUBMIT: {
		struct darwin_mali_submit *req = (struct darwin_mali_submit *)data;
		uint8_t kcmds[8192];
		uint32_t n = req->cmds_bytes;
		uint32_t timeout_ms = req->timeout_ms ? req->timeout_ms : 1000u;
		uint64_t woff, first, target_ins;
		volatile uint64_t *uio_in, *uio_out;
		volatile uint32_t *sync_p = NULL;
		uint64_t sync_kva = 0;
		uint32_t waited_us = 0;
		uint64_t ext = 0;
		bool done = false;

		if (n == 0 || n > sizeof(kcmds) || (n & 7u) != 0) {
			return EINVAL;
		}
		err = copyin((user_addr_t)req->cmds_ptr, kcmds, n);
		if (err != 0) {
			return err;
		}

		lck_mtx_lock(&g_mali_lock);
		mali_ensure_csg_eps(m, DARWIN_MALI_EP_ALL, false);
		if ((m->csg_out[4] & DARWIN_MALI_EP_ALL) != DARWIN_MALI_EP_ALL || m->csg_out[6] == 0u) {
			lck_mtx_unlock(&g_mali_lock);
			return EAGAIN;
		}
		if (req->sync_handle != 0) {
			if (req->sync_handle > MALI_MAX_BOS || !g_mali_bos[req->sync_handle - 1u].used ||
			    (req->sync_offset & 3u) != 0 ||
			    (uint64_t)req->sync_offset + 4ULL > g_mali_bos[req->sync_handle - 1u].size) {
				lck_mtx_unlock(&g_mali_lock);
				return EINVAL;
			}
			sync_kva = g_mali_bos[req->sync_handle - 1u].kva + req->sync_offset;
			sync_p = (volatile uint32_t *)sync_kva;
		}

		uio_in = (volatile uint64_t *)(m->uio_va + 0x0000u);
		uio_out = (volatile uint64_t *)(m->uio_va + 0x1000u);

		woff = m->ring_insert % m->ring_size;
		first = m->ring_size - woff;
		if (first > n) {
			first = n;
		}
		memcpy((void *)(m->ring_va + (vm_offset_t)woff), kcmds, (size_t)first);
		mali_flush_poc(m->ring_va + (vm_offset_t)woff, (size_t)first);
		if (first < n) {
			memcpy((void *)m->ring_va, kcmds + first, (size_t)(n - first));
			mali_flush_poc(m->ring_va, (size_t)(n - first));
		}

		target_ins = m->ring_insert + n;
		m->ring_insert = target_ins;
		uio_in[0] = target_ins;
		mali_flush_poc(m->uio_va, 64);

		/* Ring CS0 doorbell (via CSG0 doorbell_req bit 0 + GLB doorbell_req bit 0 + hw DB0/DB1) */
		mali_flush_poc((vm_offset_t)m->csg_out, 64);
		mali_flush_poc((vm_offset_t)m->glb_out, 64);
		m->csg_in[2] = m->csg_out[2] ^ 1u;
		mali_flush_poc((vm_offset_t)m->csg_in, 64);
		m->glb_in[2] = m->glb_out[2] ^ 1u;
		mali_flush_poc((vm_offset_t)m->glb_in, 64);
		mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);
		mali_wr(m->regs, M_CSF_DOORBELL(1), 1u);

		while (waited_us < timeout_ms * 1000u) {
			mali_flush_poc(m->uio_va + 0x1000u, 64);
			ext = uio_out[0];
			if (sync_p != NULL) {
				mali_flush_poc((vm_offset_t)sync_kva, 64);
				if (*sync_p == req->sync_value && ext >= target_ins) {
					done = true;
					break;
				}
			} else if (ext >= target_ins) {
				done = true;
				break;
			}
			delay_for_interval(50, NSEC_PER_USEC);
			waited_us += 50u;
		}
		mali_flush_poc((vm_offset_t)m->cs_out, 256);
		req->elapsed_us = waited_us;
		req->extract = ext;
		req->target_insert = target_ins;
		req->cs_fault = m->cs_out[32];
		req->cs_fatal = m->cs_out[33];
		req->as1_fault = mali_rd(m->regs, M_AS_FAULTSTATUS(1));
		req->mmu_rawstat = mali_rd(m->regs, M_MMU_INT_RAWSTAT);
		lck_mtx_unlock(&g_mali_lock);
		return done ? 0 : ETIMEDOUT;
	}
	case DARWIN_MALI_IOC_BO_IMPORT_SURF: {
		struct darwin_mali_bo_surface *req = (struct darwin_mali_bo_surface *)data;
		uint64_t kva = 0, raw_sz = 0, sz = 0, gva = 0;
		uint32_t w = 0, h = 0, bpr = 0, fmt = 0, slot = MALI_MAX_BOS;
		bool ro = false, wr;
		void *surf;
		struct mali_state as1_m = { 0 };

		if (req->surface_id == 0) {
			return EINVAL;
		}
		surf = MiniIOSurfaceMaliAcquire(req->surface_id, &kva, &raw_sz, &w, &h, &bpr, &fmt, &ro);
		if (surf == NULL) {
			return ENOENT;
		}
		if (raw_sz == 0 || raw_sz > MALI_MAX_BO_SIZE) {
			MiniIOSurfaceMaliRelease(surf);
			return EINVAL;
		}
		sz = (uint64_t)round_page((size_t)raw_sz);
		wr = ((req->flags & DARWIN_MALI_BO_WR) != 0) && !ro;
		/* Surface pixels are cached normal RAM; clean CPU writes out before GPU touches them */
		if (kva != 0) {
			mali_flush_poc((vm_offset_t)kva, (size_t)raw_sz);
		}
		lck_mtx_lock(&g_mali_lock);
		for (uint32_t i = 0; i < MALI_MAX_BOS; i++) {
			if (!g_mali_bos[i].used) {
				slot = i;
				break;
			}
		}
		if (slot >= MALI_MAX_BOS) {
			lck_mtx_unlock(&g_mali_lock);
			MiniIOSurfaceMaliRelease(surf);
			return ENOMEM;
		}
		gva = mali_as1_va_alloc(m, sz);
		as1_m.l0_va = m->as1_l0_va;
		as1_m.l0_pa = m->as1_l0_pa;
		as1_m.pt = m->pt;
		for (uint64_t off = 0; off < sz; off += 4096ULL) {
			uint64_t seg_len = 0;
			uint64_t pa = MiniIOSurfaceMaliPhys(surf, off < raw_sz ? off : raw_sz - 1u, &seg_len);

			if (pa == 0 || !mali_mmu_map_page(&as1_m, gva + off, pa & ~0xfffULL, wr, false, false)) {
				for (uint64_t u = 0; u < off; u += 4096ULL) {
					mali_mmu_unmap_page(&as1_m, gva + u);
				}
				mali_as1_va_free(m, gva, sz);
				m->pt = as1_m.pt;
				lck_mtx_unlock(&g_mali_lock);
				MiniIOSurfaceMaliRelease(surf);
				return ENOMEM;
			}
		}
		m->pt = as1_m.pt;
		mali_wr(m->regs, M_AS_COMMAND(1), M_AS_CMD_FLUSH_MEM);
		delay_for_interval(50, NSEC_PER_USEC);
		g_mali_bos[slot].used = true;
		g_mali_bos[slot].surf = surf;
		g_mali_bos[slot].kva = (vm_offset_t)kva;
		g_mali_bos[slot].size = sz;
		g_mali_bos[slot].gpu_va = gva;
		g_mali_bos[slot].flags = (wr ? DARWIN_MALI_BO_WR : 0u) | DARWIN_MALI_BO_SURFACE;
		req->handle = slot + 1u;
		req->width = w;
		req->height = h;
		req->bytes_per_row = bpr;
		req->pixel_format = fmt;
		req->size = sz;
		req->gpu_va = gva;
		lck_mtx_unlock(&g_mali_lock);
		return 0;
	}
	case DARWIN_MALI_IOC_BO_SYNC: {
		struct darwin_mali_bo_sync *req = (struct darwin_mali_bo_sync *)data;
		uint32_t idx;
		uint64_t len;

		if (req->handle == 0 || req->handle > MALI_MAX_BOS) {
			return EINVAL;
		}
		idx = req->handle - 1u;
		lck_mtx_lock(&g_mali_lock);
		if (!g_mali_bos[idx].used) {
			lck_mtx_unlock(&g_mali_lock);
			return ENOENT;
		}
		len = req->size ? req->size : g_mali_bos[idx].size;
		if (req->offset > g_mali_bos[idx].size || len > g_mali_bos[idx].size - req->offset) {
			lck_mtx_unlock(&g_mali_lock);
			return EINVAL;
		}
		if (g_mali_bos[idx].kva != 0) {
			mali_flush_poc(g_mali_bos[idx].kva + (vm_offset_t)req->offset, (size_t)len);
		}
		lck_mtx_unlock(&g_mali_lock);
		return 0;
	}
	case DARWIN_MALI_IOC_RESET_CSG: {
		struct darwin_mali_status *out = (struct darwin_mali_status *)data;

		lck_mtx_lock(&g_mali_lock);
		mali_ensure_csg_eps(m, DARWIN_MALI_EP_ALL, true);
		mali_fill_status(m, out);
		lck_mtx_unlock(&g_mali_lock);
		return 0;
	}
	case DARWIN_MALI_IOC_STATUS: {
		struct darwin_mali_status *out = (struct darwin_mali_status *)data;

		lck_mtx_lock(&g_mali_lock);
		mali_fill_status(m, out);
		lck_mtx_unlock(&g_mali_lock);
		return 0;
	}
	default:
		return ENOTTY;
	}
}

static const struct cdevsw mali_cdevsw = {
	.d_open = mali_dev_open, .d_close = mali_dev_close,
	.d_read = eno_rdwrt, .d_write = eno_rdwrt,
	.d_ioctl = mali_dev_ioctl, .d_stop = eno_stop, .d_reset = eno_reset,
	.d_select = eno_select, .d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static bool
mali_gpueb_power_on(void)
{
	vm_offset_t gpr_va = ml_io_map((vm_offset_t)GPUEB_GPR_PHYS, 0x64);
	vm_offset_t mctl = ml_io_map((vm_offset_t)GPUEB_MBOX_CTL_PHYS, 0x80);
	vm_offset_t mmem = ml_io_map((vm_offset_t)GPUEB_MBOX_MEM_PHYS, 0x280);
	volatile uint32_t *tx, *rx;
	uint32_t magic, wait_ms, rbit = 0;

	if (gpr_va == 0 || mctl == 0 || mmem == 0) {
		return false;
	}
	magic = *(volatile uint32_t *)(gpr_va + 13u * 4u);
	if (magic == 0) {
		darwin_say("mali: mt6899: gpueb magic=0!\n");
		return false;
	}
	tx = (volatile uint32_t *)(mmem + 4u * 4u);
	rx = (volatile uint32_t *)(mmem + 58u * 4u);
	tx[0] = magic; tx[1] = 6u; tx[2] = 0; tx[3] = 0;
	tx[4] = 1u;    tx[5] = 0;  tx[6] = 0; tx[7] = 0;
	__asm__ volatile("dsb sy" ::: "memory");
	*(volatile uint32_t *)(mctl + 0x04) = (1u << 1);
	__asm__ volatile("dsb sy" ::: "memory");
	for (wait_ms = 0; wait_ms < 500; wait_ms++) {
		rbit = *(volatile uint32_t *)(mctl + 0x78);
		if (rbit & (1u << 1)) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	darwin_say("mali: mt6899: gpueb pwr_on wait=%ums recv=%#x rx=%#x,%#x,%#x\n",
	    wait_ms, rbit, rx[0], rx[1], rx[4]);
	if (rbit & (1u << 1)) {
		*(volatile uint32_t *)(mctl + 0x74) = (1u << 1);
		return rx[0] == 0;
	}
	return false;
}

static void mali_run_tri_test(struct mali_state *m, bool via_usb);

static void
darwin_mali_mt6899_init(void)
{
	uint32_t ask = 0;
	struct mali_state *m = &g_mali;
	const uint8_t *fw;
	uint64_t fw_size = 0;
	uint32_t magic, hdr_end, p, gpu_id, l2f, mmuf, csfid, sh_lo, l2_lo;
	uint32_t i, irq = 0, va_bits;
	uint64_t memattr, transcfg, transtab;
	uint32_t glb_ver, glb_feat, glb_in, glb_out, glb_gnum, glb_gstr;

	(void)mali_map_4k;

	if (darwin_board()->soc == NULL || strcmp(darwin_board()->soc, "mt6899") != 0) {
		return;
	}
	if (!PE_parse_boot_argn("mali_boot", &ask, sizeof(ask)) || ask == 0) {
		return;
	}

	darwin_say("mali: mt6899: === CSF v3.6 MCU BOOT ===\n");
	m->regs = ml_io_map((vm_offset_t)MALI_PHYS, MALI_SIZE);
	if (m->regs == 0) {
		darwin_say("mali: mt6899: failed to map 0x13000000\n");
		return;
	}
	if (mali_rd(m->regs, M_GPU_ID) == 0) {
		if (!mali_gpueb_power_on()) {
			darwin_say("mali: mt6899: GPUEB power-on failed\n");
			return;
		}
	}

	gpu_id = mali_rd(m->regs, M_GPU_ID);
	l2f = mali_rd(m->regs, M_L2_FEATURES);
	mmuf = mali_rd(m->regs, M_MMU_FEATURES);
	csfid = mali_rd(m->regs, M_CSF_ID);
	sh_lo = mali_rd(m->regs, M_SHADER_PRESENT_LO);
	l2_lo = mali_rd(m->regs, M_L2_PRESENT_LO);
	m->gpu_id = gpu_id;
	m->l2_features = l2f;
	m->mmu_features = mmuf;
	m->csf_id = csfid;
	m->shader_present = sh_lo;
	m->shader_present_hi = mali_rd(m->regs, M_SHADER_PRESENT_HI);
	m->l2_present = l2_lo;
	darwin_say("mali: mt6899: GPU_ID=%#x L2=%#x MMU=%#x CSF=%#x SH=%#x L2P=%#x COH_F=%#x\n",
	    gpu_id, l2f, mmuf, csfid, sh_lo, l2_lo, mali_rd(m->regs, M_COHERENCY_FEATURES));
	if (gpu_id == 0 || gpu_id == 0xffffffffu) {
		return;
	}

	/* Load mali_csffw.bin */
	fw = darwin_image_file("fw", "mali_csffw.bin", &fw_size, NULL);
	if (fw == NULL || fw_size < 20) {
		darwin_say("mali: mt6899: mali_csffw.bin missing!\n");
		return;
	}
	memcpy(&magic, fw + 0, 4);
	memcpy(&hdr_end, fw + 16, 4);
	if (magic != M_FW_MAGIC || hdr_end > fw_size) {
		darwin_say("mali: mt6899: bad fw hdr magic=%#x end=%#x sz=%llu\n",
		    magic, hdr_end, (unsigned long long)fw_size);
		return;
	}

	/* Soft-reset GPU */
	mali_wr(m->regs, M_GPU_INT_CLEAR, 0xffffffffu);
	mali_wr(m->regs, M_GPU_INT_MASK, 0);
	mali_wr(m->regs, M_JOB_INT_MASK, 0);
	mali_wr(m->regs, M_MMU_INT_MASK, 0);
	mali_wr(m->regs, M_GPU_CMD, M_GPU_SOFT_RESET);
	for (i = 0; i < 100; i++) {
		irq = mali_rd(m->regs, M_GPU_INT_RAWSTAT);
		if (irq & M_IRQ_RESET_COMPLETED) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	mali_wr(m->regs, M_GPU_INT_CLEAR, 0xffffffffu);
	mali_wr(m->regs, M_COHERENCY_PROTOCOL, M_COH_NONE);
	darwin_say("mali: mt6899: soft_reset %ums irq=%#x coh=%u\n",
	    i, irq, mali_rd(m->regs, M_COHERENCY_PROTOCOL));

	/* Power on L2 cache, all 8 shader cores, and tiler (so CSF compute endpoints are ready!) */
	mali_wr(m->regs, M_L2_PWRON_LO, l2_lo ? l2_lo : 1u);
	for (i = 0; i < 100; i++) {
		if ((mali_rd(m->regs, M_L2_READY_LO) & (l2_lo ? l2_lo : 1u)) == (l2_lo ? l2_lo : 1u)) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	mali_wr(m->regs, M_SHADER_PWRON_LO, sh_lo);
	mali_wr(m->regs, M_TILER_PWRON_LO, 1u);
	for (i = 0; i < 100; i++) {
		if ((mali_rd(m->regs, M_SHADER_READY_LO) & sh_lo) == sh_lo &&
		    (mali_rd(m->regs, M_TILER_READY_LO) & 1u) == 1u) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	darwin_say("mali: mt6899: PWR ready %ums (L2=%#x SH=%#x TILER=%#x)\n",
	    i, mali_rd(m->regs, M_L2_READY_LO),
	    mali_rd(m->regs, M_SHADER_READY_LO),
	    mali_rd(m->regs, M_TILER_READY_LO));

	/* Allocate L0 page table for AS0 (CSF MCU) */
	g_mali_ptd.count = 0;
	m->l0_va = mali_pt_new_tbl(m, &m->l0_pa);
	if (m->l0_va == NULL) {
		darwin_say("mali: mt6899: L0 PT alloc failed\n");
		return;
	}

	/* Parse & map all non-protected IFACE sections from mali_csffw.bin */
	p = 20;
	while (p + 4 <= hdr_end) {
		uint32_t eh = 0, etype, esize;

		memcpy(&eh, fw + p, 4);
		etype = eh & 0xffu;
		esize = (eh >> 8) & 0xffu;
		if (esize < 4 || p + esize > hdr_end) {
			break;
		}
		if (etype == 0 && esize >= 24) {
			uint32_t flags = 0, va_s = 0, va_e = 0, d_s = 0, d_e = 0;
			uint32_t sec_sz, dlen;
			bool is_wr, is_ex, is_cached, is_shared;
			vm_offset_t mem_va = 0;

			memcpy(&flags, fw + p + 4, 4);
			memcpy(&va_s,  fw + p + 8, 4);
			memcpy(&va_e,  fw + p + 12, 4);
			memcpy(&d_s,   fw + p + 16, 4);
			memcpy(&d_e,   fw + p + 20, 4);
			if (flags & M_FW_PROT) {
				darwin_say("mali: mt6899: skip PROT sec %#x..%#x\n", va_s, va_e);
				p += esize;
				continue;
			}
			sec_sz = va_e - va_s;
			dlen = d_e - d_s;
			is_wr = (flags & M_FW_WR) != 0;
			is_ex = (flags & M_FW_EX) != 0;
			is_shared = (flags & M_FW_SHARED) != 0;
			is_cached = !is_shared && ((flags & M_FW_CM_MASK) == M_FW_CM_CACHED);

			if (!mali_alloc_zero(sec_sz, &mem_va)) {
				darwin_say("mali: mt6899: alloc sec %#x (%u B) failed\n", va_s, sec_sz);
				return;
			}
			if (dlen > 0 && d_e <= fw_size && dlen <= sec_sz) {
				memcpy((void *)mem_va, fw + d_s, dlen);
			}
			mali_flush_poc(mem_va, sec_sz);

			for (uint32_t off = 0; off < sec_sz; off += 4096u) {
				uint64_t pa = kvtophys(mem_va + off);

				if (!mali_mmu_map_page(m, (uint64_t)va_s + off, pa,
				    is_wr, is_ex, is_cached)) {
					darwin_say("mali: mt6899: map failed va=%#x\n", va_s + off);
					return;
				}
			}
			if (is_shared) {
				m->shared_va = mem_va;
				m->shared_gpu_va = va_s;
				m->shared_size = sec_sz;
			}
			darwin_say("mali: mt6899: mapped %#08x..%#08x (%uK) d=%#x f=%#x%s\n",
			    va_s, va_e, sec_sz >> 10, dlen, flags, is_shared ? " SHARED" : "");
		}
		p += esize;
	}

	if (m->shared_va == 0) {
		darwin_say("mali: mt6899: no SHARED section found!\n");
		return;
	}

	/* Enable AS0 (exact panthor_mmu.c mair_to_memattr for AttrIndx 0=WB/SH_CPU_INNER, 1=NC) */
	va_bits = mmuf & 0xffu;
	if (va_bits == 0 || va_bits > 48) {
		va_bits = 48;
	}
	m->va_bits = va_bits;
	memattr = 0x9fULL | (0x4cULL << 8);
	transcfg = (2ULL << 24) | (1ULL << 30) | 6ULL | ((uint64_t)(55u - va_bits) << 6);
	transtab = m->l0_pa;

	mali_wr(m->regs, M_AS_COMMAND(0), M_AS_CMD_FLUSH_MEM);
	delay_for_interval(1, NSEC_PER_MSEC);
	mali_wr(m->regs, M_AS_TRANSTAB_LO(0), (uint32_t)transtab);
	mali_wr(m->regs, M_AS_TRANSTAB_HI(0), (uint32_t)(transtab >> 32));
	mali_wr(m->regs, M_AS_MEMATTR_LO(0), (uint32_t)memattr);
	mali_wr(m->regs, M_AS_MEMATTR_HI(0), (uint32_t)(memattr >> 32));
	mali_wr(m->regs, M_AS_TRANSCFG_LO(0), (uint32_t)transcfg);
	mali_wr(m->regs, M_AS_TRANSCFG_HI(0), (uint32_t)(transcfg >> 32));
	mali_wr(m->regs, M_AS_COMMAND(0), M_AS_CMD_UPDATE);
	for (i = 0; i < 50; i++) {
		if ((mali_rd(m->regs, M_AS_STATUS(0)) & 1u) == 0) {
			break;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	{
		uint64_t *l1 = mali_pt_lookup_va(m->l0_va[0] & 0x0000fffffffff000ULL);
		uint64_t *l2 = l1 ? mali_pt_lookup_va(l1[0] & 0x0000fffffffff000ULL) : NULL;
		uint64_t *l3 = l2 ? mali_pt_lookup_va(l2[0] & 0x0000fffffffff000ULL) : NULL;

		mali_say("mali: mt6899: AS0 pt L0=%#llx L1=%#llx L2=%#llx L3=%#llx\n",
		    (unsigned long long)m->l0_va[0],
		    (unsigned long long)(l1 ? l1[0] : 0),
		    (unsigned long long)(l2 ? l2[0] : 0),
		    (unsigned long long)(l3 ? l3[0] : 0));
	}
	mali_say("mali: mt6899: AS0 enabled (pts=%u va_bits=%u ttbr=%#llx tcfg=%#llx mema=%#llx st=%#x)\n",
	    g_mali_ptd.count, va_bits, (unsigned long long)transtab,
	    (unsigned long long)transcfg, (unsigned long long)memattr,
	    mali_rd(m->regs, M_AS_STATUS(0)));

	/* Clear IRQs and boot CSF v3.6 MCU! */
	mali_wr(m->regs, M_JOB_INT_CLEAR, 0xffffffffu);
	mali_wr(m->regs, M_MMU_INT_CLEAR, 0xffffffffu);
	mali_wr(m->regs, M_GPU_INT_CLEAR, 0xffffffffu);
	mali_wr(m->regs, M_JOB_INT_MASK, 0xffffffffu);
	mali_wr(m->regs, M_MMU_INT_MASK, 0xffffffffu);

	mali_wr(m->regs, M_MCU_CONTROL, M_MCU_CTL_AUTO);
	for (i = 0; i < 500; i++) {
		uint32_t jraw = mali_rd(m->regs, M_JOB_INT_RAWSTAT);
		uint32_t mraw = mali_rd(m->regs, M_MMU_INT_RAWSTAT);

		if (jraw & M_JOB_INT_GLOBAL_IF) {
			m->fw_booted = true;
			break;
		}
		if (mraw != 0 || mali_rd(m->regs, M_MCU_STATUS) == 3u) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}

	darwin_say("mali: mt6899: MCU wait=%ums booted=%u status=%u job=%#x mmu=%#x gpu=%#x sh=%#x\n",
	    i, (unsigned)m->fw_booted, mali_rd(m->regs, M_MCU_STATUS),
	    mali_rd(m->regs, M_JOB_INT_RAWSTAT),
	    mali_rd(m->regs, M_MMU_INT_RAWSTAT),
	    mali_rd(m->regs, M_GPU_INT_RAWSTAT),
	    mali_rd(m->regs, M_SHADER_READY_LO));

	if (!m->fw_booted) {
		mali_say("mali: mt6899: fault as0_fst=%#x addr=%#x%08x ext=%#x%08x as0_st=%#x gpu_flt=%#x\n",
		    mali_rd(m->regs, M_AS_FAULTSTATUS(0)),
		    mali_rd(m->regs, M_AS_FAULTADDR_HI(0)),
		    mali_rd(m->regs, M_AS_FAULTADDR_LO(0)),
		    mali_rd(m->regs, M_AS_BASE(0) + 0x3cu),
		    mali_rd(m->regs, M_AS_BASE(0) + 0x38u),
		    mali_rd(m->regs, M_AS_STATUS(0)),
		    mali_rd(m->regs, M_GPU_FAULT_STATUS));
		return;
	}

	/* Invalidate CPU cache on shared section before reading GLB control block */
	mali_flush_poc(m->shared_va, m->shared_size);
	glb_ver  = *(volatile uint32_t *)(m->shared_va + 0x00);
	glb_feat = *(volatile uint32_t *)(m->shared_va + 0x04);
	glb_in   = *(volatile uint32_t *)(m->shared_va + 0x08);
	glb_out  = *(volatile uint32_t *)(m->shared_va + 0x0c);
	glb_gnum = *(volatile uint32_t *)(m->shared_va + 0x10);
	glb_gstr = *(volatile uint32_t *)(m->shared_va + 0x14);
	m->glb_version = glb_ver;
	m->csg_slot_count = glb_gnum;
	darwin_say("mali: mt6899: GLB ver=%#x feat=%#x in=%#x out=%#x groups=%u stride=%#x\n",
	    glb_ver, glb_feat, glb_in, glb_out, glb_gnum, glb_gstr);

	/* Live 2-way handshake: toggle GLB_PING + ring CSF doorbell 0! */
	if (glb_in >= m->shared_gpu_va && glb_out >= m->shared_gpu_va &&
	    (glb_in - m->shared_gpu_va) + 64u <= m->shared_size &&
	    (glb_out - m->shared_gpu_va) + 64u <= m->shared_size) {
		volatile uint32_t *in_p  = (volatile uint32_t *)(m->shared_va + (glb_in  - m->shared_gpu_va));
		volatile uint32_t *out_p = (volatile uint32_t *)(m->shared_va + (glb_out - m->shared_gpu_va));
		uint32_t req, ack0, ack1 = 0;

		uint32_t glb_flags = M_GLB_PING | M_GLB_CFG_ALLOC_EN | M_GLB_CFG_PROGRESS_TMR | M_GLB_CFG_POWEROFF_TMR;

		mali_wr(m->regs, M_JOB_INT_CLEAR, M_JOB_INT_GLOBAL_IF);
		ack0 = out_p[0];
		req = in_p[0];
		/* Match panthor_fw_init_global_iface(): timers + core_en_mask + ALLOC_EN */
		in_p[4] = 0x200000u;                 /* progress_timer */
		in_p[5] = 0x80000000u | 0x4000u;     /* poweroff_timer (GPU counter) */
		in_p[6] = m->shader_present;         /* core_en_mask lo */
		in_p[7] = 0;                         /* core_en_mask hi */
		in_p[32] = 0x80000000u | 0x2000u;    /* idle_timer (GPU counter) */
		in_p[1] = glb_flags | M_GLB_IDLE_EN | M_GLB_IDLE;
		in_p[0] = ((ack0 ^ glb_flags) & glb_flags) |
		          (req & ~glb_flags);
		mali_flush_poc((vm_offset_t)in_p, 256);
		mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);

		for (i = 0; i < 200; i++) {
			mali_flush_poc((vm_offset_t)out_p, 64);
			ack1 = out_p[0];
			if (((ack1 ^ ack0) & glb_flags) == glb_flags) {
				break;
			}
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		darwin_say("mali: mt6899: GLB_PING %s in %ums (ack %#x -> %#x, req=%#x, sh=%#x)\n",
		    (((ack1 ^ ack0) & M_GLB_PING) != 0) ? "ACK OK!!" : "TIMEOUT",
		    i, ack0, ack1, in_p[0], mali_rd(m->regs, M_SHADER_READY_LO));
	}
	/* Also map AS1 + CSG0 + CS0 and execute our first real Mali-G720 CSF v3.6 command stream! */
	{
		uint32_t csg_off = 0x1000u; /* CSF_GROUP_CONTROL_OFFSET */
		uint32_t csg_feat, csg_in_va, csg_out_va, csg_susp_sz, csg_protm_sz, csg_snum, csg_sstr;
		uint32_t cs_feat, cs_in_va, cs_out_va;
		vm_offset_t uio_va = 0, target_va = 0, ring_va = 0, susp_va = 0;
		uint64_t *as1_l0_va, as1_l0_pa = 0;
		volatile uint32_t *csg_in, *csg_out, *cs_in, *cs_out, *glb_in_p, *glb_out_p;
		volatile uint64_t *uio_in, *uio_out, *ring_p;
		volatile uint32_t *tgt_p;
		uint64_t target_gva = 0x10000000ULL, ring_gva = 0x10004000ULL;
		uint64_t uio_mcu_va = 0x04010000ULL, susp_mcu_va = 0x04100000ULL;
		uint32_t csg_ack0, cs_ack0, extract = 0;
		bool saved_pt_ok = true;

		csg_feat     = *(volatile uint32_t *)(m->shared_va + csg_off + 0x00u);
		csg_in_va    = *(volatile uint32_t *)(m->shared_va + csg_off + 0x04u);
		csg_out_va   = *(volatile uint32_t *)(m->shared_va + csg_off + 0x08u);
		csg_susp_sz  = *(volatile uint32_t *)(m->shared_va + csg_off + 0x0cu);
		csg_protm_sz = *(volatile uint32_t *)(m->shared_va + csg_off + 0x10u);
		csg_snum     = *(volatile uint32_t *)(m->shared_va + csg_off + 0x14u);
		csg_sstr     = *(volatile uint32_t *)(m->shared_va + csg_off + 0x18u);
		cs_feat      = *(volatile uint32_t *)(m->shared_va + csg_off + 0x40u + 0x00u);
		cs_in_va     = *(volatile uint32_t *)(m->shared_va + csg_off + 0x40u + 0x04u);
		cs_out_va    = *(volatile uint32_t *)(m->shared_va + csg_off + 0x40u + 0x08u);
		m->cs_slot_count = csg_snum;
		m->cs_features = cs_feat;
		m->suspend_size = csg_susp_sz;
		mali_say("mali: mt6899: CSG0 in=%#x out=%#x susp=%#x/%#x snum=%u sstr=%#x\n",
		    csg_in_va, csg_out_va, csg_susp_sz, csg_protm_sz, csg_snum, csg_sstr);
		mali_say("mali: mt6899: CS0 feat=%#x in=%#x out=%#x\n",
		    cs_feat, cs_in_va, cs_out_va);

		if (csg_in_va < m->shared_gpu_va || csg_out_va < m->shared_gpu_va ||
		    cs_in_va < m->shared_gpu_va || cs_out_va < m->shared_gpu_va) {
			mali_say("mali: mt6899: CSG0/CS0 va outside shared section\n");
			goto mali_done;
		}

		if (!mali_alloc_zero(16384, &uio_va) ||
		    !mali_alloc_zero(16384, &target_va) ||
		    !mali_alloc_zero(16384, &ring_va)) {
			mali_say("mali: mt6899: CS0 buf alloc failed\n");
			goto mali_done;
		}
		if (csg_susp_sz > 0) {
			uint32_t ssz = (csg_susp_sz + 0x3fffu) & ~0x3fffu;

			if (!mali_alloc_zero(ssz, &susp_va)) {
				mali_say("mali: mt6899: CSG0 suspend alloc failed\n");
				goto mali_done;
			}
			for (uint32_t off = 0; off < ssz; off += 4096u) {
				if (!mali_mmu_map_page(m, susp_mcu_va + off, kvtophys(susp_va + off),
				    true, false, false)) {
					saved_pt_ok = false;
				}
			}
			mali_flush_poc(susp_va, ssz);
		}
		/* Map user_io page into AS0 (MCU) as uncached RW */
		for (uint32_t off = 0; off < 16384u; off += 4096u) {
			if (!mali_mmu_map_page(m, uio_mcu_va + off, kvtophys(uio_va + off),
			    true, false, false)) {
				saved_pt_ok = false;
			}
		}
		if (!saved_pt_ok) {
			mali_say("mali: mt6899: AS0 map uio/susp failed\n");
			goto mali_done;
		}
		mali_wr(m->regs, M_AS_COMMAND(0), M_AS_CMD_FLUSH_MEM);
		delay_for_interval(1, NSEC_PER_MSEC);

		/* Build AS1 (user VM) with target (0x10000000) + ringbuf (0x10004000) */
		{
			struct mali_state as1_m = { 0 };

			as1_l0_va = mali_pt_new_tbl(m, &as1_l0_pa);
			if (as1_l0_va == NULL) {
				mali_say("mali: mt6899: AS1 L0 alloc failed\n");
				goto mali_done;
			}
			as1_m.l0_va = as1_l0_va;
			as1_m.l0_pa = as1_l0_pa;
			as1_m.pt = m->pt;
			for (uint32_t off = 0; off < 16384u; off += 4096u) {
				if (!mali_mmu_map_page(&as1_m, target_gva + off, kvtophys(target_va + off),
				    true, false, false) ||
				    !mali_mmu_map_page(&as1_m, ring_gva + off, kvtophys(ring_va + off),
				    false, false, false)) {
					mali_say("mali: mt6899: AS1 map failed\n");
					goto mali_done;
				}
			}
			m->pt = as1_m.pt;

			mali_wr(m->regs, M_AS_COMMAND(1), M_AS_CMD_FLUSH_MEM);
			delay_for_interval(1, NSEC_PER_MSEC);
			mali_wr(m->regs, M_AS_TRANSTAB_LO(1), (uint32_t)as1_l0_pa);
			mali_wr(m->regs, M_AS_TRANSTAB_HI(1), (uint32_t)(as1_l0_pa >> 32));
			mali_wr(m->regs, M_AS_MEMATTR_LO(1), (uint32_t)memattr);
			mali_wr(m->regs, M_AS_MEMATTR_HI(1), (uint32_t)(memattr >> 32));
			mali_wr(m->regs, M_AS_TRANSCFG_LO(1), (uint32_t)transcfg);
			mali_wr(m->regs, M_AS_TRANSCFG_HI(1), (uint32_t)(transcfg >> 32));
			mali_wr(m->regs, M_AS_COMMAND(1), M_AS_CMD_UPDATE);
			for (i = 0; i < 50; i++) {
				if ((mali_rd(m->regs, M_AS_STATUS(1)) & 1u) == 0) {
					break;
				}
				delay_for_interval(100, NSEC_PER_USEC);
			}
			mali_say("mali: mt6899: AS1 enabled (ttbr=%#llx st=%#x)\n",
			    (unsigned long long)as1_l0_pa, mali_rd(m->regs, M_AS_STATUS(1)));
			m->as1_l0_pa = as1_l0_pa;
			m->as1_l0_va = as1_l0_va;
			m->as1_next_gva = 0x20000000ULL;
		}
		/* Clear any MMU rawstat bits raised during AS0/AS1 setup before running CS0 */
		mali_wr(m->regs, M_MMU_INT_CLEAR, 0xffffffffu);

		/* Fill target sentinel + 3-instruction CSF v3.6 stream */
		tgt_p  = (volatile uint32_t *)target_va;
		ring_p = (volatile uint64_t *)ring_va;
		uio_in = (volatile uint64_t *)(uio_va + 0x0000u);
		uio_out = (volatile uint64_t *)(uio_va + 0x1000u);

		tgt_p[0] = 0xdeadbeefu;
		ring_p[0] = 0x0100000010000000ULL; /* MOVE48 r0:r1, 0x10000000 */
		ring_p[1] = 0x020200004b4c4545ULL; /* MOVE32 r2, 0x4b4c4545 ("KLEE") */
		ring_p[2] = 0x2600000200000000ULL; /* SYNC_SET32 [r0:r1] <- r2; system scope */
		uio_in[0] = 24ULL;                 /* ringbuf insert = 3 * 8 bytes */
		uio_in[1] = 0ULL;                  /* seq */
		uio_out[0] = 0ULL;                 /* extract */
		mali_flush_poc(target_va, 4096);
		mali_flush_poc(ring_va, 4096);
		mali_flush_poc(uio_va, 16384);

		/* Program CS0 input */
		csg_in  = (volatile uint32_t *)(m->shared_va + (csg_in_va  - m->shared_gpu_va));
		csg_out = (volatile uint32_t *)(m->shared_va + (csg_out_va - m->shared_gpu_va));
		cs_in   = (volatile uint32_t *)(m->shared_va + (cs_in_va   - m->shared_gpu_va));
		cs_out  = (volatile uint32_t *)(m->shared_va + (cs_out_va  - m->shared_gpu_va));
		glb_in_p  = (volatile uint32_t *)(m->shared_va + (glb_in  - m->shared_gpu_va));
		glb_out_p = (volatile uint32_t *)(m->shared_va + (glb_out - m->shared_gpu_va));

		/* Program CSG0 input first with CS0 stopped, then do START -> TERMINATE -> START|EP_CFG */
		cs_ack0 = cs_out[0];
		cs_in[1] = (1u << 8) | 1u;                 /* CS_CONFIG: doorbell=1, priority=1 */
		cs_in[3] = 0xffffffffu;                    /* ack_irq_mask */
		cs_in[4] = (uint32_t)ring_gva;             /* ringbuf_base lo */
		cs_in[5] = (uint32_t)(ring_gva >> 32);     /* ringbuf_base hi */
		cs_in[6] = 16384u;                         /* ringbuf_size */
		cs_in[12] = (uint32_t)uio_mcu_va;          /* ringbuf_input lo */
		cs_in[13] = (uint32_t)(uio_mcu_va >> 32);
		cs_in[14] = (uint32_t)(uio_mcu_va + 0x1000u); /* ringbuf_output lo */
		cs_in[15] = (uint32_t)((uio_mcu_va + 0x1000u) >> 32);
		cs_in[0] = 0u;                             /* keep CS0 TERMINATED during CSG0 handshake */
		mali_flush_poc((vm_offset_t)cs_in, 128);

		/* Program CSG0 input */
		csg_ack0 = csg_out[0];
		csg_in[1] = 0xffffffffu;                   /* ack_irq_mask */
		csg_in[2] = csg_out[2];                    /* no CS0 doorbell during handshake */
		csg_in[8] = m->shader_present;             /* allow_compute lo */
		csg_in[9] = 0u;
		csg_in[10] = m->shader_present;            /* allow_fragment lo */
		csg_in[11] = 0u;
		csg_in[12] = 1u;                           /* allow_other (tiler) */
		csg_in[13] = (8u) | (8u << 8) | (1u << 16) | (1u << 28); /* ep_req */
		csg_in[16] = (uint32_t)susp_mcu_va;        /* suspend_buf lo */
		csg_in[17] = (uint32_t)(susp_mcu_va >> 32);
		csg_in[20] = 1u;                           /* config = AS1 */
		/*
		 * Clean CSG0 START -> TERMINATE -> START|EP_CFG handshake (verified live on MT6899 CSF v3.6):
		 * First ring DB0 once with START so CSG0 enters state==1, then TERMINATE(0) and wait
		 * for ack state==0, then re-send START|EP_CFG(0x11) with CS0 enabled so ep=0x10808/0x80808, st=0x1!
		 */
		csg_in[0] = (csg_ack0 & ~(7u | (1u << 4))) | 1u | ((~csg_ack0) & (1u << 4));
		mali_flush_poc((vm_offset_t)csg_in, 128);
		glb_in_p[2] = glb_out_p[2] ^ 1u;
		mali_flush_poc((vm_offset_t)glb_in_p, 64);
		mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);
		for (i = 0; i < 50; i++) {
			mali_flush_poc((vm_offset_t)csg_out, 64);
			if ((csg_out[0] & 7u) == 1u) {
				break;
			}
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		csg_in[0] = 0u; /* CSG_STATE_TERMINATE */
		mali_flush_poc((vm_offset_t)csg_in, 128);
		mali_flush_poc((vm_offset_t)glb_out_p, 64);
		glb_in_p[2] = glb_out_p[2] ^ 1u;
		mali_flush_poc((vm_offset_t)glb_in_p, 64);
		mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);
		for (i = 0; i < 50; i++) {
			mali_flush_poc((vm_offset_t)csg_out, 64);
			if ((csg_out[0] & 7u) == 0u) {
				break;
			}
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		/* Now arm CS0 START and re-start CSG0 with EP_CFG toggled */
		mali_flush_poc((vm_offset_t)cs_out, 64);
		cs_ack0 = cs_out[0];
		cs_in[0] = (cs_ack0 & ~7u) | 1u | (1u << 4) | (1u << 8) | (1u << 10); /* CS_STATE_START */
		mali_flush_poc((vm_offset_t)cs_in, 128);
		mali_flush_poc((vm_offset_t)csg_out, 64);
		mali_flush_poc((vm_offset_t)glb_out_p, 64);
		csg_ack0 = csg_out[0];
		csg_in[2] = csg_out[2] ^ 1u;               /* doorbell_req bit 0 (CS0) */
		csg_in[0] = (csg_ack0 & ~(7u | (1u << 4))) | 1u | ((~csg_ack0) & (1u << 4));
		mali_flush_poc((vm_offset_t)csg_in, 128);

		/* Ring GLB doorbell bit 0 (CSG0) + DB0 + DB1 (CS0) */
		glb_in_p[2] = glb_out_p[2] ^ 1u;
		mali_flush_poc((vm_offset_t)glb_in_p, 64);
		mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);
		mali_wr(m->regs, M_CSF_DOORBELL(1), 1u);

		/* Wait up to 50ms for MCU to grant endpoints (ep_cur != 0); retry 0 -> 0x11 once if still 0 */
		for (uint32_t attempt = 0; attempt < 2; attempt++) {
			for (i = 0; i < 30; i++) {
				mali_flush_poc((vm_offset_t)csg_out, 64);
				if (csg_out[4] != 0u && csg_out[6] != 0u) {
					break;
				}
				delay_for_interval(1, NSEC_PER_MSEC);
			}
			if (csg_out[4] != 0u && csg_out[6] != 0u) {
				break;
			}
			csg_in[0] = 0u;
			mali_flush_poc((vm_offset_t)csg_in, 64);
			mali_flush_poc((vm_offset_t)glb_out_p, 64);
			glb_in_p[2] = glb_out_p[2] ^ 1u;
			mali_flush_poc((vm_offset_t)glb_in_p, 64);
			mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);
			delay_for_interval(10, NSEC_PER_MSEC);
			mali_flush_poc((vm_offset_t)csg_out, 64);
			csg_ack0 = csg_out[0];
			csg_in[0] = (csg_ack0 & ~(7u | (1u << 4))) | 1u | ((~csg_ack0) & (1u << 4));
			mali_flush_poc((vm_offset_t)csg_in, 64);
			mali_flush_poc((vm_offset_t)glb_out_p, 64);
			glb_in_p[2] = glb_out_p[2] ^ 1u;
			mali_flush_poc((vm_offset_t)glb_in_p, 64);
			mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);
			mali_wr(m->regs, M_CSF_DOORBELL(1), 1u);
		}

		for (i = 0; i < 300; i++) {
			mali_flush_poc(target_va, 64);
			mali_flush_poc(uio_va + 0x1000u, 64);
			extract = (uint32_t)uio_out[0];
			if (tgt_p[0] == 0x4b4c4545u) {
				break;
			}
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		mali_flush_poc((vm_offset_t)glb_out_p, 64);
		mali_flush_poc((vm_offset_t)csg_out, 128);
		mali_flush_poc((vm_offset_t)cs_out, 256);
		mali_say("mali: mt6899: CS0 TEST wait=%ums target=%#x %s\n",
		    i, tgt_p[0], (tgt_p[0] == 0x4b4c4545u) ? "GPU WRITE OK!!" : "FAIL");
		mali_say("mali: mt6899: GLB ack=%#x db=%#x CSG0 ack=%#x->%#x db=%#x ep=%#x/%#x st=%#x\n",
		    glb_out_p[0], glb_out_p[2], csg_ack0, csg_out[0], csg_out[2],
		    csg_out[4], csg_out[5], csg_out[6]);
		mali_say("mali: mt6899: CS0 ack=%#x->%#x ext=%u act=%#x blk=%#x cmdptr=%#x%08x\n",
		    cs_ack0, cs_out[0], extract, *(volatile uint32_t *)(uio_va + 0x1008u),
		    cs_out[24], cs_out[17], cs_out[16]);
		mali_say("mali: mt6899: CS0 fault=%#x/%#x fi=%#x%08x mmu=%#x as1_fst=%#x as1_fa=%#x%08x\n",
		    cs_out[32], cs_out[33], cs_out[35], cs_out[34],
		    mali_rd(m->regs, M_MMU_INT_RAWSTAT),
		    mali_rd(m->regs, M_AS_FAULTSTATUS(1)),
		    mali_rd(m->regs, M_AS_FAULTADDR_HI(1)),
		    mali_rd(m->regs, M_AS_FAULTADDR_LO(1)));

		/* Keep AS1 + CSG0 + CS0 live and publish /dev/darwin-mali! */
		m->uio_va = uio_va;
		m->ring_va = ring_va;
		m->ring_size = 16384ULL;
		m->ring_insert = 24ULL;
		m->glb_in = glb_in_p;
		m->glb_out = glb_out_p;
		m->csg_in = csg_in;
		m->csg_out = csg_out;
		m->cs_in = cs_in;
		m->cs_out = cs_out;
		if (tgt_p[0] == 0x4b4c4545u) {
			/* Real Mali-G720 MC8 shader core test: Mesa 26.2.5 PAN_ARCH=12 out[i] = in[i] * 3 + 1 */
			vm_offset_t cs_code_va = 0, cs_desc_va = 0, cs_in_va2 = 0, cs_out_va2 = 0, cs_sync_va = 0;
			uint64_t code_gva = 0x10010000ULL, desc_gva = 0x10014000ULL;
			uint64_t in_gva = 0x10018000ULL, out_gva = 0x1001c000ULL, sync_gva = 0x10020000ULL;
			struct mali_state as1_m = { 0 };

			as1_m.l0_va = m->as1_l0_va;
			as1_m.l0_pa = m->as1_l0_pa;
			as1_m.pt = m->pt;
			if (mali_alloc_zero(16384, &cs_code_va) &&
			    mali_alloc_zero(16384, &cs_desc_va) &&
			    mali_alloc_zero(16384, &cs_in_va2) &&
			    mali_alloc_zero(16384, &cs_out_va2) &&
			    mali_alloc_zero(16384, &cs_sync_va)) {
				bool map_ok = true;

				for (uint32_t off = 0; off < 16384u; off += 4096u) {
					map_ok &= mali_mmu_map_page(&as1_m, code_gva + off, kvtophys(cs_code_va + off), false, true, false);
					map_ok &= mali_mmu_map_page(&as1_m, desc_gva + off, kvtophys(cs_desc_va + off), false, false, false);
					map_ok &= mali_mmu_map_page(&as1_m, in_gva   + off, kvtophys(cs_in_va2  + off), false, false, false);
					map_ok &= mali_mmu_map_page(&as1_m, out_gva  + off, kvtophys(cs_out_va2 + off), true,  false, false);
					map_ok &= mali_mmu_map_page(&as1_m, sync_gva + off, kvtophys(cs_sync_va + off), true,  false, false);
				}
				m->pt = as1_m.pt;
				if (map_ok) {
					volatile uint32_t *in_p = (volatile uint32_t *)cs_in_va2;
					volatile uint32_t *out_p = (volatile uint32_t *)cs_out_va2;
					volatile uint32_t *syn_p = (volatile uint32_t *)cs_sync_va;
					uint32_t spd[8];
					uint64_t *fau_u64 = (uint64_t *)(cs_desc_va + 0x1000u);
					uint32_t *fau_u32 = (uint32_t *)(cs_desc_va + 0x1000u);
					uint64_t cs_cmds[20];
					uint32_t pass = 0, w;

					memcpy((void *)cs_code_va, g720_cs_binary, G720_CS_BIN_SIZE);
					memcpy(spd, g720_cs_spd_template, sizeof(spd));
					spd[2] = (uint32_t)code_gva;
					spd[3] = (uint32_t)(code_gva >> 32);
					memcpy((void *)cs_desc_va, spd, sizeof(spd));
					fau_u64[0] = in_gva;
					fau_u64[1] = out_gva;
					for (uint32_t k = 0; k < G720_CS_FAU_COUNT; k++) {
						if (g720_cs_fau_is_const[k]) {
							fau_u32[k] = g720_cs_fau_imms[k];
						}
					}
					for (uint32_t k = 0; k < G720_CS_N_ELEMS; k++) {
						in_p[k] = k;
						out_p[k] = 0xdeadbeefu;
					}
					syn_p[0] = 0u;
					mali_flush_poc(cs_code_va, 16384);
					mali_flush_poc(cs_desc_va, 16384);
					mali_flush_poc(cs_in_va2,  16384);
					mali_flush_poc(cs_out_va2, 16384);
					mali_flush_poc(cs_sync_va, 16384);

					mali_wr(m->regs, M_AS_COMMAND(1), M_AS_CMD_FLUSH_MEM);
					for (w = 0; w < 50; w++) {
						if ((mali_rd(m->regs, M_AS_STATUS(1)) & 1u) == 0) {
							break;
						}
						delay_for_interval(100, NSEC_PER_USEC);
					}
					mali_wr(m->regs, M_MMU_INT_CLEAR, 0xffffffffu);
					delay_for_interval(1, NSEC_PER_MSEC);
					uint32_t mmu_pre = mali_rd(m->regs, M_MMU_INT_RAWSTAT);

					/* Ensure all 8 shader cores are powered ON right before RUN_COMPUTE */
					mali_wr(m->regs, M_SHADER_PWRON_LO, m->shader_present);
					mali_wr(m->regs, M_TILER_PWRON_LO, 1u);
					for (w = 0; w < 50; w++) {
						if ((mali_rd(m->regs, M_SHADER_READY_LO) & m->shader_present) == m->shader_present) {
							break;
						}
						delay_for_interval(1, NSEC_PER_MSEC);
					}
					uint32_t sh_pre = mali_rd(m->regs, M_SHADER_READY_LO);

					/* Exact 20-insn CSF v3.6 RUN_COMPUTE stream generated by Mesa 26.2.5 cs_builder.h */
					cs_cmds[ 0] = 0x2200000000000001ULL; /* REQ_RESOURCE(COMPUTE) */
					cs_cmds[ 1] = 0x1c00000000000002ULL; /* SET_STATE_IMM32 EP_SB=2 */
					cs_cmds[ 2] = 0x0100000000000000ULL; /* SRT = 0 */
					cs_cmds[ 3] = 0x0208000000000000ULL | (uint32_t)(desc_gva + 0x1000ULL);
					cs_cmds[ 4] = 0x0209000000000000ULL | ((uint32_t)G720_CS_FAU_U64 << 24);
					cs_cmds[ 5] = 0x0110000000000000ULL | (desc_gva + 0x0000ULL); /* SPD */
					cs_cmds[ 6] = 0x0118000000000000ULL | (desc_gva + 0x2000ULL); /* TSD */
					cs_cmds[ 7] = 0x0220000000000000ULL; /* GLOBAL_ATTRIBUTE_OFFSET = 0 */
					cs_cmds[ 8] = 0x0221000000000000ULL | G720_CS_WG_SIZE_WORD;
					cs_cmds[ 9] = 0x0222000000000000ULL; /* JOB_OFFSET_X = 0 */
					cs_cmds[10] = 0x0223000000000000ULL; /* JOB_OFFSET_Y = 0 */
					cs_cmds[11] = 0x0224000000000000ULL; /* JOB_OFFSET_Z = 0 */
					cs_cmds[12] = 0x0225000000000001ULL; /* JOB_SIZE_X = 1 */
					cs_cmds[13] = 0x0226000000000001ULL; /* JOB_SIZE_Y = 1 */
					cs_cmds[14] = 0x0227000000000001ULL; /* JOB_SIZE_Z = 1 */
					cs_cmds[15] = 0x0400000000000001ULL; /* RUN_COMPUTE */
					cs_cmds[16] = 0x0300000000040000ULL; /* WAIT(slot 2) */
					cs_cmds[17] = 0x0100000000000000ULL | sync_gva;
					cs_cmds[18] = 0x02020000cafebabeULL;
					cs_cmds[19] = 0x2600000200000000ULL; /* SYNC_SET32 [sync] <- 0xcafebabe */

	/* Save live G720 CS buffer pointers + commands for interactive USB rerun/tweak */
					m->cs_code_va = cs_code_va;
					m->cs_desc_va = cs_desc_va;
					m->cs_in_va2 = cs_in_va2;
					m->cs_out_va2 = cs_out_va2;
					m->cs_sync_va = cs_sync_va;
					memcpy(m->cs_cmds, cs_cmds, sizeof(cs_cmds));

					memcpy((void *)(m->ring_va + 24u), cs_cmds, sizeof(cs_cmds));
					mali_flush_poc(m->ring_va + 24u, sizeof(cs_cmds));
					m->ring_insert = 24ULL + sizeof(cs_cmds);
					uio_in[0] = m->ring_insert;
					mali_flush_poc(m->uio_va, 64);

					mali_flush_poc((vm_offset_t)m->csg_out, 64);
					mali_flush_poc((vm_offset_t)m->glb_out, 64);
					m->csg_in[2] = m->csg_out[2] ^ 1u;
					mali_flush_poc((vm_offset_t)m->csg_in, 64);
					m->glb_in[2] = m->glb_out[2] ^ 1u;
					mali_flush_poc((vm_offset_t)m->glb_in, 64);
					mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);
					mali_wr(m->regs, M_CSF_DOORBELL(1), 1u);

					for (w = 0; w < 500; w++) {
						mali_flush_poc(cs_sync_va, 64);
						mali_flush_poc(m->uio_va + 0x1000u, 64);
						if (syn_p[0] == 0xcafebabeu && uio_out[0] >= m->ring_insert) {
							break;
						}
						delay_for_interval(1, NSEC_PER_MSEC);
					}
					uint32_t wait_cs = w;

					mali_flush_poc(cs_out_va2, 4096);
					/* Request CSG_STATUS_UPDATE (BIT(5)) + toggle GLB doorbell bit 0 so CSG0/CS0 status populates */
					if (syn_p[0] != 0xcafebabeu) {
						uint32_t gack0 = m->csg_out[0];

						mali_flush_poc((vm_offset_t)m->glb_out, 64);
						m->csg_in[0] = (m->csg_in[0] & ~(1u << 5)) | ((~gack0) & (1u << 5));
						mali_flush_poc((vm_offset_t)m->csg_in, 64);
						m->glb_in[2] = m->glb_out[2] ^ 1u;
						mali_flush_poc((vm_offset_t)m->glb_in, 64);
						mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);
						for (w = 0; w < 50; w++) {
							mali_flush_poc((vm_offset_t)m->csg_out, 64);
							if (((m->csg_out[0] ^ gack0) & (1u << 5)) != 0) {
								break;
							}
							delay_for_interval(1, NSEC_PER_MSEC);
						}
					}
					mali_flush_poc((vm_offset_t)m->csg_out, 64);
					mali_flush_poc((vm_offset_t)m->cs_out, 256);
					for (uint32_t k = 0; k < G720_CS_N_ELEMS; k++) {
						if (out_p[k] == k * 3u + 1u) {
							pass++;
						}
					}
					mali_say("mali: mt6899: G720 COMPUTE SHADER wait=%ums sync=%#x ext=%llu/%llu pass=%u/%u %s\n",
					    wait_cs, syn_p[0],
					    (unsigned long long)uio_out[0], (unsigned long long)m->ring_insert,
					    pass, G720_CS_N_ELEMS,
					    (pass == G720_CS_N_ELEMS) ? "COMPUTE PASS!!" : "FAIL");
					mali_say("mali: mt6899: G720 CS out[0..3]=%u,%u,%u,%u gack=%#x ep=%#x/%#x st=%#x dep=%#x su=%ums\n",
					    out_p[0], out_p[1], out_p[2], out_p[3],
					    m->csg_out[0], m->csg_out[4], m->csg_out[5], m->csg_out[6], m->csg_out[7], w);
					mali_say("mali: mt6899: G720 CS0 cmd=%#x%08x wait=%#x reqr=%#x sb=%#x blk=%#x flt=%#x/%#x\n",
					    m->cs_out[17], m->cs_out[16], m->cs_out[18], m->cs_out[19],
					    m->cs_out[23], m->cs_out[24], m->cs_out[32], m->cs_out[33]);
					mali_say("mali: mt6899: G720 HW sh=%#x->%#x tlr=%#x l2=%#x job=%#x gpu=%#x/%#x mmu=%#x->%#x as1=%#x\n",
					    sh_pre, mali_rd(m->regs, M_SHADER_READY_LO),
					    mali_rd(m->regs, M_TILER_READY_LO),
					    mali_rd(m->regs, M_L2_READY_LO),
					    mali_rd(m->regs, M_JOB_INT_RAWSTAT),
					    mali_rd(m->regs, M_GPU_STATUS),
					    mali_rd(m->regs, M_GPU_FAULT_STATUS),
					    mmu_pre, mali_rd(m->regs, M_MMU_INT_RAWSTAT),
					    mali_rd(m->regs, M_AS_FAULTSTATUS(1)));
				}
			}

			int major = cdevsw_add(-1, &mali_cdevsw);

			m->cs0_ready = true;
			if (major < 0 ||
			    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "darwin-mali") == NULL) {
				mali_say("mali: mt6899: failed to create /dev/darwin-mali\n");
			} else {
				mali_say("mali: mt6899: /dev/darwin-mali READY (AS1 next_va=%#llx)\n",
				    (unsigned long long)m->as1_next_gva);
			}
			/* Keep boot clean: run 3D triangle on demand via live USB commands (mtri_map / mtri_a / mtri_b / mtri) */
		}
	}
mali_done:
	mali_say("mali: mt6899: === END ===\n");
}
#undef darwin_say

static bool
mali_usb_parse_two_hex(const char *s, uint64_t *a, uint64_t *b)
{
	char tmp[64];
	char *sp;
	size_t n = 0;

	while (*s == ' ' || *s == '\t') {
		s++;
	}
	while (s[n] != '\0' && n + 1 < sizeof(tmp)) {
		tmp[n] = s[n];
		n++;
	}
	tmp[n] = '\0';
	sp = strchr(tmp, ' ');
	if (sp == NULL) {
		return false;
	}
	*sp++ = '\0';
	return mtu3_parse_hex(tmp, a) && mtu3_parse_hex(sp, b);
}

static bool
mali_usb_run_cmds(struct mali_state *m, const uint64_t *cmds, uint32_t n_bytes,
                  vm_offset_t sync_va, uint32_t expect_sync, uint32_t max_ms,
                  uint32_t *out_ms, uint64_t *out_ext, uint64_t *out_target)
{
	volatile uint32_t *syn_p = (volatile uint32_t *)sync_va;
	volatile uint64_t *uio_in = (volatile uint64_t *)(m->uio_va + 0x0000u);
	volatile uint64_t *uio_out = (volatile uint64_t *)(m->uio_va + 0x1000u);
	uint64_t woff, first, target_ins;
	uint32_t w;

	syn_p[0] = 0u;
	mali_flush_poc(sync_va, 64);

	woff = m->ring_insert % m->ring_size;
	first = m->ring_size - woff;
	if (first > n_bytes) {
		first = n_bytes;
	}
	memcpy((void *)(m->ring_va + (vm_offset_t)woff), cmds, (size_t)first);
	mali_flush_poc(m->ring_va + (vm_offset_t)woff, (size_t)first);
	if (first < n_bytes) {
		memcpy((void *)m->ring_va, ((const uint8_t *)cmds) + first, (size_t)(n_bytes - first));
		mali_flush_poc(m->ring_va, (size_t)(n_bytes - first));
	}
	target_ins = m->ring_insert + n_bytes;
	m->ring_insert = target_ins;
	uio_in[0] = target_ins;
	mali_flush_poc(m->uio_va, 64);

	mali_flush_poc((vm_offset_t)m->csg_out, 64);
	mali_flush_poc((vm_offset_t)m->glb_out, 64);
	m->csg_in[2] = m->csg_out[2] ^ 1u;
	mali_flush_poc((vm_offset_t)m->csg_in, 64);
	m->glb_in[2] = m->glb_out[2] ^ 1u;
	mali_flush_poc((vm_offset_t)m->glb_in, 64);
	mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);
	mali_wr(m->regs, M_CSF_DOORBELL(1), 1u);

	for (w = 0; w < max_ms; w++) {
		mali_flush_poc(sync_va, 64);
		mali_flush_poc(m->uio_va + 0x1000u, 64);
		if (syn_p[0] == expect_sync && uio_out[0] >= target_ins) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	*out_ms = w;
	*out_ext = uio_out[0];
	*out_target = target_ins;
	return (syn_p[0] == expect_sync);
}

static bool
mali_ensure_tri_mapped(struct mali_state *m)
{
	struct mali_state as1_m = { 0 };
	bool ok = true;

	if (m->tri_mapped) {
		return true;
	}
	if (!mali_alloc_zero(16384, &m->tri_vs_va) ||
	    !mali_alloc_zero(16384, &m->tri_fs_va) ||
	    !mali_alloc_zero(65536, &m->tri_desc_va) ||
	    !mali_alloc_zero(G720_TRI_GEOM_SIZE, &m->tri_geom_va) ||
	    !mali_alloc_zero(G720_TRI_CHUNK_SIZE, &m->tri_chunk_va) ||
	    !mali_alloc_zero(16384, &m->tri_fb_va) ||
	    !mali_alloc_zero(16384, &m->tri_sync_va)) {
		mali_say("mali: mt6899: TRI alloc failed\n");
		return false;
	}
	as1_m.l0_va = m->as1_l0_va;
	as1_m.l0_pa = m->as1_l0_pa;
	as1_m.pt = m->pt;
	for (uint32_t off = 0; off < 16384u; off += 4096u) {
		ok &= mali_mmu_map_page(&as1_m, G720_TRI_GVA_VS + off, kvtophys(m->tri_vs_va + off), false, true, false);
		ok &= mali_mmu_map_page(&as1_m, G720_TRI_GVA_FS + off, kvtophys(m->tri_fs_va + off), false, true, false);
		ok &= mali_mmu_map_page(&as1_m, G720_TRI_GVA_FB + off, kvtophys(m->tri_fb_va + off), true, false, false);
		ok &= mali_mmu_map_page(&as1_m, G720_TRI_GVA_SYNC + off, kvtophys(m->tri_sync_va + off), true, false, false);
	}
	for (uint32_t off = 0; off < 65536u; off += 4096u) {
		ok &= mali_mmu_map_page(&as1_m, G720_TRI_GVA_DESC + off, kvtophys(m->tri_desc_va + off), true, false, false);
		ok &= mali_mmu_map_page(&as1_m, G720_TRI_GVA_GEOM + off, kvtophys(m->tri_geom_va + off), true, false, false);
	}
	for (uint32_t off = 0; off < G720_TRI_CHUNK_SIZE; off += 4096u) {
		ok &= mali_mmu_map_page(&as1_m, G720_TRI_GVA_CHUNK + off, kvtophys(m->tri_chunk_va + off), true, false, false);
	}
	m->pt = as1_m.pt;
	if (!ok) {
		mali_say("mali: mt6899: TRI map failed\n");
		return false;
	}
	memcpy((void *)m->tri_vs_va, g720_tri_vs_bin, g720_tri_vs_bin_SIZE);
	memcpy((void *)m->tri_fs_va, g720_tri_fs_bin, g720_tri_fs_bin_SIZE);
	memcpy((void *)m->tri_desc_va, g720_tri_desc, g720_tri_desc_SIZE);
	mali_flush_poc(m->tri_vs_va, 16384);
	mali_flush_poc(m->tri_fs_va, 16384);
	mali_flush_poc(m->tri_desc_va, 65536);
	mali_flush_poc(m->tri_geom_va, G720_TRI_GEOM_SIZE);
	mali_flush_poc(m->tri_chunk_va, G720_TRI_CHUNK_SIZE);
	mali_wr(m->regs, M_AS_COMMAND(1), M_AS_CMD_FLUSH_MEM);
	for (uint32_t w = 0; w < 50; w++) {
		if ((mali_rd(m->regs, M_AS_STATUS(1)) & 1u) == 0) {
			break;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	mali_wr(m->regs, M_MMU_INT_CLEAR, 0xffffffffu);
	m->tri_mapped = true;
	return true;
}

static void
mali_run_tri_test(struct mali_state *m, bool via_usb)
{
	volatile uint32_t *fb = NULL;
	uint32_t ms_a = 0, ms_b = 0;
	uint64_t ext_a = 0, tgt_a = 0, ext_b = 0, tgt_b = 0;
	bool ok_a, ok_b;
	uint32_t p_tl, p_tr, p_bl, p_br, p_mid, non_sentinel = 0;

	if (!m->cs0_ready && !via_usb) {
		return;
	}
	if (!mali_ensure_tri_mapped(m)) {
		if (via_usb) {
			mtu3_out_str("TRI map failed\r\n");
		}
		return;
	}
	mali_ensure_csg_eps(m, DARWIN_MALI_EP_ALL, false);
	fb = (volatile uint32_t *)m->tri_fb_va;
	memcpy((void *)m->tri_desc_va, g720_tri_desc, g720_tri_desc_SIZE);
	memset((void *)m->tri_chunk_va, 0, 4096u);
	memset((void *)m->tri_geom_va, 0, G720_TRI_GEOM_SIZE);
	mali_flush_poc(m->tri_desc_va, g720_tri_desc_SIZE);
	mali_flush_poc(m->tri_chunk_va, 4096u);
	mali_flush_poc(m->tri_geom_va, G720_TRI_GEOM_SIZE);
	mali_wr(m->regs, M_AS_COMMAND(1), M_AS_CMD_FLUSH_MEM);
	for (uint32_t w = 0; w < 50; w++) {
		if ((mali_rd(m->regs, M_AS_STATUS(1)) & 1u) == 0) {
			break;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	for (uint32_t i = 0; i < G720_TRI_W * G720_TRI_H; i++) {
		fb[i] = 0xaa55aa55u;
	}
	mali_flush_poc(m->tri_fb_va, 16384);

	ok_a = mali_usb_run_cmds(m, g720_tri_vt_cmds, sizeof(g720_tri_vt_cmds),
	    m->tri_sync_va, 0xcafebabeu, 500, &ms_a, &ext_a, &tgt_a);
	ok_b = false;
	if (ok_a) {
		ok_b = mali_usb_run_cmds(m, g720_tri_frag_cmds, sizeof(g720_tri_frag_cmds),
		    m->tri_sync_va, 0xbeefcafeu, 500, &ms_b, &ext_b, &tgt_b);
	}
	mali_flush_poc(m->tri_fb_va, 16384);
	mali_flush_poc((vm_offset_t)m->cs_out, 256);
	p_tl = fb[0];
	p_tr = fb[63];
	p_bl = fb[63 * 64];
	p_br = fb[63 * 64 + 63];
	p_mid = fb[32 * 64 + 32];
	for (uint32_t i = 0; i < G720_TRI_W * G720_TRI_H; i++) {
		if (fb[i] != 0xaa55aa55u) {
			non_sentinel++;
		}
	}
	if (via_usb) {
		mtu3_out_printf("TRI A=%d(%ums %llu/%llu) B=%d(%ums %llu/%llu) written=%u/4096\r\n",
		    (int)ok_a, ms_a, (unsigned long long)ext_a, (unsigned long long)tgt_a,
		    (int)ok_b, ms_b, (unsigned long long)ext_b, (unsigned long long)tgt_b,
		    non_sentinel);
		mtu3_out_printf("  TL=%#010x TR=%#010x BL=%#010x BR=%#010x MID=%#010x\r\n",
		    p_tl, p_tr, p_bl, p_br, p_mid);
		mtu3_out_printf("  cmd=%#x%08x wait=%#x reqr=%#x flt=%#x/%#x as1=%#x sh=%#x\r\n",
		    m->cs_out[17], m->cs_out[16], m->cs_out[18], m->cs_out[19],
		    m->cs_out[32], m->cs_out[33], mali_rd(m->regs, M_AS_FAULTSTATUS(1)),
		    mali_rd(m->regs, M_SHADER_READY_LO));
	} else {
		mali_say("mali: mt6899: G720 3D TRI A=%d(%ums) B=%d(%ums) written=%u/4096 %s\n",
		    (int)ok_a, ms_a, (int)ok_b, ms_b, non_sentinel,
		    (ok_a && ok_b && non_sentinel > 3000) ? "3D TRI PASS!!" : "FAIL");
		mali_say("mali: mt6899: G720 TRI px TL=%#010x TR=%#010x BL=%#010x BR=%#010x MID=%#010x\n",
		    p_tl, p_tr, p_bl, p_br, p_mid);
		mali_say("mali: mt6899: G720 TRI cmd=%#x%08x wait=%#x reqr=%#x flt=%#x/%#x as1=%#x\n",
		    m->cs_out[17], m->cs_out[16], m->cs_out[18], m->cs_out[19],
		    m->cs_out[32], m->cs_out[33], mali_rd(m->regs, M_AS_FAULTSTATUS(1)));
	}
}

static bool
mali_usb_exec(const char *line)
{
	struct mali_state *m = &g_mali;
	uint64_t a = 0, b = 0;

	if (strcmp(line, "md") == 0) {
		if (!m->fw_booted || m->glb_in == NULL || m->csg_in == NULL || m->cs_in == NULL) {
			mtu3_out_str("mali not ready\r\n");
			return true;
		}
		mali_flush_poc((vm_offset_t)m->glb_out, 64);
		mali_flush_poc((vm_offset_t)m->csg_out, 64);
		mali_flush_poc((vm_offset_t)m->cs_out, 256);
		mtu3_out_printf("GLB_IN : req=%#x mask=%#x db=%#x ptmr=%#x off=%#x cen=%#x,%#x idle=%#x\r\n",
		    m->glb_in[0], m->glb_in[1], m->glb_in[2], m->glb_in[4], m->glb_in[5],
		    m->glb_in[6], m->glb_in[7], m->glb_in[32]);
		mtu3_out_printf("GLB_OUT: ack=%#x db=%#x halt=%#x\r\n",
		    m->glb_out[0], m->glb_out[2], m->glb_out[4]);
		mtu3_out_printf("CSG_IN : req=%#x mask=%#x db=%#x ac=%#x,%#x af=%#x,%#x ao=%#x ep=%#x ep2=%#x,%#x cfg=%#x\r\n",
		    m->csg_in[0], m->csg_in[1], m->csg_in[2],
		    m->csg_in[8], m->csg_in[9], m->csg_in[10], m->csg_in[11], m->csg_in[12],
		    m->csg_in[13], m->csg_in[14], m->csg_in[15], m->csg_in[20]);
		mtu3_out_printf("CSG_OUT: ack=%#x db=%#x cirq=%#x ep_cur=%#x ep_req=%#x st=%#x dep=%#x\r\n",
		    m->csg_out[0], m->csg_out[2], m->csg_out[3],
		    m->csg_out[4], m->csg_out[5], m->csg_out[6], m->csg_out[7]);
		mtu3_out_printf("CS_IN  : req=%#x cfg=%#x mask=%#x rsz=%#x\r\n",
		    m->cs_in[0], m->cs_in[1], m->cs_in[3], m->cs_in[6]);
		mtu3_out_printf("CS_OUT : ack=%#x cmd=%#x%08x wait=%#x reqr=%#x sb=%#x blk=%#x flt=%#x/%#x\r\n",
		    m->cs_out[0], m->cs_out[17], m->cs_out[16], m->cs_out[18],
		    m->cs_out[19], m->cs_out[23], m->cs_out[24], m->cs_out[32], m->cs_out[33]);
		if (m->uio_va != 0) {
			volatile uint64_t *uio_in = (volatile uint64_t *)(m->uio_va + 0x0000u);
			volatile uint64_t *uio_out = (volatile uint64_t *)(m->uio_va + 0x1000u);

			mali_flush_poc(m->uio_va, 8192);
			mtu3_out_printf("RING   : ins=%llu ext=%llu act=%#x\r\n",
			    (unsigned long long)uio_in[0], (unsigned long long)uio_out[0],
			    *(volatile uint32_t *)(m->uio_va + 0x1008u));
		}
		mtu3_out_printf("HW     : sh=%#x tlr=%#x l2=%#x job=%#x gpu=%#x/%#x mmu=%#x as1=%#x\r\n",
		    mali_rd(m->regs, M_SHADER_READY_LO), mali_rd(m->regs, M_TILER_READY_LO),
		    mali_rd(m->regs, M_L2_READY_LO), mali_rd(m->regs, M_JOB_INT_RAWSTAT),
		    mali_rd(m->regs, M_GPU_STATUS), mali_rd(m->regs, M_GPU_FAULT_STATUS),
		    mali_rd(m->regs, M_MMU_INT_RAWSTAT), mali_rd(m->regs, M_AS_FAULTSTATUS(1)));
		return true;
	}
	if (strncmp(line, "mglb ", 5) == 0 && mali_usb_parse_two_hex(line + 5, &a, &b) && a < 40) {
		m->glb_in[a] = (uint32_t)b;
		mali_flush_poc((vm_offset_t)m->glb_in, 256);
		mtu3_out_printf("GLB_IN[%llu] = %#x\r\n", (unsigned long long)a, m->glb_in[a]);
		return true;
	}
	if (strncmp(line, "mcsg ", 5) == 0 && mali_usb_parse_two_hex(line + 5, &a, &b) && a < 24) {
		m->csg_in[a] = (uint32_t)b;
		mali_flush_poc((vm_offset_t)m->csg_in, 128);
		mtu3_out_printf("CSG_IN[%llu] = %#x\r\n", (unsigned long long)a, m->csg_in[a]);
		return true;
	}
	if (strncmp(line, "mcs ", 4) == 0 && mali_usb_parse_two_hex(line + 4, &a, &b) && a < 24) {
		m->cs_in[a] = (uint32_t)b;
		mali_flush_poc((vm_offset_t)m->cs_in, 128);
		mtu3_out_printf("CS_IN[%llu] = %#x\r\n", (unsigned long long)a, m->cs_in[a]);
		return true;
	}
	if (strncmp(line, "mcmd ", 5) == 0 && mali_usb_parse_two_hex(line + 5, &a, &b) && a < 20) {
		m->cs_cmds[a] = b;
		mtu3_out_printf("cs_cmds[%llu] = %#llx\r\n", (unsigned long long)a, (unsigned long long)b);
		return true;
	}
	if (strncmp(line, "mdesc ", 6) == 0 && mali_usb_parse_two_hex(line + 6, &a, &b) && a <= 0x3ffcu && (a & 3u) == 0) {
		if (m->cs_desc_va == 0) {
			mtu3_out_str("no live desc buf\r\n");
			return true;
		}
		*(volatile uint32_t *)(m->cs_desc_va + (vm_offset_t)a) = (uint32_t)b;
		mali_flush_poc(m->cs_desc_va + (vm_offset_t)(a & ~63ULL), 64);
		mtu3_out_printf("desc[%#llx] = %#x\r\n", (unsigned long long)a, (uint32_t)b);
		return true;
	}
	if (strcmp(line, "mcode") == 0) {
		if (m->cs_code_va == 0) {
			mtu3_out_str("no live code buf\r\n");
			return true;
		}
		mtu3_out_printf("desc: spd=%#x,%#x,%#x,%#x fau=%#llx,%#llx\r\n",
		    *(volatile uint32_t *)(m->cs_desc_va + 0),
		    *(volatile uint32_t *)(m->cs_desc_va + 4),
		    *(volatile uint32_t *)(m->cs_desc_va + 8),
		    *(volatile uint32_t *)(m->cs_desc_va + 12),
		    (unsigned long long)*(volatile uint64_t *)(m->cs_desc_va + 0x1000u),
		    (unsigned long long)*(volatile uint64_t *)(m->cs_desc_va + 0x1008u));
		return true;
	}
	if (strcmp(line, "mpwr") == 0) {
		mali_wr(m->regs, M_L2_PWRON_LO, m->l2_present ? m->l2_present : 1u);
		mali_wr(m->regs, M_SHADER_PWRON_LO, m->shader_present);
		mali_wr(m->regs, M_TILER_PWRON_LO, 1u);
		delay_for_interval(5, NSEC_PER_MSEC);
		mtu3_out_printf("PWR: l2=%#x sh=%#x tlr=%#x\r\n",
		    mali_rd(m->regs, M_L2_READY_LO), mali_rd(m->regs, M_SHADER_READY_LO),
		    mali_rd(m->regs, M_TILER_READY_LO));
		return true;
	}
	if (strcmp(line, "mdb") == 0) {
		mali_flush_poc((vm_offset_t)m->csg_out, 64);
		mali_flush_poc((vm_offset_t)m->glb_out, 64);
		m->csg_in[2] = m->csg_out[2] ^ 1u;
		mali_flush_poc((vm_offset_t)m->csg_in, 64);
		m->glb_in[2] = m->glb_out[2] ^ 1u;
		mali_flush_poc((vm_offset_t)m->glb_in, 64);
		mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);
		mali_wr(m->regs, M_CSF_DOORBELL(1), 1u);
		mtu3_out_str("DB0+DB1 rung\r\n");
		return true;
	}
	if (strcmp(line, "msu") == 0) {
		uint32_t gack0, w;

		mali_flush_poc((vm_offset_t)m->csg_out, 64);
		mali_flush_poc((vm_offset_t)m->glb_out, 64);
		gack0 = m->csg_out[0];
		m->csg_in[0] = (m->csg_in[0] & ~(1u << 5)) | ((~gack0) & (1u << 5));
		mali_flush_poc((vm_offset_t)m->csg_in, 64);
		m->glb_in[2] = m->glb_out[2] ^ 1u;
		mali_flush_poc((vm_offset_t)m->glb_in, 64);
		mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);
		for (w = 0; w < 50; w++) {
			mali_flush_poc((vm_offset_t)m->csg_out, 64);
			if (((m->csg_out[0] ^ gack0) & (1u << 5)) != 0) {
				break;
			}
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		mali_flush_poc((vm_offset_t)m->cs_out, 256);
		mtu3_out_printf("SU(%ums): gack=%#x ep=%#x/%#x st=%#x dep=%#x cmd=%#x%08x wait=%#x reqr=%#x sb=%#x blk=%#x sh=%#x\r\n",
		    w, m->csg_out[0], m->csg_out[4], m->csg_out[5], m->csg_out[6], m->csg_out[7],
		    m->cs_out[17], m->cs_out[16], m->cs_out[18], m->cs_out[19],
		    m->cs_out[23], m->cs_out[24], mali_rd(m->regs, M_SHADER_READY_LO));
		return true;
	}
	if (strcmp(line, "mrerun") == 0) {
		volatile uint32_t *out_p = (volatile uint32_t *)m->cs_out_va2;
		volatile uint32_t *syn_p = (volatile uint32_t *)m->cs_sync_va;
		volatile uint64_t *uio_in = (volatile uint64_t *)(m->uio_va + 0x0000u);
		volatile uint64_t *uio_out = (volatile uint64_t *)(m->uio_va + 0x1000u);
		uint64_t woff, first, target_ins;
		uint32_t w, pass = 0, n = sizeof(m->cs_cmds);

		if (m->cs_out_va2 == 0 || m->cs_sync_va == 0) {
			mtu3_out_str("no live G720 CS bufs\r\n");
			return true;
		}
		for (uint32_t k = 0; k < G720_CS_N_ELEMS; k++) {
			out_p[k] = 0xdeadbeefu;
		}
		syn_p[0] = 0u;
		mali_flush_poc(m->cs_out_va2, 4096);
		mali_flush_poc(m->cs_sync_va, 64);

		woff = m->ring_insert % m->ring_size;
		first = m->ring_size - woff;
		if (first > n) {
			first = n;
		}
		memcpy((void *)(m->ring_va + (vm_offset_t)woff), m->cs_cmds, (size_t)first);
		mali_flush_poc(m->ring_va + (vm_offset_t)woff, (size_t)first);
		if (first < n) {
			memcpy((void *)m->ring_va, ((const uint8_t *)m->cs_cmds) + first, (size_t)(n - first));
			mali_flush_poc(m->ring_va, (size_t)(n - first));
		}
		target_ins = m->ring_insert + n;
		m->ring_insert = target_ins;
		uio_in[0] = target_ins;
		mali_flush_poc(m->uio_va, 64);

		mali_flush_poc((vm_offset_t)m->csg_out, 64);
		mali_flush_poc((vm_offset_t)m->glb_out, 64);
		m->csg_in[2] = m->csg_out[2] ^ 1u;
		mali_flush_poc((vm_offset_t)m->csg_in, 64);
		m->glb_in[2] = m->glb_out[2] ^ 1u;
		mali_flush_poc((vm_offset_t)m->glb_in, 64);
		mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);
		mali_wr(m->regs, M_CSF_DOORBELL(1), 1u);

		for (w = 0; w < 300; w++) {
			mali_flush_poc(m->cs_sync_va, 64);
			mali_flush_poc(m->uio_va + 0x1000u, 64);
			if (syn_p[0] == 0xcafebabeu && uio_out[0] >= target_ins) {
				break;
			}
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		mali_flush_poc(m->cs_out_va2, 4096);
		mali_flush_poc((vm_offset_t)m->csg_out, 64);
		mali_flush_poc((vm_offset_t)m->cs_out, 256);
		for (uint32_t k = 0; k < G720_CS_N_ELEMS; k++) {
			if (out_p[k] == k * 3u + 1u) {
				pass++;
			}
		}
		mtu3_out_printf("RERUN(%ums): sync=%#x ext=%llu/%llu pass=%u/64 out=%u,%u,%u,%u\r\n",
		    w, syn_p[0], (unsigned long long)uio_out[0], (unsigned long long)target_ins,
		    pass, out_p[0], out_p[1], out_p[2], out_p[3]);
		mtu3_out_printf("  ep=%#x/%#x st=%#x cmd=%#x%08x wait=%#x reqr=%#x sb=%#x blk=%#x flt=%#x/%#x as1=%#x sh=%#x\r\n",
		    m->csg_out[4], m->csg_out[5], m->csg_out[6],
		    m->cs_out[17], m->cs_out[16], m->cs_out[18], m->cs_out[19],
		    m->cs_out[23], m->cs_out[24], m->cs_out[32], m->cs_out[33],
		    mali_rd(m->regs, M_AS_FAULTSTATUS(1)), mali_rd(m->regs, M_SHADER_READY_LO));
		return true;
	}
	if (strcmp(line, "mtri_map") == 0) {
		mtu3_out_printf("mtri_map: %s\r\n", mali_ensure_tri_mapped(m) ? "OK" : "FAIL");
		return true;
	}
	if (strcmp(line, "mtri_a") == 0) {
		uint32_t ms = 0;
		uint64_t ext = 0, tgt = 0;
		bool ok;

		if (!mali_ensure_tri_mapped(m)) {
			mtu3_out_str("TRI map failed\r\n");
			return true;
		}
		mali_ensure_csg_eps(m, DARWIN_MALI_EP_ALL, false);
		memcpy((void *)(m->tri_desc_va + 0x180u), g720_tri_desc + 0x180u, 128u);
		memcpy((void *)(m->tri_desc_va + 0x1000u), g720_tri_desc + 0x1000u, 128u);
		memset((void *)m->tri_chunk_va, 0, 64u);
		memset((void *)m->tri_geom_va, 0, 64u);
		mali_flush_poc(m->tri_desc_va + 0x180u, 128u);
		mali_flush_poc(m->tri_desc_va + 0x1000u, 128u);
		mali_flush_poc(m->tri_chunk_va, 64u);
		mali_flush_poc(m->tri_geom_va, 64u);
		ok = mali_usb_run_cmds(m, g720_tri_vt_cmds, sizeof(g720_tri_vt_cmds),
		    m->tri_sync_va, 0xcafebabeu, 300, &ms, &ext, &tgt);
		mali_flush_poc((vm_offset_t)m->cs_out, 256);
		mtu3_out_printf("TRI_A: ok=%d %ums ext=%llu/%llu cmd=%#x%08x wait=%#x reqr=%#x flt=%#x/%#x as1=%#x sh=%#x\r\n",
		    (int)ok, ms, (unsigned long long)ext, (unsigned long long)tgt,
		    m->cs_out[17], m->cs_out[16], m->cs_out[18], m->cs_out[19],
		    m->cs_out[32], m->cs_out[33], mali_rd(m->regs, M_AS_FAULTSTATUS(1)),
		    mali_rd(m->regs, M_SHADER_READY_LO));
		return true;
	}
	if (strcmp(line, "mtri_b") == 0) {
		volatile uint32_t *fb = (volatile uint32_t *)m->tri_fb_va;
		uint32_t ms = 0, non_sent = 0;
		uint64_t ext = 0, tgt = 0;
		bool ok;

		if (!m->tri_mapped) {
			mtu3_out_str("TRI not mapped\r\n");
			return true;
		}
		for (uint32_t i = 0; i < G720_TRI_W * G720_TRI_H; i++) {
			fb[i] = 0xaa55aa55u;
		}
		mali_flush_poc(m->tri_fb_va, 16384);
		ok = mali_usb_run_cmds(m, g720_tri_frag_cmds, sizeof(g720_tri_frag_cmds),
		    m->tri_sync_va, 0xbeefcafeu, 300, &ms, &ext, &tgt);
		mali_flush_poc(m->tri_fb_va, 16384);
		mali_flush_poc((vm_offset_t)m->cs_out, 256);
		for (uint32_t i = 0; i < G720_TRI_W * G720_TRI_H; i++) {
			if (fb[i] != 0xaa55aa55u) {
				non_sent++;
			}
		}
		mtu3_out_printf("TRI_B: ok=%d %ums ext=%llu/%llu written=%u/4096 TL=%#x TR=%#x BL=%#x BR=%#x MID=%#x\r\n",
		    (int)ok, ms, (unsigned long long)ext, (unsigned long long)tgt,
		    non_sent, fb[0], fb[63], fb[63 * 64], fb[63 * 64 + 63], fb[32 * 64 + 32]);
		mtu3_out_printf("  cmd=%#x%08x wait=%#x reqr=%#x flt=%#x/%#x as1=%#x sh=%#x\r\n",
		    m->cs_out[17], m->cs_out[16], m->cs_out[18], m->cs_out[19],
		    m->cs_out[32], m->cs_out[33], mali_rd(m->regs, M_AS_FAULTSTATUS(1)),
		    mali_rd(m->regs, M_SHADER_READY_LO));
		return true;
	}
	if (strcmp(line, "mtri") == 0) {
		mali_run_tri_test(m, true);
		return true;
	}
	if (strcmp(line, "mtri_ctx") == 0) {
		volatile uint64_t *d = (volatile uint64_t *)m->tri_desc_va;
		volatile uint64_t *c = (volatile uint64_t *)m->tri_chunk_va;
		volatile uint64_t *g = (volatile uint64_t *)m->tri_geom_va;
		volatile uint32_t *s = (volatile uint32_t *)m->tri_sync_va;

		if (!m->tri_mapped) {
			mtu3_out_str("TRI not mapped\r\n");
			return true;
		}
		mali_flush_poc(m->tri_desc_va, 8192);
		mali_flush_poc(m->tri_chunk_va, 128);
		mali_flush_poc(m->tri_chunk_va + G720_TRI_CHUNK_SIZE - 128u, 128);
		mali_flush_poc(m->tri_geom_va, 128);
		mali_flush_poc(m->tri_sync_va, 64);
		mtu3_out_printf("SYNC=%#x\r\n", s[0]);
		mtu3_out_str("TILER_CTX (+0x180):\r\n");
		for (uint32_t i = 0; i < 16; i += 2) {
			mtu3_out_printf("  +%#04x: %#018llx %#018llx\r\n",
			    0x180u + i * 8u, (unsigned long long)d[0x180u / 8u + i],
			    (unsigned long long)d[0x180u / 8u + i + 1]);
		}
		mtu3_out_str("TH/HCTX (+0x1000):\r\n");
		for (uint32_t i = 0; i < 12; i += 2) {
			mtu3_out_printf("  +%#04x: %#018llx %#018llx\r\n",
			    0x1000u + i * 8u, (unsigned long long)d[0x1000u / 8u + i],
			    (unsigned long long)d[0x1000u / 8u + i + 1]);
		}
		mtu3_out_printf("FBD+20: %#018llx %#018llx\r\n",
		    (unsigned long long)d[0x220u / 8u], (unsigned long long)d[0x228u / 8u]);
		mtu3_out_printf("CHUNK[0..3]: %#llx %#llx %#llx %#llx\r\n",
		    (unsigned long long)c[0], (unsigned long long)c[1],
		    (unsigned long long)c[2], (unsigned long long)c[3]);
		{
			volatile uint64_t *p = (volatile uint64_t *)(m->tri_chunk_va + G720_TRI_CHUNK_SIZE - 128u);
			mtu3_out_printf("POLY[0..3]:  %#llx %#llx %#llx %#llx\r\n",
			    (unsigned long long)p[0], (unsigned long long)p[1],
			    (unsigned long long)p[2], (unsigned long long)p[3]);
		}
		mtu3_out_printf("GEOM[0..3]:  %#llx %#llx %#llx %#llx\r\n",
		    (unsigned long long)g[0], (unsigned long long)g[1],
		    (unsigned long long)g[2], (unsigned long long)g[3]);
		return true;
	}
	if (strcmp(line, "mtri_dump") == 0) {
		volatile uint32_t *fb = (volatile uint32_t *)m->tri_fb_va;

		if (!m->tri_mapped || fb == NULL) {
			mtu3_out_str("TRI not mapped\r\n");
			return true;
		}
		mali_flush_poc(m->tri_fb_va, 16384);
		for (uint32_t y = 0; y < 64; y += 8) {
			char row[20];
			uint32_t ri = 0;

			for (uint32_t x = 0; x < 64; x += 4) {
				uint32_t px = fb[y * 64 + x];
				uint32_t r = px & 0xffu, g = (px >> 8) & 0xffu, b = (px >> 16) & 0xffu;

				if (px == 0xaa55aa55u) {
					row[ri++] = '.';
				} else if (r > 128 && g > 128 && b < 80) {
					row[ri++] = 'Y';
				} else if (g > 128 && b > 128 && r < 80) {
					row[ri++] = 'C';
				} else if (r > 128 && b > 128 && g < 80) {
					row[ri++] = 'M';
				} else if (r >= g && r >= b && r > 64) {
					row[ri++] = 'R';
				} else if (g >= r && g >= b && g > 64) {
					row[ri++] = 'G';
				} else if (b >= r && b >= g && b > 64) {
					row[ri++] = 'B';
				} else {
					row[ri++] = '#';
				}
			}
			row[ri] = '\0';
			mtu3_out_printf("%2u: %s\r\n", y, row);
		}
		return true;
	}
	if (strncmp(line, "mtri_desc ", 10) == 0 && mali_usb_parse_two_hex(line + 10, &a, &b) && a <= 0xfffcu && (a & 3u) == 0) {
		if (!m->tri_mapped) {
			mtu3_out_str("TRI not mapped\r\n");
			return true;
		}
		*(volatile uint32_t *)(m->tri_desc_va + (vm_offset_t)a) = (uint32_t)b;
		mali_flush_poc(m->tri_desc_va + (vm_offset_t)(a & ~63ULL), 64);
		mtu3_out_printf("tri_desc[%#llx] = %#x\r\n", (unsigned long long)a, (uint32_t)b);
		return true;
	}
	return false;
}

#endif /* _DARWIN_MALI_MT6899_H */
