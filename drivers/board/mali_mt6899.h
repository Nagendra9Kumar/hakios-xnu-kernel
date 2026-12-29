/*
 * MediaTek MT6899 Mali-G720 MC8 (0x13000000, CSF v3.6) bare-metal XNU bring-up driver.
 *
 * Boot-args:
 *   mali_boot=1   power on via GPUEB IPI, soft-reset, power L2, map mali_csffw.bin into
 *                 AArch64 4KB LPAE AS0, boot CSF v3.6 MCU, verify GLB_VERSION & GLB_PING ACK.
 */
#ifndef _DARWIN_MALI_MT6899_H
#define _DARWIN_MALI_MT6899_H

#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "board.h"
#include "firmware.h"
#include "kernel.h"
#include "log.h"
#include "time.h"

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

struct mali_state {
	vm_offset_t regs;
	uint64_t    l0_pa;
	uint64_t   *l0_va;
	struct mali_pt_pool pt;
	vm_offset_t shared_va;
	uint32_t    shared_gpu_va;
	uint32_t    shared_size;
	uint32_t    glb_in_off;
	uint32_t    glb_out_off;
	uint32_t    shader_present;
	bool        fw_booted;
};

static struct mali_state g_mali;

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

/* Simple small PT table directory (handles up to 64 4KB page tables = plenty for 64MB FW space!) */
#define MALI_MAX_PTS 64u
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
			mali_flush_poc((vm_offset_t)&tbl[idx], 8);
			tbl = next_va;
		}
	}

	idx = (uint32_t)((gva >> 12) & 0x1ffu);
	/* Lower attributes: Valid+Page(3) | AttrIndx(0=WB, 1=NC) | AP(RO=2, RW=0 << 6) | SH(IS=3<<8 if WB else 0) | AF(1<<10) */
	attr = 0x3ULL | (1ULL << 10);
	if (cached) {
		attr |= (0ULL << 2) | (3ULL << 8);
	} else {
		attr |= (1ULL << 2) | (0ULL << 8);
	}
	/* AP[2:1]: bit7=RO, bit6=EL0 (always set EL0=0 for privileged MCU, or 1 for user) */
	if (!wr) {
		attr |= (1ULL << 7);
	}
	/* XN/PXN for non-executable */
	if (!ex) {
		attr |= (1ULL << 54) | (1ULL << 53);
	}
	tbl[idx] = (pa & 0x0000fffffffff000ULL) | attr;
	mali_flush_poc((vm_offset_t)&tbl[idx], 8);
	return true;
}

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
	m->shader_present = sh_lo;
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

	/* Power on L2 cache */
	mali_wr(m->regs, M_L2_PWRON_LO, l2_lo ? l2_lo : 1u);
	for (i = 0; i < 100; i++) {
		if ((mali_rd(m->regs, M_L2_READY_LO) & (l2_lo ? l2_lo : 1u)) == (l2_lo ? l2_lo : 1u)) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	darwin_say("mali: mt6899: L2 ready %ums (ready=%#x)\n", i, mali_rd(m->regs, M_L2_READY_LO));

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
	darwin_say("mali: mt6899: AS0 enabled (pts=%u va_bits=%u ttbr=%#llx st=%#x)\n",
	    g_mali_ptd.count, va_bits, (unsigned long long)transtab, mali_rd(m->regs, M_AS_STATUS(0)));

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

	darwin_say("mali: mt6899: MCU wait=%ums booted=%u status=%u job=%#x mmu=%#x gpu=%#x\n",
	    i, (unsigned)m->fw_booted, mali_rd(m->regs, M_MCU_STATUS),
	    mali_rd(m->regs, M_JOB_INT_RAWSTAT),
	    mali_rd(m->regs, M_MMU_INT_RAWSTAT),
	    mali_rd(m->regs, M_GPU_INT_RAWSTAT));

	if (!m->fw_booted) {
		darwin_say("mali: mt6899: fault as0_st=%#x addr=%#x%08x gpu_flt=%#x\n",
		    mali_rd(m->regs, M_AS_STATUS(0)),
		    mali_rd(m->regs, M_AS_FAULTADDR_HI(0)),
		    mali_rd(m->regs, M_AS_FAULTADDR_LO(0)),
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
	darwin_say("mali: mt6899: GLB ver=%#x feat=%#x in=%#x out=%#x groups=%u stride=%#x\n",
	    glb_ver, glb_feat, glb_in, glb_out, glb_gnum, glb_gstr);

	/* Live 2-way handshake: toggle GLB_PING + ring CSF doorbell 0! */
	if (glb_in >= m->shared_gpu_va && glb_out >= m->shared_gpu_va &&
	    (glb_in - m->shared_gpu_va) + 64u <= m->shared_size &&
	    (glb_out - m->shared_gpu_va) + 64u <= m->shared_size) {
		volatile uint32_t *in_p  = (volatile uint32_t *)(m->shared_va + (glb_in  - m->shared_gpu_va));
		volatile uint32_t *out_p = (volatile uint32_t *)(m->shared_va + (glb_out - m->shared_gpu_va));
		uint32_t req, ack0, ack1 = 0;

		mali_wr(m->regs, M_JOB_INT_CLEAR, M_JOB_INT_GLOBAL_IF);
		ack0 = out_p[0];
		req = in_p[0];
		/* Set core_en_mask = shader_present, toggle GLB_PING */
		in_p[6] = m->shader_present;
		in_p[7] = 0;
		in_p[1] = M_GLB_PING | M_GLB_CFG_ALLOC_EN;
		in_p[0] = ((ack0 ^ (M_GLB_PING | M_GLB_CFG_ALLOC_EN)) & (M_GLB_PING | M_GLB_CFG_ALLOC_EN)) |
		          (req & ~(M_GLB_PING | M_GLB_CFG_ALLOC_EN));
		mali_flush_poc((vm_offset_t)in_p, 64);
		mali_wr(m->regs, M_CSF_DOORBELL(0), 1u);

		for (i = 0; i < 200; i++) {
			mali_flush_poc((vm_offset_t)out_p, 64);
			ack1 = out_p[0];
			if (((ack1 ^ ack0) & M_GLB_PING) != 0) {
				break;
			}
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		darwin_say("mali: mt6899: GLB_PING %s in %ums (ack %#x -> %#x, req=%#x)\n",
		    (((ack1 ^ ack0) & M_GLB_PING) != 0) ? "ACK OK!!" : "TIMEOUT",
		    i, ack0, ack1, in_p[0]);
	}
	mali_say("mali: mt6899: === END ===\n");
}
#undef darwin_say

#endif /* _DARWIN_MALI_MT6899_H */
